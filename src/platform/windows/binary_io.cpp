// SPDX-License-Identifier: GPL-3.0-or-later
#include "binary_io.hpp"
#include "store_os.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <stdexcept>
#include <system_error>

namespace opens::bio {
namespace {
namespace fs = std::filesystem;
constexpr std::size_t chunk = 8u << 20;
using Bytes = std::span<const std::uint8_t>;

[[noreturn]] void fail(const char* op, DWORD code = GetLastError()) {
    throw std::system_error(static_cast<int>(code), std::system_category(), op);
}

fs::path native(const std::string& path) {
    if (path.empty() || path.find('\0') != std::string::npos)
        throw std::runtime_error("Invalid binary database path");
    auto p = fs::absolute(fs::path(std::u8string(path.begin(),path.end()))).lexically_normal();
    if (!p.has_filename() || p.relative_path().native().find(L':') != std::wstring::npos)
        throw std::runtime_error("Invalid binary database filename");
    auto& s = p.native();
    if (s.starts_with(L"\\\\?\\")) return p;
    if (s.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + s.substr(2);
    return L"\\\\?\\" + s;
}

struct File {
    HANDLE h = INVALID_HANDLE_VALUE;
    File() = default;
    File(const File&) = delete;
    ~File() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }

    std::uint64_t length() const {
        BY_HANDLE_FILE_INFORMATION i{};
        if (!GetFileInformationByHandle(h,&i)) fail("Inspect binary database");
        if (i.nNumberOfLinks != 1 || GetFileType(h) != FILE_TYPE_DISK ||
            (i.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
            throw std::runtime_error("Expected regular single-link binary database");
        return (std::uint64_t(i.nFileSizeHigh) << 32) | i.nFileSizeLow;
    }

    bool seek(std::uint64_t end) const {
        LARGE_INTEGER offset{};
        offset.QuadPart = static_cast<LONGLONG>(end);
        return SetFilePointerEx(h,offset,nullptr,FILE_BEGIN);
    }

    void write_all(Bytes data) const {
        while (!data.empty()) {
            DWORD n = 0;
            if (!WriteFile(h,data.data(),DWORD(std::min(chunk,data.size())),&n,nullptr))
                fail("Write binary database");
            if (!n) throw std::runtime_error("Short binary database write");
            data = data.subspan(n);
        }
    }
    void flush() const {
        if (!FlushFileBuffers(h)) fail("Flush binary database");
    }
};
} // namespace

std::vector<std::uint8_t> read(const std::string& path) {
    File file;
    file.h = CreateFileW(native(path).c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
    if (file.h == INVALID_HANDLE_VALUE) fail("Open binary database");
    std::vector<std::uint8_t> data(file.length());
    for (std::size_t i = 0; i < data.size();) {
        DWORD n = 0;
        if (!ReadFile(file.h,data.data()+i,DWORD(std::min(chunk,data.size()-i)),&n,nullptr))
            fail("Read binary database");
        if (!n) throw std::runtime_error("Short binary database read");
        i += n;
    }
    return data;
}

void replace(const std::string& path, Bytes data) {
    const auto dest = native(path);
    bool exists = false;
    {
        File old;
        old.h = CreateFileW(dest.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (old.h != INVALID_HANDLE_VALUE) {
            old.length();
            exists = true;
        } else if (GetLastError() != ERROR_FILE_NOT_FOUND) fail("Inspect binary destination");
    }
    static std::atomic<unsigned> seq{};
    const auto prefix = L".opens-" + std::to_wstring(GetCurrentProcessId()) + L"-";
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        const auto tmp = dest.parent_path() / (prefix + std::to_wstring(seq++) + L".tmp");
        if (CompareStringOrdinal(tmp.c_str(),-1,dest.c_str(),-1,TRUE) == CSTR_EQUAL) continue;
        File file;
        file.h = CreateFileW(tmp.c_str(),GENERIC_WRITE | DELETE,FILE_SHARE_DELETE,nullptr,
                             CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (file.h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS) continue;
            fail("Create temporary database");
        }
        try {
            file.write_all(data);
            file.flush();
            // Keep the source handle pinned across the same-directory rename.
            DWORD flags = MOVEFILE_WRITE_THROUGH | (exists ? MOVEFILE_REPLACE_EXISTING : 0);
            if (!MoveFileExW(tmp.c_str(),dest.c_str(),flags)) fail("Publish binary database");
        } catch (...) {
            FILE_DISPOSITION_INFO discard{TRUE};
            SetFileInformationByHandle(file.h,FileDispositionInfo,&discard,sizeof(discard));
            throw;
        }
        return;
    }
    throw std::runtime_error("Cannot reserve temporary database name");
}

struct Appender::Impl {
    File file;
    fs::path path;
    explicit Impl(const std::string& name) : path(native(name)) {}
};

Appender::Appender(const std::string& path) : impl_(std::make_unique<Impl>(path)) {}
Appender::~Appender()=default;

AppendTiming Appender::append(std::uint64_t valid_length, Bytes data) {
    const auto start=store_os::tick_us();
    auto& file=impl_->file;
    const bool reused=file.h!=INVALID_HANDLE_VALUE;
    if (!reused) {
        file.h = CreateFileW(impl_->path.c_str(),GENERIC_READ | GENERIC_WRITE,0,nullptr,OPEN_EXISTING,
                             FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (file.h == INVALID_HANDLE_VALUE) fail("Open binary database for append");
    }
    // Keep checking link count, file kind, and length even on a pinned handle.
    const auto length = file.length();
    if (length < valid_length) throw std::runtime_error("Truncated binary database");
    if (reused && length!=valid_length) throw std::runtime_error("Unexpected binary database length");
    if (!file.seek(valid_length)) fail("Seek to last binary commit");
    if (length != valid_length && !SetEndOfFile(file.h)) fail("Trim incomplete binary commit");
    try {
        const auto ready=store_os::tick_us();
        file.write_all(data);
        const auto written=store_os::tick_us();
        file.flush();
        return {ready-start,written-ready,store_os::tick_us()-written,reused};
    } catch (...) {
        if (file.seek(valid_length) && SetEndOfFile(file.h)) FlushFileBuffers(file.h);
        throw;
    }
}
void append(const std::string& path, std::uint64_t valid_length, Bytes data) {
    Appender(path).append(valid_length,data);
}
} // namespace opens::bio
