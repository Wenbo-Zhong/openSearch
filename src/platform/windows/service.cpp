// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipe.hpp"
#include "volumes.hpp"
#include "multi.hpp"
#include "watch.hpp"
#include "service_client.hpp"
#include <winsvc.h>
#include <sddl.h>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <fstream>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <array>


namespace {
using namespace opens;
using namespace opens::ipc;
namespace fs=std::filesystem;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
// A wakeup carries no filenames. Validate the actual client's cursor separately.
struct Pulse {
    std::mutex mutex;
    std::condition_variable_any cv;
    Id serial=1;
    void notify() {
        std::lock_guard lock(mutex);
        ++serial;
        cv.notify_all();
    }
    Id wait(Id previous,std::stop_token stop,Clock::time_point deadline=Clock::now()+5s) {
        std::unique_lock lock(mutex);
        cv.wait_until(lock,stop,deadline,[&]{ return previous!=serial; });
        return serial;
    }
};
Pulse pulse;

// Only fixed internal reason codes and counters go into the private store.
// Keep at most one line of each kind; never log paths, queries or exception text.
std::string_view code(std::string_view value) {
    if (value.empty()) return "none";
    if (value.size()>48 || value.find_first_not_of("abcdefghijklmnopqrstuvwxyz_0123456789")!=value.npos)
        return "other";
    return value;
}
void record(const fs::path& path,const Stats& stats,const Update& update,
            std::chrono::milliseconds elapsed) noexcept try {
    std::ofstream out(path,std::ios::trunc);
    out<<"mode="<<code(update.mode)<<" records="<<stats.records<<" folders="<<stats.folders
       <<" scanned="<<update.scanned<<" journal="<<update.journal_records
       <<" reason="<<code(update.reason)<<" direct="<<update.direct<<" elapsed_ms="<<elapsed.count()
       <<" full="<<int(update.full_scan)<<" avoided="<<code(update.avoided_scan)
       <<" generation="<<stats.generation<<'\n';
} catch (...) {} // Diagnostics must not block mounting an otherwise usable index.

struct Disk {
    std::string label;
    std::optional<win::Volume> volume;
    std::unique_ptr<Engine> engine;
    std::unique_ptr<Watch> watcher;
    Disk(std::unique_ptr<Engine> e,std::string name,std::optional<win::Volume> v={},
         fs::path log={},Clock::time_point started=Clock::now())
        : label(std::move(name)),volume(std::move(v)),engine(std::move(e)) {
        watcher=std::make_unique<Watch>(*engine);
        const auto initial=engine->sync();
        const auto stats=engine->stats();
        Watch::Observer observe;
        if (!log.empty()) {
            record(log,stats,initial,std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-started));
            auto slow=fs::path(log).replace_extension(".slow");
            auto audit=fs::path(log).replace_extension(".audit");
            DeleteFileW(audit.c_str());
            auto avoided=fs::path(log).replace_extension(".avoided");
            DeleteFileW(slow.c_str());
            DeleteFileW(avoided.c_str());
            observe=[this,slow,audit,avoided,sampled=false](const Update& update,std::chrono::milliseconds elapsed) mutable {
                const bool sample=!sampled && !update.avoided_scan.empty();
                const bool delayed=update.full_scan || elapsed>=100ms || update.mode=="pending";
                if (!sample && !delayed) return;
                const auto current=engine->stats();
                if (update.mode=="audit" || update.mode=="audit_repeat") record(audit,current,update,elapsed);
                if (delayed) record(slow,current,update,elapsed);
                if (sample) {
                    record(avoided,current,update,elapsed);
                    sampled=true;
                }
            };
        }
        watcher->start([this,gen=stats.generation]() mutable {
            auto next=engine->stats().generation;
            if (gen!=next) { gen=next; pulse.notify(); }
        },std::move(observe));
    }
};
using Disks=std::vector<std::shared_ptr<Disk>>;
std::vector<Engine*> engines(const Disks& disks) {
    std::vector<Engine*> all;
    for (auto& d:disks) all.push_back(d->engine.get());
    return all;
}
struct View {
    Disks disks;
    std::string summary;
    MultiIndex index;
    explicit View(Disks items, std::string note={}) : disks(std::move(items)),index(engines(disks)) {
        for (auto& item:disks) {
            if (!summary.empty()) summary+="  ";
            summary+=item->label;
        }
        if (!note.empty()) {
            if (!summary.empty()) summary+="  ";
            summary+=note;
        }
    }
};
using Snapshot=std::shared_ptr<View>;
struct Catalog {
    std::mutex mutex;
    Snapshot view=std::make_shared<View>(Disks{},"正在发现磁盘");
    Snapshot get() {
        std::lock_guard lock(mutex);
        return view;
    }
    void publish(Disks items, std::string note={}) {
        auto next=std::make_shared<View>(std::move(items),std::move(note));
        auto old=get();
        if (old->disks==next->disks && old->summary==next->summary) return;
        std::lock_guard lock(mutex);
        view=std::move(next);
        pulse.notify();
    }
};
bool pause_for(std::stop_token token, std::chrono::milliseconds duration) {
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lock(m);
    cv.wait_for(lock,token,duration,[]{return false;});
    return token.stop_requested();
}

