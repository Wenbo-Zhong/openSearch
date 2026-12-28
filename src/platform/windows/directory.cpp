// SPDX-License-Identifier: GPL-3.0-or-later
#include "win.hpp"
#include "backend.hpp"
#include "ntfs.hpp"
#include <windows.h>
#include <array>
#include <stdexcept>

namespace opens {
namespace fs = std::filesystem;
[[noreturn]] void win_error(const char* api, unsigned long code) {
    throw std::runtime_error(std::string(api) + " failed (Windows " + std::to_string(code) + ")");
}
std::string utf8(std::wstring_view s) {
    if (s.empty()) return {};
    std::string result(s.size() * 3, '\0');
    auto n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s.data(), int(s.size()),
                                 result.data(), int(result.size()), nullptr, nullptr);
    if (!n) win_error("WideCharToMultiByte", GetLastError());
    result.resize(n);
    return result;
}
std::wstring wide(std::string_view s) {
    if (s.empty()) return {};
    std::wstring result(s.size(), L'\0');
    auto n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()),
                                 result.data(), int(result.size()));
    if (!n) win_error("MultiByteToWideChar", GetLastError());
    result.resize(n);
    return result;
}
std::wstring long_path(std::string_view path) {
    auto s = wide(path);
    if (s.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + s.substr(2);
    return L"\\\\?\\" + s;
}
namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

std::wstring canonical_path(const fs::path& path) {
    auto h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) win_error("Open path", GetLastError());
    std::unique_ptr<void, decltype(&CloseHandle)> file(h, CloseHandle);
    std::wstring out(32768, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h, out.data(), DWORD(out.size()), 0);
    if (!n || n >= out.size()) win_error("GetFinalPathNameByHandle", GetLastError());
    out.resize(n);
    if (out.starts_with(L"\\\\?\\UNC\\")) return L"\\\\" + out.substr(8);
    if (out.starts_with(L"\\\\?\\")) out.erase(0, 4);
    return out;
}
fs::path canonical_database(const fs::path& db, bool create) {
    auto path = fs::absolute(db).lexically_normal();
    check(path.has_filename(), "Expected database filename");
    if (!fs::exists(path)) {
        check(create, "Database does not exist");
        path = fs::path(canonical_path(path.parent_path())) / path.filename();
    } else {
        check(fs::is_regular_file(path), "Invalid database");
        path = canonical_path(path);
    }
    return path;
}
} // namespace
std::string volume_store_path(const fs::path& db, const std::string& excluded_parent) {
    const auto path = canonical_database(db, true);
    check(!excluded_parent.empty() && utf8(path.parent_path().native()) == excluded_parent &&
          path.filename().native().find(L':') == std::wstring::npos &&
          path.extension() == L".osb", "Expected an OSB in the excluded index directory");
    return utf8(path.native());
}
std::string database_path(const fs::path& db, const std::string& root) {
    const auto path = canonical_database(db, !root.empty());
    if (!root.empty()) {
        auto prefix = wide(root);
        if (prefix.back() != L'\\') prefix += L'\\';
        int n = int(prefix.size());
        check(path.native().size() < prefix.size() ||
            CompareStringOrdinal(prefix.data(), n, path.c_str(), n, TRUE) != CSTR_EQUAL,
            "Keep the database outside the indexed directory");
    }
    return utf8(path.native());
}
std::string resolve_root(const fs::path& root) {
    if (root.empty()) return {};
    check(fs::is_directory(root), "Root must be an available directory");
    return utf8(canonical_path(fs::absolute(root)));
}


