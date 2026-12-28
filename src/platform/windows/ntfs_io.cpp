// SPDX-License-Identifier: GPL-3.0-or-later
#include "ntfs_io.hpp"
#include "win.hpp"

#include <windows.h>
#include <winioctl.h>

#include <limits>
#include <stdexcept>
#include <string_view>

namespace opens {
namespace {

// MinGW-w64 exposes the original (V0) structures under their unsuffixed names.
#ifdef __MINGW32__
using EnumRequest = MFT_ENUM_DATA;
using ReadRequest = READ_USN_JOURNAL_DATA;
using QueryResult = USN_JOURNAL_DATA;
#else
using EnumRequest = MFT_ENUM_DATA_V0;
using ReadRequest = READ_USN_JOURNAL_DATA_V0;
using QueryResult = USN_JOURNAL_DATA_V0;
#endif
static_assert(sizeof(EnumRequest) == 24 && sizeof(ReadRequest) == 40 &&
              sizeof(QueryResult) == 56);

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr DWORD buffer_size = 1024 * 1024;
constexpr auto max_usn = (std::numeric_limits<USN>::max)();

Handle open_existing(const std::wstring& name, DWORD access, DWORD flags, const char* operation) {
    const auto h = CreateFileW(name.c_str(), access,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) win_error(operation, GetLastError());
    return Handle(h, CloseHandle);
}

// Resolve the actual containing volume, including volumes mounted below a drive root.
std::wstring volume_device(HANDLE root) {
    std::wstring path(512, L'\0');
    for (;;) {
        const DWORD n = GetFinalPathNameByHandleW(root, path.data(), DWORD(path.size()),
                                                   VOLUME_NAME_GUID);
        if (!n) win_error("GetFinalPathNameByHandleW(volume GUID)", GetLastError());
        if (n < path.size()) {
            path.resize(n);
            break;
        }
        path.resize(n + 1);
    }
    const auto end = path.find(L"}\\");
    if (!path.starts_with(L"\\\\?\\Volume{") || end == std::wstring::npos)
        throw std::runtime_error("NTFS indexing requires a local volume GUID");
    path.resize(end + 1); // Without a trailing separator CreateFile opens the volume.
    return path;
}

struct Identity {
    std::wstring device;
    std::uint64_t volume, ref;
    bool operator==(const Identity&) const = default;
};

Identity identify(const std::wstring& path) {
    const auto root = open_existing(path, FILE_READ_ATTRIBUTES, FILE_FLAG_BACKUP_SEMANTICS,
                                    "Open NTFS root");
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(root.get(), &info))
        win_error("GetFileInformationByHandle(root)", GetLastError());
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        throw std::runtime_error("NTFS root is not a directory");

    wchar_t fs[32]{};
    if (!GetVolumeInformationByHandleW(root.get(), nullptr, 0, nullptr, nullptr, nullptr,
                                       fs, 32))
        win_error("GetVolumeInformationByHandleW(root)", GetLastError());
    if (std::wstring_view(fs) != L"NTFS")
        throw std::runtime_error("USN indexing requires NTFS");

    FILE_ID_INFO id{};
    if (!GetFileInformationByHandleEx(root.get(), FileIdInfo, &id, sizeof(id)))
        win_error("GetFileInformationByHandleEx(FileIdInfo)", GetLastError());
    return {volume_device(root.get()), id.VolumeSerialNumber,
            (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
}

// EOF only ends MFT enumeration. Journal gaps and access errors propagate unchanged.
DWORD fetch(HANDLE volume, DWORD code, void* request, DWORD input_size, std::byte* output) {
    DWORD used = 0;
    if (!DeviceIoControl(volume, code, request, input_size, output, buffer_size, &used, nullptr)) {
        const auto error = GetLastError();
        if (error == ERROR_HANDLE_EOF && code == FSCTL_ENUM_USN_DATA) return 0;
        if (error != ERROR_MORE_DATA || used <= 8)
            win_error(code == FSCTL_ENUM_USN_DATA ? "FSCTL_ENUM_USN_DATA"
                                                  : "FSCTL_READ_USN_JOURNAL", error);
    }
    if (used < 8 || used > buffer_size)
        throw std::runtime_error("Invalid NTFS response size");
    return used;
}
} // namespace

struct NtfsIo::Impl {
    std::wstring path;
    Identity identity;
    Handle volume;

