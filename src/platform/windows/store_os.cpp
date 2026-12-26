// SPDX-License-Identifier: GPL-3.0-or-later
#include "store_os.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stdexcept>
#include <system_error>

namespace opens::store_os {
std::uint64_t tick_us() noexcept {
    static const auto hz=[] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<std::uint64_t>(f.QuadPart);
    }();
    LARGE_INTEGER tick{};
    QueryPerformanceCounter(&tick);
    auto t=static_cast<std::uint64_t>(tick.QuadPart);
    return (t/hz)*1000000+(t%hz)*1000000/hz;
}

struct Lease::Handle {
    HANDLE file = INVALID_HANDLE_VALUE;
    ~Handle() {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};

Lease::~Lease() = default;

Lease::Lease(const std::filesystem::path& path, bool read_header) : handle_(std::make_unique<Handle>()) {
    if (path.relative_path().native().find(L':') != std::wstring::npos)
        throw std::runtime_error("Invalid local database path");

    auto h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    const auto status = GetLastError();
    if (h == INVALID_HANDLE_VALUE)
        throw std::system_error(status, std::system_category(), "Open database file");
    handle_->file = h;
    created = status != ERROR_ALREADY_EXISTS;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) || info.nNumberOfLinks != 1 ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        throw std::runtime_error("Database must be a regular file with a single link");

    // The byte at 2^48 is beyond SQLite's maximum database size.
    OVERLAPPED offset{};
    offset.OffsetHigh = 0x10000;
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &offset))
        throw std::runtime_error("OpenSearch database is already in use");
    if (created || !read_header) return;

    DWORD n{};
    if (!ReadFile(h, header.data(), static_cast<DWORD>(header.size()), &n, nullptr)
        || n != header.size())
        throw std::runtime_error("Cannot read database header");
}

bool valid_component(std::string_view name) {
    return name.find_first_of("\\:") == std::string_view::npos;
}

} // namespace opens::store_os