// A failing or slow volume must never prevent other drives from appearing.
struct Mount {
    std::mutex mutex;
    std::shared_ptr<Disk> disk;
    std::string state="建库中";
    std::jthread worker;
    Mount(win::Volume volume,fs::path store,Pulse& changed)
        : worker([this,volume,store,&changed](std::stop_token stop) {
        for (int attempt=0;!stop.stop_requested();++attempt) {
            try {
                const auto started=Clock::now();
                auto backend=win::open_volume_backend(volume,store,attempt<2,stop);
                auto label=utf8(volume.root.native().substr(0,2))+
                    (backend->name()=="ntfs"?" NTFS":" 目录");
                auto engine=std::make_unique<Engine>(store/(volume.key+".osb"),std::move(backend));
                auto mounted=std::make_shared<Disk>(std::move(engine),label,volume,store/(volume.key+".log"),started);
                {
                    std::lock_guard guard(mutex);
                    disk=std::move(mounted);
                }
                changed.notify();
                return;
            } catch (const std::exception& e) {
                if (stop.stop_requested()) return;
                // Only non-path diagnostics cross the user boundary.
                std::string msg=e.what();
                auto marker=msg.find("Windows ");
                std::string number;
                if (marker!=msg.npos) {
                    auto begin=marker+8;
                    number=msg.substr(begin,std::min<size_t>(8,msg.find_first_not_of("0123456789",begin)-begin));
                }
                {
                    std::lock_guard guard(mutex);
                    state="重试中"+(number.empty()?std::string{}:" "+number);
                }
                changed.notify();
                auto log=store/(volume.key+".log");
                std::ofstream out(log,std::ios::trunc);
                out<<"mode=error attempt="<<attempt+1<<" windows="<<code(number)<<'\n';
            }
            if (pause_for(stop,attempt<2?5s:60s)) return;
        }
    }) {}
};
void manager(std::stop_token stop,Catalog& catalog,fs::path store) {
    // This pulse outlives all mount workers. Observe it before starting any
    // worker so that completions racing publication cannot be missed.
    Pulse changed;
    auto seen=changed.serial;
    std::map<std::string,std::unique_ptr<Mount>> mounts;
    std::vector<win::Volume> drives;
    auto discovery=Clock::time_point::min();
    while (!stop.stop_requested()) {
        try {
            // Publish completions without another physical drive discovery.
            // Mount events never push the hotplug deadline back.
            if (Clock::now()>=discovery) {
                drives=win::discover_volumes();
                discovery=Clock::now()+2s;
            }
            Disks ready;
            std::string pending;
            for (const auto& v:drives) {
                auto& mount=mounts[v.key];
                if (!mount) mount=std::make_unique<Mount>(v,store,changed);
                std::lock_guard guard(mount->mutex);
                if (auto disk=mount->disk) {
                    ready.push_back(disk);
                    if (!disk->watcher->error().empty()) pending+=" "+disk->label+" 更新重试中";
                } else pending+=" "+utf8(v.root.native().substr(0,2))+" "+mount->state;
            }
            catalog.publish(std::move(ready),pending);
            std::erase_if(mounts,[&](const auto& p){
                return std::none_of(drives.begin(),drives.end(),[&](const auto& v){return v.key==p.first;});
            });
        } catch (const std::exception&) {
            catalog.publish({},"磁盘发现失败，正在重试");
            discovery=Clock::time_point::min();
            if (pause_for(stop,2s)) break;
            continue;
        }
        seen=changed.wait(seen,stop,discovery);
    }
    // A failed thread construction can leave an empty slot until rediscovery.
    for (auto& [_,mount]:mounts) if (mount) mount->worker.request_stop();
}

