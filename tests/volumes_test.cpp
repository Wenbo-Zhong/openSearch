// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/windows/volumes.hpp"
#include "platform/windows/win.hpp"
#include "platform/windows/ntfs_io.hpp"
#include <windows.h>
#include <algorithm>
#include <source_location>
#include <stdexcept>
#include <fstream>
#include <iostream>
#include <set>

namespace fs = std::filesystem;
using namespace opens;

namespace {
void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("Drive discovery check at line " + std::to_string(at.line()));
}

struct Fixture {
    fs::path root = fs::current_path() / ("volume-fixture-" + std::to_string(GetCurrentProcessId()) +
                                          "-" + std::to_string(GetTickCount64()));
    Fixture() { check(fs::create_directory(root)); }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

template<class F> void rejected(F f) {
    try { f(); }
    catch (const std::runtime_error&) { return; }
    check(false);
}

void check_private_directory(const win::Volume& drive) {
    Fixture f;
    auto data = f.root / L"索引缓存";
    auto neighbor = f.root / L"索引缓存-old";
    check(fs::create_directory(data));
    check(fs::create_directory(neighbor));
    std::ofstream(data / "hidden.osb") << "sample";
    std::ofstream(neighbor / "public.txt") << "abc";

    // Never read a volume journal or enumerate the drive root in this test.
    std::stop_source stop;
    auto backend = win::open_volume_backend(drive, data, false, stop.get_token());
    check(backend->root() == utf8(drive.root.native()) && backend->name() == "directory");
    std::set<std::string> names;
    auto list = [&](const fs::path& path) {
        names.clear();
        backend->list(utf8(path.relative_path().native()), [&](Entry e) { names.insert(e.name); });
    };
    list(f.root);
    check(names == std::set<std::string>{utf8(neighbor.filename().native())});
    list(data);
    check(names.empty());
    list(neighbor);
    check(names == std::set<std::string>{"public.txt"});
    if (drive.ntfs) {
        const auto h = CreateFileW(neighbor.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                                   0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        check(h != INVALID_HANDLE_VALUE);
        std::unique_ptr<void, decltype(&CloseHandle)> lock(h, CloseHandle);
        BY_HANDLE_FILE_INFORMATION info{};
        check(GetFileInformationByHandle(h, &info));
        const Id ref = (Id(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        list(neighbor);
        check(names.empty()); // Sharing violation on a child cannot abort the drive.
        lock.reset();
        volume_list(backend->root(), utf8(neighbor.relative_path().native()), ref,
                    [&](Entry e) { check(e.ref && e.size == 3); names.insert(e.name); });
        check(names == std::set<std::string>{"public.txt"});
    }
    backend->verify({});
    check(!backend->store_path(data / "index.osb").empty());
    check(!backend->store_path(data / "hidden.osb").empty());
    rejected([&] { backend->store_path(neighbor / "index.osb"); });
    rejected([&] { backend->store_path(data / "index.db"); });
    rejected([&] { backend->store_path(data / "index:alt.osb"); });
    rejected([&] { database_path(data / "index.osb", backend->root()); });
    rejected([&] { win::open_volume_backend(drive, drive.root, false); });
    auto stale = drive;
    stale.key += "-different";
    check(!win::same_volume(stale));
    rejected([&] { win::open_volume_backend(stale, data, false); });
    rejected([&] { backend->list("..\\outside", [](Entry) {}); });
    check(volume_leaf_supported(L"file.txt"));
    check(!volume_leaf_supported(L"file:stream"));
    check(!volume_leaf_supported(L":"));
    rejected([&] { backend->list("file:stream", [](Entry) {}); });
    stop.request_stop();
    rejected([&] { list(neighbor); });
    rejected([&] { backend->verify({}); });
    rejected([&] { win::open_volume_backend(drive, data, false, stop.get_token()); });
}
} // namespace

int main() {
    const DWORD mode = GetThreadErrorMode();
    const auto first = win::discover_volumes();
    check(GetThreadErrorMode() == mode);
    const auto second = win::discover_volumes();
    std::set<std::string> keys, ids;
    std::wstring previous;
    bool local_test = false;
    for (const auto& drive : first) {
        const auto& name = drive.root.native();
        check(name.size() == 3 && name.substr(1) == L":\\" && name > previous);
        previous = name;
        check(drive.key.size() >= 40 && drive.key[0] == name[0]);
        check(drive.key.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdef0123456789-") == std::string::npos);
        check(keys.insert(drive.key).second && ids.insert(drive.key.substr(2, 36)).second);
        auto same = std::find_if(second.begin(), second.end(),
            [&](const win::Volume& v) { return v.root == drive.root; });
        if (same == second.end() && drive.removable) continue;
        check(same != second.end() && same->key == drive.key);
        check(win::same_volume(drive));
        check(GetDriveTypeW(name.c_str()) == (drive.removable ? DRIVE_REMOVABLE : DRIVE_FIXED));
        wchar_t system[64]{};
        check(GetVolumeInformationW(name.c_str(), nullptr, 0, nullptr, nullptr, nullptr, system, 64));
        check(drive.ntfs == (std::wstring_view(system) == L"NTFS"));
        if (drive.root == fs::current_path().root_path()) {
            check_private_directory(drive);
            local_test = true;
        }
        std::cout << drive.key[0] << ": " << utf8(system)
                  << (drive.removable ? " removable" : " fixed") << '\n';
    }
    check(!first.empty());
    if (!local_test) std::cout << "No indexed local drive under the test folder\n";
}