namespace {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
Handle event() {
    Handle e(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    if (!e) win_error("CreateEvent", GetLastError());
    return e;
}
class Feed : public EventFeed {
    std::string path;
    bool wake_only;
    Handle stop = event();
    Handle dir{nullptr,CloseHandle};
    Handle ready = event();
    Handle timer{nullptr,CloseHandle};
    bool trailing = false;
    OVERLAPPED io{};
    bool armed = false;
    alignas(DWORD) std::array<unsigned char, 65536> buffer{};
    void arm() {
        ResetEvent(ready.get());
        io = {};
        io.hEvent = ready.get();
        constexpr DWORD changes = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
            FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_ATTRIBUTES;
        if (!ReadDirectoryChangesW(dir.get(),buffer.data(),DWORD(buffer.size()),TRUE,changes,
                                    nullptr,&io,nullptr))
            win_error("ReadDirectoryChanges", GetLastError());
        armed = true;
    }
public:
    explicit Feed(const std::string& root,bool journal=false) : path(root), wake_only(journal) {
        auto h = CreateFileW(long_path(root).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) win_error("Watch directory", GetLastError());
        dir.reset(h);
        verify_root(root);
        // Optional per-handle timer. Older systems can still deliver the
        // leading edge immediately, without a process-wide timer change.
        if (wake_only)
            timer.reset(CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               SYNCHRONIZE | TIMER_MODIFY_STATE));
        arm();
    }
    // Renames of the watched directory itself are reported to its parent only.
    // Reopen the configured name and compare with the still-live watch handle.
    void verify_root(const std::string& root) const {
        auto h = CreateFileW(long_path(root).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) win_error("Reopen watched directory", GetLastError());
        Handle opened(h,CloseHandle);
        BY_HANDLE_FILE_INFORMATION a{}, b{};
        if (!GetFileInformationByHandle(dir.get(),&a) || !GetFileInformationByHandle(h,&b))
            win_error("Check watched directory",GetLastError());
        if (a.dwVolumeSerialNumber != b.dwVolumeSerialNumber ||
            a.nFileIndexHigh != b.nFileIndexHigh || a.nFileIndexLow != b.nFileIndexLow ||
            (b.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("Watched root changed");
    }
    ~Feed() {
        if (armed) {
            CancelIoEx(dir.get(), &io);
            DWORD ignored;
            GetOverlappedResult(dir.get(), &io, &ignored, TRUE);
        }
    }
    HANDLE signal() const { return ready.get(); }
    DWORD complete() {
        DWORD n=0;
        auto ok = GetOverlappedResult(dir.get(),&io,&n,TRUE);
        auto error = GetLastError();
        armed = false;
        // The thread that armed the first overlapped request may have exited
        // after mounting the volume. Treat cancellation like a lost buffer:
        // rearm on the watcher, then reconcile from the journal or the tree.
        if (!ok && error!=ERROR_NOTIFY_ENUM_DIR && error!=ERROR_OPERATION_ABORTED)
            win_error("Change feed",error);
        return ok ? n : 0;
    }
    bool read(std::vector<Change>& changes) {
        auto n=complete();
        bool lost = !n;
        for (DWORD pos=0; !lost && pos<n; ) {
            constexpr auto base = offsetof(FILE_NOTIFY_INFORMATION,FileName);
            auto left = n-pos;
            if (left < base) { lost = true; break; }
            auto* item = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data()+pos);
            auto len = item->FileNameLength;
            if (!len || len%2 || len > left-base) { lost = true; break; }
            EventKind kind = EventKind::modified;
            switch (item->Action) {
            case FILE_ACTION_ADDED: kind=EventKind::created; break;
            case FILE_ACTION_REMOVED: kind=EventKind::removed; break;
            case FILE_ACTION_RENAMED_OLD_NAME: kind=EventKind::rename_old; break;
            case FILE_ACTION_RENAMED_NEW_NAME: kind=EventKind::rename_new; break;
            }
            changes.emplace_back(utf8({item->FileName,len/sizeof(wchar_t)}),kind);
            auto step = item->NextEntryOffset;
            if (!step) break;
            if (step%4 || step < base+len || step >= left) { lost=true; break; }
            pos += step;
        }
        arm();
        return lost;
    }

    // Overflow requests a tree check, not a volume rebuild. Never decode
    // notification names as journal records, including when coalescing.
    bool drain_wakeups(bool& lost) {
        DWORD bytes=0;
        unsigned batches=0;
        do {
            auto n=complete();
            arm();
            if (!n) lost=true;
            bytes+=n ? n : DWORD(buffer.size());
            ++batches;
        } while (batches<8 && WaitForSingleObject(signal(),0)==WAIT_OBJECT_0);
        return batches>=4 || bytes>=4096;
    }
    bool short_timer() {
        LARGE_INTEGER due{};
        due.QuadPart=-20000; // Relative, one-shot, 2 ms in units of 100 ns.
        return timer && SetWaitableTimer(timer.get(),&due,0,nullptr,nullptr,FALSE);
    }
    std::vector<Change> journal_wait() {
        // A notification can precede the journal record. After a wake, race
        // the next real event against one short follow-up poll. Once quiet,
        // revert to the normal idle interval. Cancellation always wins.
        HANDLE events[]{stop.get(),signal(),timer.get()};
        bool lost=false;
        const bool timed=trailing && short_timer();
        auto w=WaitForMultipleObjects(timed ? 3 : 2,events,FALSE,
                                      trailing && !timed ? 2 : 250);
        if (w==WAIT_OBJECT_0) return {};
        if (w==WAIT_OBJECT_0+1) {
            bool burst=drain_wakeups(lost);
            // Never intentionally delay the first edge. Under sustained
            // pressure give the next commit a bounded coalescing window.
            if (trailing && burst && short_timer()) {
                HANDLE batch[]{stop.get(),timer.get()};
                auto result=WaitForMultipleObjects(2,batch,FALSE,250);
                if (result==WAIT_OBJECT_0) return {};
                if (result==WAIT_FAILED) win_error("Wait for journal batch",GetLastError());
                if (WaitForSingleObject(signal(),0)==WAIT_OBJECT_0) drain_wakeups(lost);
            }
            trailing=true;
        } else if (w==WAIT_TIMEOUT || w==WAIT_OBJECT_0+2) {
            trailing=false;
        } else win_error("Wait for journal wake-up",GetLastError());
        verify_root(path);
        return {{"",lost ? EventKind::overflow : EventKind::poll}};
    }

    std::vector<Change> wait(std::stop_token token) override {
        std::stop_callback callback(token,[this]{ SetEvent(stop.get()); });
        if (wake_only) return journal_wait();
        HANDLE events[]{stop.get(),signal()};
        auto w = WaitForMultipleObjects(2,events,FALSE,1000);
        if (w == WAIT_OBJECT_0) return {};
        if (w == WAIT_TIMEOUT) {
            verify_root(path);
            return {};
        }
        if (w != WAIT_OBJECT_0+1) win_error("Wait for changes",GetLastError());
        std::vector<Change> changes;
        bool lost = read(changes);
        if (WaitForSingleObject(stop.get(),3) == WAIT_OBJECT_0) return {};
        for (int i=0; i<8 && !lost && WaitForSingleObject(signal(),0)==WAIT_OBJECT_0; ++i)
            lost = read(changes);
        verify_root(path);
        if (lost) return {{"",EventKind::overflow}};
        return changes;
    }
};

class WindowsDirectory final : public FileSystemBackend {
    std::string path, warning;
public:
    WindowsDirectory(std::string p, std::string reason) : path(std::move(p)), warning(std::move(reason)) {}
    const std::string& root() const noexcept override {return path;}
    std::string_view name() const noexcept override {return "directory";}
    std::string_view fallback() const noexcept override {return warning;}
    char separator() const noexcept override {return '\\';}
    std::unique_ptr<EventFeed> arm() const override {return std::make_unique<Feed>(path);}
    void list(std::string_view relative, const EntrySink& emit) override {
        const auto& root=path;
        auto folder = long_path(root);
        if (!relative.empty()) {
            if (folder.back() != L'\\') folder += L'\\';
            folder += wide(relative);
        }
        auto attr = GetFileAttributesW(folder.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) win_error("Directory attributes", GetLastError());
        check((attr & FILE_ATTRIBUTE_DIRECTORY) && !(attr & FILE_ATTRIBUTE_REPARSE_POINT),
              "Directory changed during scan");
        if (folder.back() != L'\\') folder += L'\\';
        folder += L'*';
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(folder.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                    nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_NOT_FOUND)
            win_error("FindFirstFileEx", GetLastError());
        if (h != INVALID_HANDLE_VALUE) {
            std::unique_ptr<void, decltype(&FindClose)> close(h, FindClose);
            do {
                std::wstring_view filename(fd.cFileName);
                if (filename == L"." || filename == L".." ||
                    (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                auto name = utf8(filename);
                bool dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                Id size = dir ? 0 : (Id(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                Id time = (Id(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                            fd.ftLastWriteTime.dwLowDateTime;
                emit({std::move(name),size,time,dir});
            } while (FindNextFileW(h, &fd));
            auto error = GetLastError();
            if (error != ERROR_NO_MORE_FILES) win_error("FindNextFile", error);
        }
    }
};
} // namespace
std::unique_ptr<EventFeed> ntfs_wakeups(const std::string& root) {
    return std::make_unique<Feed>(root,true);
}
std::unique_ptr<FileSystemBackend> open_backend(const fs::path& path, BackendKind kind) {
    auto root=resolve_root(path);
    check(!root.empty(),"Missing index root");
    std::string warning;
    if (kind!=BackendKind::directory) {
        try { return open_ntfs(root); }
        catch (const std::exception& e) {
            if (kind==BackendKind::ntfs) throw;
            warning=e.what();
        }
    }
    return std::make_unique<WindowsDirectory>(std::move(root),std::move(warning));
}
} // namespace opens
