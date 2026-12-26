// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/windows/ntfs_io.hpp"
#include "platform/windows/win.hpp"

#include <windows.h>
#include <winioctl.h>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using opens::Entry;
using opens::Id;
using opens::ntfs_list;
using opens::utf8;

void check(bool ok) {
    if (!ok) throw std::runtime_error("NTFS list test failed");
}

struct Temp {
    fs::path path = fs::temp_directory_path() /
        ("opens-list-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    Temp() { check(fs::create_directory(path)); }
    ~Temp() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
Handle attributes(const fs::path& path) {
    auto h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS |
                         FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) opens::win_error("Test fixture", GetLastError());
    return Handle(h, CloseHandle);
}

Entry stat_entry(const fs::path& path) {
    BY_HANDLE_FILE_INFORMATION info{};
    check(GetFileInformationByHandle(attributes(path).get(), &info));
    const auto& time = info.ftLastWriteTime;
    const bool dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return {utf8(path.filename().native()),
            dir ? 0 : (Id(info.nFileSizeHigh) << 32) | info.nFileSizeLow,
            (Id(time.dwHighDateTime) << 32) | time.dwLowDateTime, dir,
            (Id(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
}

void write_file(const fs::path& path) {
    std::ofstream out(path, std::ios::binary);
    out << "12345";
    out.close();
    check(out.good());
}

// Both ends are inside the private fixture. Unlike symbolic links, an ordinary
// NTFS directory junction does not need the create-symbolic-link privilege.
void junction(const fs::path& link, const fs::path& target) {
    check(fs::create_directory(link));
    const auto h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                nullptr);
    if (h == INVALID_HANDLE_VALUE) opens::win_error("Open test junction", GetLastError());
    Handle directory(h, CloseHandle);
    const auto path = L"\\??\\" + target.native();
    const auto bytes = (path.size() + target.native().size() + 2) * sizeof(wchar_t);
    struct MountPoint {
        DWORD tag;
        USHORT size, reserved;
        USHORT sub_offset, sub_size, print_offset, print_size;
        wchar_t names[4096];
    } data{};
    check(bytes <= sizeof(data.names));
    data.tag = IO_REPARSE_TAG_MOUNT_POINT;
    data.size = USHORT(bytes + 8);
    data.sub_size = USHORT(path.size() * sizeof(wchar_t));
    data.print_offset = USHORT(data.sub_size + sizeof(wchar_t));
    data.print_size = USHORT(target.native().size() * sizeof(wchar_t));
    std::memcpy(data.names, path.data(), data.sub_size);
    std::memcpy(data.names + path.size() + 1, target.c_str(), data.print_size);
    DWORD written = 0;
    if (!DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &data, data.size + 8,
                         nullptr, 0, &written, nullptr))
        opens::win_error("Create test junction", GetLastError());
}

template<class F>
void rejects(F action) {
    try {
        action();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("Expected NTFS listing failure");
}

using Entries = std::map<std::string, Entry>;
Entries list(const std::string& base, std::string_view path, Id expected) {
    Entries entries;
    ntfs_list(base, path, expected, [&](Entry e) {
        check(entries.emplace(e.name, e).second);
    });
    return entries;
}
} // namespace

int main() try {
    const Temp tmp;
    wchar_t fs_name[32]{};
    check(GetVolumeInformationByHandleW(attributes(tmp.path).get(), nullptr, 0,
                                         nullptr, nullptr, nullptr, fs_name, 32));
    if (std::wstring_view(fs_name) != L"NTFS") {
        std::cout << "Skipping NTFS directory test on non-NTFS temp directory\n";
        return 0;
    }
    const auto root = tmp.path / "root";
    const auto sub = root / L"\u76ee\u5f55";
    const auto deep = sub / "deep";
    const auto file = root / L"abc-\U0001f600.txt";
    const auto outside = tmp.path / "sibling";
    check(fs::create_directories(deep));
    check(fs::create_directories(outside / "child"));
    write_file(file);
    fs::create_hard_link(file, root / "second.txt");
    const auto base = utf8(root.native());
    const auto expected = stat_entry(root).ref;
    const auto nested = utf8(sub.filename().native()) + "\\deep";
    check(list(base, nested, stat_entry(deep).ref).empty());

    const auto link = root / "link";
    junction(link, outside);
    rejects([&] { list(base, "link", 0); });
    rejects([&] { list(base, "link\\child", 0); });
    rejects([&] { list(utf8(link.native()), "", 0); });
    rejects([&] { list(utf8(link.native()) + "\\", "", 0); });
    const auto entries = list(base, "", expected);
    check(entries.size() == 3);
    for (const auto& path : {file, sub, root / "second.txt"}) {
        const auto stat = stat_entry(path);
        const auto& row = entries.at(stat.name);
        check(row.ref == stat.ref && row.size == stat.size && row.mtime == stat.mtime &&
              row.directory == stat.directory);
    }
    check(RemoveDirectoryW(link.c_str()));

    rejects([&] { list(base, "", expected + 1); });
    rejects([&] { list(base, nested, expected); });
    for (const auto* name : {"..", ".", "..\\sibling", "\\sibling", "C:\\", "a/b",
                             "a\\\\b", "second.txt", "second.txt:stream", "missing"})
        rejects([&] { list(base, name, 0); });
    rejects([&] { list(base, std::string_view("x\0y", 3), 0); });

    // More records than fit in one request. Verify every name across continuations.
    for (int i = 0; i < 640; ++i)
        write_file(deep / ("long-name-" + std::to_string(i) + ".dat"));
    const auto many = list(base, nested, stat_entry(deep).ref);
    check(many.size() == 640);
    for (int i = 0; i < 640; ++i) {
        const auto& e = many.at("long-name-" + std::to_string(i) + ".dat");
        check(!e.directory && e.size == 5 && e.ref);
    }

    bool changed = false;
    rejects([&] {
        ntfs_list(base, nested, 0, [&](Entry) {
            if (!changed) {
                write_file(deep / "created-during-enumeration");
                changed = true;
            }
        });
    });
    check(changed);
    std::cout << "NTFS directory listing passed\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
