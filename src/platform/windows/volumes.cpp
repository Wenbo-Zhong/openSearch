// SPDX-License-Identifier: GPL-3.0-or-later
#include "volumes.hpp"
#include "ntfs.hpp"
#include "ntfs_io.hpp"
#include "win.hpp"
#include <windows.h>
#include <algorithm>
#include <optional>
#include <set>

namespace opens::win {
namespace {
namespace fs = std::filesystem;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr DWORD directory_flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;

struct QuietMedia {
    DWORD saved = GetThreadErrorMode();
    QuietMedia() { SetThreadErrorMode(saved | SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, nullptr); }
    ~QuietMedia() { SetThreadErrorMode(saved, nullptr); }
};

bool same(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() &&
           (a.empty() || CompareStringOrdinal(a.data(), int(a.size()), b.data(), int(b.size()), TRUE) == CSTR_EQUAL);
}

std::wstring guid_path(HANDLE dir) {
    std::wstring path(32768, L'\0');
    DWORD n = GetFinalPathNameByHandleW(dir, path.data(), DWORD(path.size()), VOLUME_NAME_GUID);
    if (!n || n >= path.size()) return {};
    path.resize(n);
    return path;
}

struct Identified {
    Volume volume;
    std::wstring guid;
};
std::optional<Identified> identify(const fs::path& root) {
    const auto& name = root.native();
    if (name.size() != 3 || name[0] < L'A' || name[0] > L'Z' || name.substr(1) != L":\\") return {};
    const auto type = GetDriveTypeW(name.c_str());
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) return {};
    wchar_t target[512]{};
    if (!QueryDosDeviceW(name.substr(0, 2).c_str(), target, DWORD(std::size(target))) ||
        !std::wstring_view(target).starts_with(L"\\Device\\")) return {}; // SUBST
    auto h = CreateFileW(name.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                         share, nullptr, OPEN_EXISTING, directory_flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    Handle dir(h, CloseHandle);
    auto guid = guid_path(h);
    constexpr std::wstring_view prefix = L"\\\\?\\Volume{";
    if (!guid.starts_with(prefix) || guid.size() != prefix.size() + 38 || !guid.ends_with(L"}\\"))
        return {};
    std::string key{char(name[0]), '-'};
    for (std::size_t i = prefix.size(); i < guid.size() - 2; ++i) {
        auto& c = guid[i];
        if (c >= 'A' && c <= 'F') c += 'a' - 'A';
        if (!(c >= 'a' && c <= 'f') && !(c >= '0' && c <= '9') && c != '-') return {};
        key.push_back(char(c));
    }
    DWORD serial = 0;
    wchar_t system[64]{};
    if (!GetVolumeInformationByHandleW(h, nullptr, 0, &serial, nullptr, nullptr,
                                       system, DWORD(std::size(system)))) return {};
    key += "-" + std::to_string(serial);
    return Identified{{root, std::move(key), same(system, L"NTFS"), type == DRIVE_REMOVABLE},
                      std::move(guid)};
}

// Resolve the private directory via a handle so another drive letter for the
// same volume cannot bypass the exclusion. Reject volume roots as store paths.
std::wstring exclusion(const std::string& folder, const std::wstring& guid) {
    auto h = CreateFileW(long_path(folder).c_str(), FILE_READ_ATTRIBUTES,
                         share, nullptr, OPEN_EXISTING, directory_flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) win_error("Open private index directory", GetLastError());
    Handle dir(h, CloseHandle);
    const auto actual = guid_path(h);
    const auto pos = actual.find(L"}\\");
    if (pos == actual.npos || pos + 2 >= actual.size())
        throw std::runtime_error("Expected a private subdirectory on a local volume");
    if (!same(std::wstring_view(actual).substr(0, pos + 2), guid)) return {};
    return actual.substr(pos + 2);
}

struct Scope {
    std::wstring excluded;
    std::stop_token stop;
    void check() const {
        if (stop.stop_requested()) throw std::runtime_error("Volume index stopped");
    }
    bool excludes(std::string_view relative) const {
        if (excluded.empty()) return false;
        const auto path = wide(relative);
        return (path.size() == excluded.size() ||
                (path.size() > excluded.size() && path[excluded.size()] == L'\\')) &&
               same(std::wstring_view(path).substr(0, excluded.size()), excluded);
    }
    bool skip(std::string_view parent, std::string_view name) const {
        if (parent.empty() && same(wide(name), L"System Volume Information")) return true;
        if (excluded.empty()) return false;
        const auto pos = excluded.rfind(L'\\');
        const auto dir = pos == excluded.npos ? std::wstring_view{} :
                         std::wstring_view(excluded).substr(0, pos);
        if (parent.empty() != dir.empty() || !same(wide(parent), dir)) return false;
        return same(wide(name), std::wstring_view(excluded).substr(pos + 1));
    }
    void list(const std::string& root, std::string_view rel, Id expected, const EntrySink& emit,
              bool audit=false) const {
        check();
        if (excludes(rel)) return;
        volume_list(root, rel, expected, [&](Entry e) {
            check();
            if (!e.directory || !skip(rel, e.name)) emit(std::move(e));
        },audit);
    }
};

// Filtering has to happen before the MFT walk queues child directories.
class JournalSource final : public NtfsSource {
    std::string root;
    Scope scope;
    NtfsIo io;
public:
    JournalSource(std::string path, Scope filter)
        : root(std::move(path)), scope(std::move(filter)), io(root) { query(); }
    Journal query() override { scope.check(); return io.query(); }
    bool whole_volume() const noexcept override { return true; }
    NtfsIdPaths paths_by_id(Id ref) override {
        scope.check();
        return io.paths_by_id(ref);
    }
    void enumerate(const Accept& emit) override {
        io.enumerate([&](const UsnEntry& e) { scope.check(); emit(e); });
    }
    Id read(Id journal, Id cursor, const Accept& emit) override {
        scope.check();
        return io.read(journal, cursor, emit);
    }
    void list(std::string_view path, Id ref, const EntrySink& emit) override {
        scope.list(root, path, ref, emit);
    }
    Probe probe(std::string_view parent, Id ref, std::string_view name) override {
        if (scope.excludes(parent) || scope.skip(parent, name)) return {};
        return ntfs_probe(root, parent, ref, name);
    }
    bool parallel_probes() const noexcept override { return true; }
    std::unique_ptr<EventFeed> wakeups() const override {
        try { return ntfs_wakeups(root); }
        catch (const std::runtime_error&) { return NtfsSource::wakeups(); }
    }
};

class Events final : public EventFeed {
    std::unique_ptr<EventFeed> feed;
    Scope scope;
    bool journal;
public:
    Events(std::unique_ptr<EventFeed> f, Scope filter, bool ntfs)
        : feed(std::move(f)), scope(std::move(filter)), journal(ntfs) {}
    std::vector<Change> wait(std::stop_token stop) override {
        auto events = feed->wait(stop);
        // The whole-drive notification buffer can fill during a snapshot.
        // For NTFS it is only a wakeup. Replay still checks the journal ID,
        // cursor and record order, rebuilding on an actual gap.
        if (journal) for (auto& e : events)
            if (e.kind == EventKind::overflow) e.kind = EventKind::poll;
        std::erase_if(events, [&](const Change& e) { return scope.excludes(e.relative); });
        return events;
    }
};

class VolumeBackend final : public FileSystemBackend {
    Volume volume;
    std::string path, private_dir, warning;
    Scope scope;
    std::unique_ptr<FileSystemBackend> source;
    bool journal = false;
public:
    VolumeBackend(const Identified& drive, const fs::path& parent, bool use_journal, std::stop_token stop)
        : volume(drive.volume), path(utf8(volume.root.native())),
          private_dir(resolve_root(parent)), scope{exclusion(private_dir, drive.guid), stop} {
        scope.check();
        if (volume.ntfs && use_journal) {
            try {
                source = make_ntfs(path, std::make_unique<JournalSource>(path, scope));
                journal = true;
            } catch (const std::runtime_error& e) { scope.check(); warning = e.what(); }
        }
        if (!source) source = open_backend(volume.root, BackendKind::directory);
    }
    std::string store_path(const fs::path& db) const override { return volume_store_path(db, private_dir); }
    const std::string& root() const noexcept override { return path; }
    std::string_view name() const noexcept override { return source->name(); }
    std::string_view fallback() const noexcept override { return warning; }
    char separator() const noexcept override { return '\\'; }
    bool parallel_probes() const noexcept override { return source->parallel_probes(); }
    bool supports_audit() const noexcept override { return journal; }
    void audit_list(std::string_view rel, Id ref, const EntrySink& emit) override {
        if (!journal || !ref) throw std::logic_error("Missing NTFS audit identity");
        scope.list(path,rel,ref,emit,true);
    }
    Probe probe(std::string_view parent, Id expected, std::string_view leaf) override {
        return source->probe(parent, expected, leaf);
    }
    void list(std::string_view rel, const EntrySink& emit) override {
        if (journal) source->list(rel, emit);
        else scope.list(path, rel, 0, emit);
    }
    std::unique_ptr<EventFeed> arm() const override {
        try { return std::make_unique<Events>(source->arm(), scope, journal); }
        catch (const std::runtime_error&) {
            // A removable file system can support directory reads without
            // recursive notifications. Never poll an ejected/replaced drive.
            if (journal || !volume.removable) throw;
            scope.check();
            QuietMedia quiet;
            auto actual = identify(volume.root);
            if (!actual || actual->volume.key != volume.key) throw;
            return polling_feed(EventKind::rescan, 60000);
        }
    }
    Batch begin(Checkpoint saved, const Lookup& lookup, bool force) override {
        scope.check();
        auto batch = source->begin(saved, lookup, force);
        if (!scope.excluded.empty() && std::erase_if(batch.events,
            [&](const Change& e) { return scope.excludes(e.relative); }))
            batch.points.clear(); // Reconcile any remaining events together.
        return batch;
    }
    void verify(Checkpoint cp) override {
        scope.check();
        source->verify(cp);
        if (journal) return; // NTFS validates the handle and root on every query.
        QuietMedia quiet;
        const auto actual = identify(volume.root);
        if (!actual || actual->volume.key != volume.key)
            throw std::runtime_error("Volume changed during scan");
    }
};
} // namespace

std::vector<Volume> discover_volumes() {
    QuietMedia quiet;
    const DWORD mask = GetLogicalDrives();
    if (!mask) win_error("GetLogicalDrives", GetLastError());
    std::set<std::wstring> seen;
    std::vector<Volume> out;
    for (unsigned letter = 0; letter < 26; ++letter) {
        if (!(mask & (1u << letter))) continue;
        auto drive = identify(std::wstring(1, wchar_t(L'A' + letter)) + L":\\");
        if (drive && seen.insert(drive->guid).second) out.push_back(std::move(drive->volume));
    }
    return out;
}

bool same_volume(const Volume& volume) noexcept try {
    QuietMedia quiet;
    auto current = identify(volume.root);
    return current && current->volume.key == volume.key;
} catch (...) {
    return false;
}

std::unique_ptr<FileSystemBackend> open_volume_backend(
    const Volume& volume, const fs::path& db_parent, bool use_journal, std::stop_token stop) {
    QuietMedia quiet;
    auto actual = identify(volume.root);
    if (!actual || actual->volume.key != volume.key)
        throw std::runtime_error("Drive is no longer mounted at the discovered letter");
    return std::make_unique<VolumeBackend>(*actual, db_parent, use_journal, stop);
}
} // namespace opens::win
