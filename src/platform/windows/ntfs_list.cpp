// SPDX-License-Identifier: GPL-3.0-or-later
#include "ntfs_io.hpp"
#include "ntfs.hpp"
#include "win.hpp"

#include <windows.h>
#include <winternl.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <stdexcept>

namespace opens {
namespace {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

void validate_component(std::wstring_view name) {
    if (name.empty() || name.size() > 255 || name == L"." || name == L".." ||
        name.find_first_of(L"\\/:") != name.npos || name.find(L'\0') != name.npos)
        throw std::runtime_error("Invalid NTFS directory component");
}

void validate_path(std::wstring_view relative) {
    if (relative.empty()) return;
    if (relative.size() > 32767) throw std::runtime_error("NTFS relative path too long");
    for (;;) {
        const auto pos = relative.find(L'\\');
        validate_component(relative.substr(0, pos));
        if (pos == relative.npos) return;
        relative.remove_prefix(pos + 1);
    }
}

struct Stamp {
    DWORD volume;
    Id ref;
    LONGLONG modified, changed;
    bool operator==(const Stamp&) const = default;
};

Stamp inspect(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION id{};
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandle(handle, &id) ||
        !GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)))
        win_error("Inspect NTFS directory", GetLastError());
    if (!(basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        throw std::runtime_error("Expected an ordinary NTFS directory");
    return {id.dwVolumeSerialNumber, (Id(id.nFileIndexHigh) << 32) | id.nFileIndexLow,
            basic.LastWriteTime.QuadPart, basic.ChangeTime.QuadPart};
}

std::wstring list_root(std::string_view base) {
    if (base.size() < 3 || base[1] != ':' || base[2] != '\\' || base.find('\0') != base.npos)
        throw std::invalid_argument("Expected absolute local Windows root");
    while (base.size() > 3 && base.back() == '\\') base.remove_suffix(1);
    return long_path(base);
}

UNICODE_STRING counted(std::wstring& text) {
    const auto bytes = static_cast<USHORT>(text.size() * sizeof(wchar_t));
    return {bytes, bytes, text.data()};
}

// Both callers validate the component boundaries and length before opening.
// OPEN_REPARSE_POINT alone only covers the final component.
NTSTATUS open_relative(HANDLE parent, std::wstring& relative, bool directory, HANDLE& out) {
    static const auto open = std::bit_cast<decltype(&NtOpenFile)>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenFile"));
    if (!open) throw std::runtime_error("NtOpenFile unavailable");
    auto name = counted(relative);
    OBJECT_ATTRIBUTES attrs{};
    attrs.Length = sizeof(attrs);
    attrs.RootDirectory = parent;
    attrs.ObjectName = &name;
    attrs.Attributes = OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE;
    IO_STATUS_BLOCK result{};
    return open(&out, FILE_READ_ATTRIBUTES | SYNCHRONIZE | (directory ? FILE_LIST_DIRECTORY : 0),
                &attrs, &result, share, FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT |
                (directory ? FILE_DIRECTORY_FILE : 0));
}

Handle open_directory(const std::wstring& root, std::wstring& relative, bool volume = false,
                      bool audit=false) {
    const auto h = CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, share,
                               nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) win_error("Open NTFS list root", GetLastError());
    Handle base(h, CloseHandle);
    if (relative.empty()) return base;
    inspect(h);
    HANDLE dir = nullptr;
    const auto status = open_relative(h, relative, true, dir);
    // Only an explicitly selected whole-volume crawl tolerates protected
    // children and names that vanished during the walk. Opening the root,
    // unsupported APIs and media/I/O errors still fail the transaction.
    if (volume) {
        if (audit && static_cast<ULONG>(status)==0xc0000043u)
            throw std::runtime_error("Sharing violation during volume verification");
        switch (static_cast<ULONG>(status)) {
        case 0xc0000022u: // STATUS_ACCESS_DENIED
        case 0xc0000034u: // STATUS_OBJECT_NAME_NOT_FOUND
        case 0xc000003au: // STATUS_OBJECT_PATH_NOT_FOUND
        case 0xc0000043u: // STATUS_SHARING_VIOLATION
        case 0xc0000056u: // STATUS_DELETE_PENDING
        case 0xc0000103u: // STATUS_NOT_A_DIRECTORY
        case 0xc000050bu: // STATUS_REPARSE_POINT_ENCOUNTERED
            return Handle(nullptr, CloseHandle);
        }
    }
    if (status != 0)
        throw std::runtime_error("Open NTFS subdirectory failed (NTSTATUS " +
                                 std::to_string(static_cast<ULONG>(status)) + ")");
    return Handle(dir, CloseHandle);
}