    explicit Impl(const std::string& root)
        : path(long_path(root)), identity(identify(path)),
          volume(open_existing(identity.device, GENERIC_READ, 0, "Open NTFS volume read-only")) {}
};

NtfsIo::NtfsIo(const std::string& root) {
    if (root.size() < 3 || root[1] != ':' || root[2] != '\\' ||
        root.find('\0') != std::string::npos)
        throw std::invalid_argument("Expected absolute local Windows root");
    impl_ = std::make_unique<Impl>(root);
}
NtfsIo::~NtfsIo() = default;

NtfsIdPaths NtfsIo::paths_by_id(Id ref) const {
    // Use the already pinned volume, never a user-supplied pathname. A
    // successful open alone does not prove there are no other link names.
    FILE_ID_DESCRIPTOR key{};
    key.dwSize=sizeof(key);
    key.Type=FileIdType;
    key.FileId.QuadPart=static_cast<LONGLONG>(ref);
    const auto raw=OpenFileById(impl_->volume.get(),&key,FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,
        FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT);
    if (raw==INVALID_HANDLE_VALUE) {
        switch (GetLastError()) {
        case ERROR_FILE_NOT_FOUND: return {NtfsIdPaths::missing};
        case ERROR_ACCESS_DENIED: return {NtfsIdPaths::denied};
        case ERROR_SHARING_VIOLATION: return {NtfsIdPaths::sharing};
        case ERROR_DELETE_PENDING: return {NtfsIdPaths::pending};
        default: return {};
        }
    }
    Handle file(raw,CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw,&info)) return {};
    if (((Id(info.nFileIndexHigh)<<32)|info.nFileIndexLow)!=ref) return {NtfsIdPaths::mismatch};
    if (info.nNumberOfLinks!=1) return {NtfsIdPaths::links};
    if (info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) return {NtfsIdPaths::reparse};
    const auto& device=impl_->identity.device;
    std::wstring path(512,L'\0');
    for (;;) {
        DWORD n=GetFinalPathNameByHandleW(raw,path.data(),DWORD(path.size()),VOLUME_NAME_GUID);
        if (!n || n>32768) return {NtfsIdPaths::path_error};
        if (n<path.size()) {path.resize(n);break;}
        path.resize(n+1);
    }
    if (!path.starts_with(device) || path.size()<=device.size()+1 || path[device.size()]!=L'\\')
        return {NtfsIdPaths::path_error};
    FILE_STANDARD_INFO final{};
    if (!GetFileInformationByHandleEx(raw,FileStandardInfo,&final,sizeof(final))) return {};
    if (final.DeletePending) return {NtfsIdPaths::pending};
    if (final.NumberOfLinks!=1) return {NtfsIdPaths::links};
    return {NtfsIdPaths::complete,{utf8(std::wstring_view(path).substr(device.size()+1))}};
}

Journal NtfsIo::query() const {
    const auto& id = impl_->identity;
    if (identify(impl_->path) != id)
        throw std::runtime_error("NTFS root identity changed");
    QueryResult state{};
    DWORD used = 0;
    if (!DeviceIoControl(impl_->volume.get(), FSCTL_QUERY_USN_JOURNAL, nullptr, 0,
                         &state, sizeof(state), &used, nullptr))
        win_error("FSCTL_QUERY_USN_JOURNAL", GetLastError());
    if (used != sizeof(state) || state.FirstUsn < 0 || state.LowestValidUsn < 0 ||
        state.FirstUsn > state.NextUsn || state.LowestValidUsn > state.NextUsn)
        throw std::runtime_error("Invalid NTFS journal state");

    return {id.volume, id.ref, state.UsnJournalID, std::uint64_t(state.FirstUsn),
            std::uint64_t(state.LowestValidUsn), std::uint64_t(state.NextUsn)};
}

void NtfsIo::enumerate(const std::function<void(const UsnEntry&)>& accept) const {
    auto buffer = std::make_unique_for_overwrite<std::byte[]>(buffer_size);
    EnumRequest request{};
    request.HighUsn = max_usn;
    while (const auto used = fetch(impl_->volume.get(), FSCTL_ENUM_USN_DATA,
                                   &request, sizeof(request), buffer.get())) {
        request.StartFileReferenceNumber = parse_usn_batch(
            {buffer.get(), used}, UsnStream::mft_edges, request.StartFileReferenceNumber, accept);
    }
}

std::uint64_t NtfsIo::read(std::uint64_t journal, std::uint64_t cursor,
                           const std::function<void(const UsnEntry&)>& accept) const {
    if (cursor > std::uint64_t(max_usn)) throw std::invalid_argument("USN out of range");
    ReadRequest request{}; // No wait for new data, no close-only filtering.
    request.StartUsn = static_cast<USN>(cursor);
    request.ReasonMask = 0xffffffffu;
    request.UsnJournalID = journal;
    auto buffer = std::make_unique_for_overwrite<std::byte[]>(buffer_size);
    const auto used = fetch(impl_->volume.get(), FSCTL_READ_USN_JOURNAL,
                            &request, sizeof(request), buffer.get());
    return parse_usn_batch({buffer.get(), used}, UsnStream::journal, cursor, accept);
}

} // namespace opens