// Capture one caller token per connection, then use it on each search worker.
// No work is performed with SYSTEM access if impersonation fails.
void revert() noexcept {
    if (!RevertToSelf()) std::terminate();
}
Handle caller(HANDLE pipe) {
    if (!ImpersonateNamedPipeClient(pipe)) win_error("Pipe impersonation",GetLastError());
    HANDLE token=nullptr;
    auto ok=OpenThreadToken(GetCurrentThread(),TOKEN_QUERY|TOKEN_IMPERSONATE,TRUE,&token);
    auto error=GetLastError();
    revert();
    if (!ok) win_error("Client token",error);
    Handle result(token,CloseHandle);
    SECURITY_IMPERSONATION_LEVEL level{};
    DWORD n=0;
    if (!GetTokenInformation(token,TokenImpersonationLevel,&level,sizeof(level),&n) ||
        level<SecurityImpersonation) throw std::runtime_error("Insufficient impersonation level");
    return result;
}

bool can_list(HANDLE token, std::string_view folder) {
    auto path=long_path(folder);
    if (!SetThreadToken(nullptr,token)) return false;
    struct Guard { ~Guard(){revert();} } guard;
    HANDLE raw=CreateFileW(path.c_str(),FILE_LIST_DIRECTORY|FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (raw==INVALID_HANDLE_VALUE) return false;
    Handle directory(raw,CloseHandle);
    BY_HANDLE_FILE_INFORMATION tag{};
    if (!GetFileInformationByHandle(raw,&tag) || !(tag.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) ||
        (tag.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    std::wstring actual(path.size()+1,L'\0');
    auto len=GetFinalPathNameByHandleW(raw,actual.data(),DWORD(actual.size()),0);
    return len==path.size() && len<actual.size() &&
        CompareStringOrdinal(path.c_str(),int(len),actual.data(),int(len),TRUE)==CSTR_EQUAL;
}

struct Cursor {
    std::weak_ptr<View> source; // Idle clients must not pin a removed volume's writer.
    std::optional<MultiSession> session;
    Handle token{nullptr,CloseHandle};
    Message handle(Catalog& catalog,Message& m,std::stop_token stop) {
        const bool first=m.number()==ipc::search;
        for (unsigned retry=0;;++retry) {
            m.pos=0;
            try { return dispatch(catalog,m,stop); }
            catch (const StaleSearch&) {
                // Opening a query may race a commit. Retry only the whole search,
                // never splice rows from a new generation into a previous cursor.
                if (!first || retry==2 || stop.stop_requested()) throw;
            }
        }
    }
    Message dispatch(Catalog& catalog,Message& m,std::stop_token stop) {
        auto action=m.number();
        Message response;
        response.put(ipc::ok);
        if (action==ipc::wait_change) {
            auto last=m.number();
            m.end();
            response.put(pulse.wait(last,stop));
            return response;
        }
        auto now=catalog.get();
        if (action==ipc::status) {
            m.end();
            response.put(now->summary);
            return response;
        }
        if (action==ipc::changed) {
            m.end();
            response.put(!session || source.lock()!=now || !now->index.current(*session));
            return response;
        }
        size_t offset=0,limit=page_size;
        std::optional<size_t> selected;
        if (action==ipc::search) {
            session.reset();
            source=now;
            auto expression=m.str(32768);
            auto top=m.number(), count=m.number();
            auto path=m.str();
            m.end();
            // A single directory's children often span every worker's name
            // range. Share checks only within this one query and caller.
            struct Shard {
                std::mutex mutex;
                std::unordered_map<std::string,bool> checked;
            };
            std::array<Shard,64> access;
            session.emplace(now->index.search(expression,stop,[&](std::string_view parent){
                auto& shard=access[std::hash<std::string_view>{}(parent)%access.size()];
                std::lock_guard guard(shard.mutex);
                auto [it,added]=shard.checked.try_emplace(std::string(parent),false);
                if (added) it->second=can_list(token.get(),parent);
                return it->second;
            }));
            if (!path.empty()) selected=now->index.position(*session,path,stop);
            if (count && session->total()) {
                top=std::min(top,session->total()-1);
                offset=top-top%page_size;
                if (count>page_size-top%page_size) limit*=2;
            }
        } else {
            require(action==ipc::page);
            offset=m.number();
            limit=m.number();
            m.end();
            require(limit<=2*page_size);
            if (!session || source.lock()!=now) throw StaleSearch{};
        }
        auto rows=now->index.page(*session,offset,limit,stop);
        response.put(rows.generation).put(rows.total).put(offset).put(selected?*selected+1:0)
                .put(rows.paths.size());
        std::unordered_map<std::string,bool> checked;
        for (size_t i=0;i<rows.paths.size();++i) {
            const auto& path=rows.paths[i];
            auto pos=path.rfind('\\');
            require(pos!=path.npos);
            auto parent=path.substr(0,pos==2 ? 3 : pos);
            if (checked.try_emplace(parent,true).second && !can_list(token.get(),parent))
                throw StaleSearch{};
            response.put(path).put(rows.info[i].size).put(rows.info[i].directory);
        }
        // Recheck before sending even a count. A removable device can be replaced
        // between two discoveries while retaining the previous drive letter.
        for (auto& disk:now->disks)
            if (disk->volume && !win::same_volume(*disk->volume)) throw StaleSearch{};
        if (now!=catalog.get()) throw StaleSearch{};
        return response;
    }
};


Handle make_pipe(const std::wstring& name,bool first) {
    PSECURITY_DESCRIPTOR descriptor=nullptr;
    // FILE_WRITE_DATA is intentional. GENERIC_WRITE grants creation of another instance.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)(A;;0x12008b;;;IU)",
            SDDL_REVISION_1,&descriptor,nullptr)) win_error("Pipe permissions",GetLastError());
    SECURITY_ATTRIBUTES sa{sizeof(sa),descriptor,FALSE};
    auto pipe=CreateNamedPipeW(name.c_str(),PIPE_ACCESS_DUPLEX|FILE_FLAG_OVERLAPPED|
        (first?FILE_FLAG_FIRST_PIPE_INSTANCE:0),PIPE_TYPE_BYTE|PIPE_READMODE_BYTE|
        PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,16,65536,65536,1000,&sa);
    auto error=GetLastError();
    LocalFree(descriptor);
    if (pipe==INVALID_HANDLE_VALUE) win_error("CreateNamedPipe",error);
    return Handle(pipe,CloseHandle);
}

struct Peer {
    std::atomic<bool> done{false};
    std::atomic<bool> busy{false};
    Handle pipe;
    std::jthread thread;
    Peer(Catalog& catalog, Handle connection) : pipe(std::move(connection)),
      thread([this,&catalog](std::stop_token stop){
        auto h=pipe.get();
        try {
            Cursor cursor;
            while (!stop.stop_requested()) {
                auto m=Message::read(h,max_request,stop,cursor.token?0:5000);
                if (!cursor.token) cursor.token=caller(h);
                Message out;
                busy=true;
                try { out=cursor.handle(catalog,m,stop); }
                catch (const StaleSearch&) { out.put(ipc::stale); cursor.session.reset(); }
                catch (const SearchCancelled&) { break; }
                catch (const std::invalid_argument& e) {
                    out.put(ipc::error).put(e.what());
                    cursor.session.reset();
                }
                catch (const std::exception&) {
                    out.put(ipc::error).put("Query failed or request is invalid");
                    cursor.session.reset();
                }
                busy=false;
                out.write(h,max_reply,stop);
            }
        } catch (const std::exception&) {}
        DisconnectNamedPipe(h);
        done=true;
    }) {}
};

struct Server {
    std::vector<std::unique_ptr<Peer>> clients;
    std::jthread listener;
    std::atomic<bool> failed{false};
    explicit Server(Catalog& catalog,const std::wstring& name) {
        auto first=make_pipe(name,true);
        listener=std::jthread([this,&catalog,name,waiting=std::move(first)](std::stop_token stop) mutable {
            try {
                auto ready=event();
                while (!stop.stop_requested()) {
                    OVERLAPPED op{};
                    op.hEvent=ready.get();
                    ResetEvent(ready.get());
                    if (!ConnectNamedPipe(waiting.get(),&op)) {
                        auto error=GetLastError();
                        if (error==ERROR_IO_PENDING) {
                            // Reclaim closed connections and cancel work for clients that
                            // abandoned a slow query without sending a subsequent request.
                            while (!stop.stop_requested() && WaitForSingleObject(ready.get(),50)==WAIT_TIMEOUT) {
                                reap();
                            }
                            try { ipc::wait(waiting.get(),op,stop,0); }
                            catch (const SearchCancelled&) { break; }
                            catch (const std::exception&) {
                                DisconnectNamedPipe(waiting.get());
                                continue;
                            }
                        } else if (error!=ERROR_PIPE_CONNECTED) {
                            DisconnectNamedPipe(waiting.get());
                            continue;
                        }
                    }
                    reap();
                    if (clients.size()>=12) {
                        DisconnectNamedPipe(waiting.get());
                        continue;
                    }
                    auto next=make_pipe(name,false);
                    clients.push_back(std::make_unique<Peer>(catalog,std::move(waiting)));
                    waiting=std::move(next);
                }
            } catch (...) { failed=true; }
        });
    }
    void reap() {
        std::erase_if(clients,[](const auto& peer) {
            if (peer->busy && !PeekNamedPipe(peer->pipe.get(),nullptr,0,nullptr,nullptr,nullptr))
                peer->thread.request_stop();
            return peer->done.load();
        });
    }
    ~Server() {
        listener.request_stop();
        listener.join();
        for (auto& peer:clients) peer->thread.request_stop();
        clients.clear();
    }
};

SERVICE_STATUS_HANDLE control=nullptr;
std::atomic<bool> stopping{false};
void report(DWORD state,DWORD result=NO_ERROR,DWORD checkpoint=0) {
    SERVICE_STATUS status{};
    status.dwServiceType=SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState=state;
    status.dwControlsAccepted=state==SERVICE_RUNNING ? SERVICE_ACCEPT_STOP|SERVICE_ACCEPT_SHUTDOWN : 0;
    status.dwWin32ExitCode=result;
    status.dwCheckPoint=checkpoint;
    status.dwWaitHint=checkpoint?60000:0;
    SetServiceStatus(control,&status);
}
DWORD WINAPI handler(DWORD code,DWORD,void*,void*) {
    if (code==SERVICE_CONTROL_STOP || code==SERVICE_CONTROL_SHUTDOWN) {
        stopping=true;
        report(SERVICE_STOP_PENDING,NO_ERROR,1);
        return NO_ERROR;
    }
    return code==SERVICE_CONTROL_INTERROGATE?NO_ERROR:ERROR_CALL_NOT_IMPLEMENTED;
}
void WINAPI service_main(DWORD,wchar_t**) {
    control=RegisterServiceCtrlHandlerExW(service_name,handler,nullptr);
    if (!control) return;
    report(SERVICE_START_PENDING,NO_ERROR,1);
    try {
        wchar_t exe[32768]{};
        auto n=GetModuleFileNameW(nullptr,exe,DWORD(std::size(exe)));
        require(n && n<std::size(exe));
        auto store=fs::path(exe).parent_path()/L"store";
        auto attrs=GetFileAttributesW(store.c_str());
        require(attrs!=INVALID_FILE_ATTRIBUTES && (attrs&FILE_ATTRIBUTE_DIRECTORY) &&
                !(attrs&FILE_ATTRIBUTE_REPARSE_POINT));
        {
            Catalog catalog;
            std::jthread worker(manager,std::ref(catalog),store);
            Server server(catalog,endpoint);
            report(SERVICE_RUNNING);
            while (!stopping && !server.failed) Sleep(100);
            report(SERVICE_STOP_PENDING,NO_ERROR,2);
            worker.request_stop();
            if (server.failed) throw std::runtime_error("Pipe failed");
        }
        report(SERVICE_STOPPED);
    } catch (...) { report(SERVICE_STOPPED,ERROR_GEN_FAILURE); }
}
void benchmark(std::string_view term,int iterations) {
    ServiceClient client;
    std::cout<<"disks "<<client.status()<<std::endl;
    std::vector<long long> samples;
    std::optional<size_t> selected;
    size_t offset=0;
    Result result;
    for (int i=0;i<iterations;++i) {
        auto t=std::chrono::steady_clock::now();
        try {
            result=client.search(term,0,0,{},selected,offset);
            auto elapsed=std::chrono::steady_clock::now()-t;
            samples.push_back(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
        } catch (const StaleSearch&) {}
    }
    std::sort(samples.begin(),samples.end());
    if (samples.empty()) throw StaleSearch{};
    std::cout<<"samples "<<samples.size()<<" attempts "<<iterations<<" total "<<result.total
             <<" page "<<result.paths.size()<<" p50_us "<<samples[(samples.size()-1)/2]
             <<" p95_us "<<samples[(samples.size()*95-1)/100]<<std::endl;
}
} // namespace

int wmain(int argc,wchar_t** argv) try {
    if (argc<2) throw std::invalid_argument("Use --discover, --status, --bench [expression], --query [expression]");
    auto action=std::wstring_view(argv[1]);
    if (action==L"--service" && argc==2) {
        SERVICE_TABLE_ENTRYW entries[]={{const_cast<wchar_t*>(service_name),service_main},{nullptr,nullptr}};
        if (!StartServiceCtrlDispatcherW(entries)) win_error("SCM",GetLastError());
    } else if (action==L"--discover") {
        for (auto& drive:win::discover_volumes())
            std::cout<<utf8(drive.root.native())<<' '<<(drive.ntfs?"NTFS":"directory")
                     <<' '<<(drive.removable?"removable":"fixed")<<'\n';
    } else if (action==L"--status") {
        std::cout<<ServiceClient{}.status()<<std::endl;
    } else if (action==L"--bench" || action==L"--query") {
        benchmark(argc>2 ? utf8(argv[2]) : "",action==L"--bench"?21:1);
    } else if (action==L"--console" && argc>=4) {
        auto name=test_name();
        if (name.empty()) throw std::invalid_argument("Set a unique OPEN_SEARCH_TEST_PIPE for local tests");
        Catalog catalog;
        Disks disks;
        for (int i=3;i<argc;++i) {
            auto db=fs::path(argv[2])/(std::to_string(i-3)+".osb");
            auto engine=std::make_unique<Engine>(db,argv[i]);
            disks.push_back(std::make_shared<Disk>(std::move(engine),"Test "+std::to_string(i-2)));
        }
        catalog.publish(std::move(disks));
        Server server(catalog,name);
        std::cout<<"READY"<<std::endl;
        std::string line;
        std::getline(std::cin,line);
    } else throw std::invalid_argument("Invalid option");
    return 0;
} catch (const std::exception& e) {
    std::cerr<<e.what()<<std::endl;
    return 1;
}
