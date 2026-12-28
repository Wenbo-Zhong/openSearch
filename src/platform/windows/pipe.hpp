// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "engine.hpp"
#include "win.hpp"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace opens::ipc {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
inline constexpr wchar_t service_name[] = L"OpenSearchIndexer";
inline constexpr wchar_t endpoint[] = LR"(\\.\pipe\openSearch.Indexer.v1)";
inline constexpr DWORD max_request = 192 * 1024, max_reply = 36 * 1024 * 1024;
inline constexpr size_t page_size = 128;
enum Code : Id { status=1, search, page, changed, wait_change, ok=100, stale, error };
inline void require(bool valid) {
    if (!valid) throw std::runtime_error("Invalid index service message");
}
inline std::wstring test_name() {
#ifdef OPENSEARCH_TEST_ENDPOINT
    wchar_t value[65]{};
    auto n = GetEnvironmentVariableW(L"OPEN_SEARCH_TEST_PIPE",value,65);
    if (!n) return {};
    require(n>=12 && n<=64 && std::wstring_view(value,n).find_first_not_of(
        L"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-")==std::wstring_view::npos);
    return std::wstring(endpoint)+L".test."+value;
#else
    return {};
#endif
}
inline Handle event() {
    Handle h(CreateEventW(nullptr,TRUE,FALSE,nullptr),CloseHandle);
    if (!h) win_error("CreateEvent",GetLastError());
    return h;
}

// An OVERLAPPED and its buffer stay alive until completion, even on shutdown.
inline DWORD wait(HANDLE h, OVERLAPPED& op, std::stop_token stop, ULONGLONG until) {
    DWORD bytes=0;
    for (;;) {
        if (stop.stop_requested() || (until && GetTickCount64() >= until)) {
            CancelIoEx(h,&op);
            GetOverlappedResult(h,&op,&bytes,TRUE);
            if (stop.stop_requested()) throw SearchCancelled{};
            throw std::runtime_error("Index service timeout");
        }
        auto result=WaitForSingleObject(op.hEvent,25);
        if (result==WAIT_TIMEOUT) continue;
        if (result!=WAIT_OBJECT_0) {
            CancelIoEx(h,&op);
            GetOverlappedResult(h,&op,&bytes,TRUE);
            throw std::runtime_error("Pipe wait failed");
        }
        if (!GetOverlappedResult(h,&op,&bytes,FALSE)) win_error("Pipe IO",GetLastError());
        return bytes;
    }
}
inline void transfer(HANDLE h, bool send, void* buffer, DWORD size,
                     std::stop_token stop, ULONGLONG until) {
    auto ready=event();
    auto data=static_cast<char*>(buffer);
    while (size) {
        if (stop.stop_requested()) throw SearchCancelled{};
        OVERLAPPED op{};
        op.hEvent=ready.get();
        DWORD n=0;
        if (!(send ? WriteFile(h,data,size,&n,&op) : ReadFile(h,data,size,&n,&op))) {
            if (GetLastError()!=ERROR_IO_PENDING) win_error("Pipe transfer",GetLastError());
            n=wait(h,op,stop,until);
        }
        if (!n || n>size) throw std::runtime_error("Index service disconnected");
        size-=n;
        data+=n;
    }
}

// Local little-endian Win64 only. Length-prefix every field and bound frames
// before allocation. Neither side accepts file handles or filesystem commands.
struct Message {
    std::string bytes;
    size_t pos=0;
    Message& put(Id value) {
        bytes.append(reinterpret_cast<const char*>(&value),sizeof(value));
        return *this;
    }
    Message& put(std::string_view value) {
        put(value.size());
        bytes.append(value);
        return *this;
    }
    Id number() {
        require(bytes.size()-pos>=sizeof(Id));
        Id value;
        std::memcpy(&value,bytes.data()+pos,sizeof(value));
        pos+=sizeof(value);
        return value;
    }
    std::string_view str(size_t max=131072) {
        auto n=number();
        require(n<=max && n<=bytes.size()-pos);
        auto value=std::string_view(bytes).substr(pos,n);
        pos+=n;
        return value;
    }
    void end() const { require(pos==bytes.size()); }
    void write(HANDLE h, DWORD max, std::stop_token stop) {
        require(bytes.size()<=max);
        DWORD n=static_cast<DWORD>(bytes.size());
        auto until=GetTickCount64()+10000;
        transfer(h,true,&n,sizeof(n),stop,until);
        transfer(h,true,bytes.data(),n,stop,until);
    }
    static Message read(HANDLE h, DWORD max, std::stop_token stop, DWORD timeout) {
        DWORD n=0;
        transfer(h,false,&n,sizeof(n),stop,timeout ? GetTickCount64()+timeout : 0);
        require(n>=sizeof(Id) && n<=max);
        Message out;
        out.bytes.resize(n);
        transfer(h,false,out.bytes.data(),n,stop,GetTickCount64()+10000);
        return out;
    }
};
} // namespace opens::ipc
