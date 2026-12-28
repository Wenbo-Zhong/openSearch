// SPDX-License-Identifier: GPL-3.0-or-later
#include "service_client.hpp"
#include "pipe.hpp"
#include <winsvc.h>

namespace opens {
namespace {
using namespace ipc;
void verify_server(HANDLE pipe,bool test) {
    ULONG pid=0;
    if (!GetNamedPipeServerProcessId(pipe,&pid)) win_error("Pipe server",GetLastError());
    if (test) {
        // Isolated test servers must run in the same logon with the same
        // integrity level. Never send a request to an arbitrary local process.
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid),CloseHandle);
        auto identity=[](HANDLE h) {
            HANDLE raw=nullptr;
            if (!OpenProcessToken(h,TOKEN_QUERY,&raw)) win_error("Test server token",GetLastError());
            Handle token(raw,CloseHandle);
            TOKEN_STATISTICS stats{};
            DWORD n=0;
            require(GetTokenInformation(raw,TokenStatistics,&stats,sizeof(stats),&n));
            GetTokenInformation(raw,TokenIntegrityLevel,nullptr,0,&n);
            std::vector<BYTE> buf(n);
            require(GetTokenInformation(raw,TokenIntegrityLevel,buf.data(),n,&n));
            auto sid=reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data())->Label.Sid;
            return std::make_tuple(stats.AuthenticationId.HighPart,stats.AuthenticationId.LowPart,
                                   *GetSidSubAuthority(sid,*GetSidSubAuthorityCount(sid)-1));
        };
        if (!process || identity(process.get())!=identity(GetCurrentProcess()))
            throw std::runtime_error("Test server identity not verified");
        return;
    }
    using Service=std::unique_ptr<std::remove_pointer_t<SC_HANDLE>,decltype(&CloseServiceHandle)>;
    Service scm(OpenSCManagerW(nullptr,nullptr,SC_MANAGER_CONNECT),CloseServiceHandle);
    if (!scm) win_error("Service manager",GetLastError());
    Service service(OpenServiceW(scm.get(),service_name,SERVICE_QUERY_STATUS),CloseServiceHandle);
    if (!service) win_error("OpenSearchIndexer",GetLastError());
    SERVICE_STATUS_PROCESS status{};
    DWORD bytes=0;
    if (!QueryServiceStatusEx(service.get(),SC_STATUS_PROCESS_INFO,
            reinterpret_cast<BYTE*>(&status),sizeof(status),&bytes) ||
            !pid || status.dwProcessId!=pid || status.dwCurrentState!=SERVICE_RUNNING)
        throw std::runtime_error("Indexer identity not verified");
}
Handle connect(std::stop_token stop) {
    auto test=test_name();
    auto path=test.empty()?endpoint:test.c_str();
    for (int i=0;i<50;++i) {
        if (stop.stop_requested()) throw SearchCancelled{};
        auto h=CreateFileW(path,GENERIC_READ|FILE_WRITE_DATA,0,nullptr,OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED|SECURITY_SQOS_PRESENT|SECURITY_IMPERSONATION,nullptr);
        if (h!=INVALID_HANDLE_VALUE) {
            Handle pipe(h,CloseHandle);
            verify_server(h,!test.empty());
            return pipe;
        }
        if (GetLastError()!=ERROR_PIPE_BUSY) win_error("OpenSearchIndexer",GetLastError());
        WaitNamedPipeW(path,20);
    }
    throw std::runtime_error("Index service busy");
}
Result decode(Message& m,std::optional<size_t>& selected,size_t& offset,size_t limit) {
    Result out;
    out.generation=m.number();
    out.total=m.number();
    offset=m.number();
    auto pos=m.number();
    selected.reset();
    if (pos) {
        require(pos<=out.total);
        selected=pos-1;
    }
    auto n=m.number();
    require(n<=limit && n<=out.total-std::min(out.total,offset));
    for (size_t i=0;i<n;++i) {
        out.paths.emplace_back(m.str());
        auto size=m.number(),dir=m.number();
        require(dir<=1);
        out.info.push_back({size,dir!=0});
    }
    m.end();
    return out;
}
}
bool service_available() noexcept try {
    auto test=ipc::test_name();
    auto path=test.empty()?ipc::endpoint:test.c_str();
    return WaitNamedPipeW(path,NMPWAIT_NOWAIT)!=FALSE;
} catch (...) { return false; }

struct ServiceClient::Impl {
    Handle pipe{nullptr,CloseHandle};
    Message call(Message& request,std::stop_token token) {
        Message reply;
        try {
            if (!pipe) pipe=connect(token);
            request.write(pipe.get(),max_request,token);
            reply=Message::read(pipe.get(),max_reply,token,180000);
        } catch (...) {
            pipe.reset();
            throw;
        }
        auto code=reply.number();
        if (code==ipc::stale) throw StaleSearch{};
        if (code==ipc::error) throw std::runtime_error(std::string(reply.str()));
        require(code==ipc::ok);
        return reply;
    }
};
ServiceClient::ServiceClient():impl(std::make_unique<Impl>()) {}
ServiceClient::~ServiceClient()=default;
std::string ServiceClient::status(std::stop_token token) {
    auto m=impl->call(Message{}.put(ipc::status),token);
    std::string result(m.str());
    m.end();
    return result;
}
Result ServiceClient::search(std::string_view expression,size_t top,size_t count,
        std::string_view selected,std::optional<size_t>& selected_row,size_t& offset,std::stop_token token) {
    auto m=impl->call(Message{}.put(ipc::search).put(expression).put(top).put(count).put(selected),token);
    return decode(m,selected_row,offset,2*ipc::page_size);
}
Result ServiceClient::page(size_t offset,size_t limit,std::stop_token token) {
    require(limit<=2*ipc::page_size);
    auto m=impl->call(Message{}.put(ipc::page).put(offset).put(limit),token);
    size_t actual=0;
    std::optional<size_t> selected;
    auto out=decode(m,selected,actual,limit);
    require(actual==offset);
    return out;
}
bool ServiceClient::changed(std::stop_token token) {
    auto m=impl->call(Message{}.put(ipc::changed),token);
    auto flag=m.number();
    m.end();
    return flag!=0;
}
Id ServiceClient::wait_change(Id previous,std::stop_token token) {
    auto m=impl->call(Message{}.put(ipc::wait_change).put(previous),token);
    auto serial=m.number();
    m.end();
    return serial;
}
} // namespace opens