// A successful open can match a DOS alias or different spelling. Ask the
// same parent for just this name and require its long name and FRN to agree.
bool exact_child(HANDLE parent, std::wstring& leaf, Id ref) {
    using Query = NTSTATUS (NTAPI *)(HANDLE,HANDLE,PIO_APC_ROUTINE,PVOID,PIO_STATUS_BLOCK,
                                    PVOID,ULONG,FILE_INFORMATION_CLASS,BOOLEAN,PUNICODE_STRING,BOOLEAN);
    static const auto query = std::bit_cast<Query>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryDirectoryFile"));
    if (!query) return false;
    auto name = counted(leaf);
    IO_STATUS_BLOCK result{};
    alignas(8) std::array<std::byte,1024> buffer{};
    const auto status = query(parent,nullptr,nullptr,nullptr,&result,buffer.data(),ULONG(buffer.size()),
                              FileIdBothDirectoryInformation,TRUE,&name,TRUE);
    constexpr auto header = offsetof(FILE_ID_BOTH_DIR_INFO,FileName);
    if (status != 0 || result.Information > buffer.size() ||
        result.Information < header + name.Length) return false;
    FILE_ID_BOTH_DIR_INFO row{};
    std::memcpy(&row,buffer.data(),header);
    return !row.NextEntryOffset && row.FileNameLength == name.Length && Id(row.FileId.QuadPart) == ref &&
           !(row.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
           std::memcmp(buffer.data()+header,leaf.data(),name.Length) == 0;
}

using Buffer = std::array<std::byte, 64 * 1024>;

template<class Info = FILE_ID_BOTH_DIR_INFO>
void visit_page(const Buffer& page, const EntrySink& emit, bool volume) {
    constexpr auto header = offsetof(Info, FileName);
    for (std::size_t pos = 0;;) {
        const auto left = page.size() - pos;
        if (left < header) throw std::runtime_error("Truncated NTFS directory record");
        Info record{};
        std::memcpy(&record, page.data() + pos, header);
        const auto len = record.FileNameLength;
        const auto step = record.NextEntryOffset;
        wchar_t name[255];
        if (!len || len % sizeof(wchar_t) || len > sizeof(name) || len > left - header ||
            (step && (step % 8 || step < header + len || step > left - header)))
            throw std::runtime_error("Invalid NTFS directory record bounds");
        std::memcpy(name, page.data() + pos + header, len);
        const std::wstring_view leaf(name, len / sizeof(wchar_t));
        if (leaf != L"." && leaf != L".." &&
            !(record.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
            (!volume || volume_leaf_supported(leaf))) {
            validate_component(leaf);
            const bool dir = (record.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            Id ref = 0;
            if constexpr (requires { record.FileId; }) {
                ref = Id(record.FileId.QuadPart);
                if (!ref) throw std::runtime_error("Invalid NTFS directory reference");
            }
            if (!dir && record.EndOfFile.QuadPart < 0)
                throw std::runtime_error("Invalid NTFS directory entry");
            emit({utf8(leaf), dir ? 0 : Id(record.EndOfFile.QuadPart),
                  Id(record.LastWriteTime.QuadPart), dir, ref});
        }
        if (!step) break;
        pos += step;
    }
}
void read_directory(HANDLE handle, bool refs, const EntrySink& emit, bool volume = false) {
    alignas(8) Buffer page;
    auto mode = refs ? FileIdBothDirectoryRestartInfo : FileFullDirectoryRestartInfo;
    for (;;) {
        // This API exposes only the linked entries, not a byte count.
        page.fill(std::byte{});
        if (!GetFileInformationByHandleEx(handle, mode, page.data(), DWORD(page.size()))) {
            const auto error = GetLastError();
            if (error == ERROR_NO_MORE_FILES) break;
            win_error("Read NTFS directory", error);
        }
        if (refs) visit_page(page, emit, volume);
        else visit_page<FILE_FULL_DIR_INFO>(page, emit, volume);
        mode = refs ? FileIdBothDirectoryInfo : FileFullDirectoryInfo;
    }
}
} // namespace

void volume_list(const std::string& root, std::string_view relative, Id expected,
                 const EntrySink& emit, bool audit) {
    auto path = wide(relative);
    validate_path(path);
    const auto handle = open_directory(list_root(root), path, true,audit);
    if (!handle) return;
    const auto before = inspect(handle.get());
    if (expected && expected != before.ref) {
        if (relative.empty()) throw std::runtime_error("Volume root identity changed");
        return; // Replaced directory; replay will reconcile the parent.
    }
    read_directory(handle.get(), expected != 0, emit, true);
}

void ntfs_list(const std::string& absolute_root_utf8, std::string_view relative,
               std::uint64_t expected_ref, const EntrySink& emit) {
    const auto root = list_root(absolute_root_utf8);
    auto path = wide(relative);
    validate_path(path);
    const auto handle = open_directory(root, path);
    const auto before = inspect(handle.get());
    if (expected_ref && expected_ref != before.ref)
        throw std::runtime_error("NTFS directory FRN changed");
    read_directory(handle.get(), true, emit);

    // Reopening detects renames and replacements even while the original handle lives.
    const auto current = open_directory(root, path);
    if (inspect(current.get()) != before)
        throw DirectoryChanged{};
}

Probe ntfs_probe(const std::string& root, std::string_view parent, Id expected,
                 std::string_view leaf) try {
    // Do not allow NT wildcard or DOS wildcard characters in the name filter.
    if (!expected || leaf.find_first_of("*?<>\"") != leaf.npos) return {};
    auto name = wide(leaf);
    validate_component(name);
    auto path = wide(parent);
    validate_path(path);
    const auto base = list_root(root);
    const auto folder = open_directory(base,path);
    const auto before = inspect(folder.get());
    if (before.ref != expected) return {};

    HANDLE child = nullptr;
    const auto status = open_relative(folder.get(),name,false,child);
    Probe out;
    if (ULONG(status) == 0xc0000034u) { // STATUS_OBJECT_NAME_NOT_FOUND for this one component
        out.state = ProbeState::missing;
    } else {
        if (status != 0) return {};
        const Handle handle(child,CloseHandle);
        BY_HANDLE_FILE_INFORMATION info{};
        FILE_STANDARD_INFO standard{};
        if (!GetFileInformationByHandle(child,&info) ||
            !GetFileInformationByHandleEx(child,FileStandardInfo,&standard,sizeof(standard)) ||
            info.dwVolumeSerialNumber != before.volume || standard.DeletePending ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))) return {};
        const bool dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (!dir && standard.NumberOfLinks > 1) return {ProbeState::multiple_links};
        if (!dir && (!standard.NumberOfLinks || standard.EndOfFile.QuadPart < 0)) return {};
        const Id ref = (Id(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        if (!ref || !exact_child(folder.get(),name,ref)) return {};
        const auto& m = info.ftLastWriteTime;
        out.state = ProbeState::present;
        out.entry = {std::string(leaf),dir ? 0 : Id(standard.EndOfFile.QuadPart),
                     (Id(m.dwHighDateTime) << 32) | m.dwLowDateTime,dir,ref};
    }
    if (inspect(open_directory(base,path).get()) != before) return {};
    out.parent_mtime = Id(before.modified);
    return out;
} catch (const std::runtime_error&) {
    return {};
} catch (const std::invalid_argument&) {
    return {};
}

} // namespace opens
