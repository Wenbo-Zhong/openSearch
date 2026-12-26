// SPDX-License-Identifier: GPL-3.0-or-later
#include "mapping.hpp"
#include "store_validation.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
#include <stdexcept>
#include <system_error>

namespace opens::bio {
namespace {
[[noreturn]] void fail(const char* operation) {
    const auto code=GetLastError();
    throw std::system_error(static_cast<int>(code),std::system_category(),operation);
}

std::wstring native(const std::string& utf8) {
    namespace fs=std::filesystem;
    validation::validate_utf8(utf8);
    const auto path=fs::absolute(fs::path(std::u8string(utf8.begin(),utf8.end()))).lexically_normal();
    const auto& s=path.native();
    if (!path.has_filename() || path.relative_path().native().find(L':')!=std::wstring::npos ||
        s.starts_with(L"\\\\.\\"))
        throw std::runtime_error("Invalid binary database filename");
    if (s.starts_with(L"\\\\?\\")) return s;
    if (s.starts_with(L"\\\\")) return L"\\\\?\\UNC\\"+s.substr(2);
    return L"\\\\?\\"+s;
}
} // namespace

struct Mapping::Impl {
    HANDLE file=INVALID_HANDLE_VALUE;
    HANDLE section=nullptr;
    const std::uint8_t* data=nullptr;
    std::size_t size=0;

    ~Impl() {
        if (data) UnmapViewOfFile(data);
        if (section) CloseHandle(section);
        if (file!=INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};

Mapping::Mapping(const std::string& path) : impl_(std::make_unique<Impl>()) {
    auto& m=*impl_;
    // Retain the file handle without write/delete sharing until the view
    // has been released. Validate the very handle used to create the section.
    m.file=CreateFileW(native(path).c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                       FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
    if (m.file==INVALID_HANDLE_VALUE) fail("Open mapped database");
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(m.file,&info)) fail("Inspect mapped database");
    if (GetFileType(m.file)!=FILE_TYPE_DISK || info.nNumberOfLinks!=1 ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        throw std::runtime_error("Expected regular single-link binary database");
    const auto bytes=(std::uint64_t(info.nFileSizeHigh)<<32) | info.nFileSizeLow;
    if (bytes>PTRDIFF_MAX) throw std::length_error("Binary database too large to map");
    if (!bytes) return;
    m.size=static_cast<std::size_t>(bytes);
    m.section=CreateFileMappingW(m.file,nullptr,PAGE_READONLY,0,0,nullptr);
    if (!m.section) fail("Create database mapping");
    m.data=static_cast<const std::uint8_t*>(MapViewOfFile(m.section,FILE_MAP_READ,0,0,m.size));
    if (!m.data) fail("Map binary database");
}

Mapping::~Mapping()=default;

std::span<const std::uint8_t> Mapping::view() const noexcept {
    return {impl_->data,impl_->size};
}
} // namespace opens::bio
