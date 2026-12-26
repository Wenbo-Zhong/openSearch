// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/windows/ntfs_io.hpp"
#include "platform/windows/win.hpp"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using opens::Change;
using opens::EventKind;

void check(bool condition,const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    fs::path dir = fs::temp_directory_path()/("opens-wake-"+std::to_string(GetCurrentProcessId())
        +"-"+std::to_string(GetTickCount64()));
    std::string root = opens::utf8(dir.native());
    Fixture() { check(fs::create_directory(dir),"Cannot create a private test directory"); }
    ~Fixture() { std::error_code ec; fs::remove_all(dir,ec); }
    void create(int i) const {
        auto name = dir/("item-"+std::to_string(i));
        auto file = CreateFileW(name.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,
                                CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (file==INVALID_HANDLE_VALUE) opens::win_error("Create test file",GetLastError());
        check(CloseHandle(file),"Cannot close test file");
    }
};

void poll(const std::vector<Change>& batch) {
    check(batch.size()==1 && batch[0].kind==EventKind::poll && batch[0].relative.empty(),
          "A journal wake-up must not forward notification names");
}

// A fresh feed for each trial isolates the first-edge path. Start timing
// after close, with no client polling, journal access or index commit.
void probe(int count,bool raw=false) {
    Fixture temp;
    std::vector<long long> durations;
    for (int i=0;i<count;++i) {
        auto feed=opens::ntfs_wakeups(temp.root);
        temp.create(i);
        auto start=Clock::now();
        auto event=feed->wait({});
        auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start);
        poll(event);
        durations.push_back(elapsed.count());
    }
    if (raw) {
        std::cout<<"[";
        for (std::size_t i=0;i<durations.size();++i)
            std::cout<<(i ? "," : "")<<durations[i];
        std::cout<<"]\n";
        return;
    }
    std::sort(durations.begin(),durations.end());
    std::cout<<"Wake after close, n="<<count<<" p50="<<durations[(count-1)/2]/1e6
             <<" ms p95="<<durations[(95*count+99)/100-1]/1e6<<" ms\n";
}

void exercise() {
    Fixture temp;
    auto feed=opens::ntfs_wakeups(temp.root);
    temp.create(0);
    poll(feed->wait({}));
    // A pending follow-up must never mask fresh activity. Trigger a large
    // queued batch without waiting for the consumer between mutations.
    for (int i=1;i<=256;++i) temp.create(i);
    poll(feed->wait({}));
    // A single short follow-up after the last signal catches late USN records.
    // A missing follow-up would block for the full 250 ms idle interval.
    auto started=Clock::now();
    poll(feed->wait({}));
    check(Clock::now()-started<200ms,"Missing prompt follow-up after notification");
    // The standard idle poll still works after the queue goes quiet.
    poll(feed->wait({}));
    std::stop_source stopped;
    stopped.request_stop();
    check(feed->wait(stopped.get_token()).empty(),"Pre-cancelled wait returned a poll");
    auto fresh=opens::ntfs_wakeups(temp.root);
    std::stop_source active;
    std::jthread stop([&] { std::this_thread::sleep_for(10ms); active.request_stop(); });
    check(fresh->wait(active.get_token()).empty(),"Active wait ignored cancellation");

    auto plain=opens::open_backend(temp.dir,opens::BackendKind::directory);
    auto directory=plain->arm();
    temp.create(257);
    auto changes=directory->wait({});
    check(std::any_of(changes.begin(),changes.end(),[](const Change& c) {
        return c.relative=="item-257" && c.kind==EventKind::created;
    }),"Directory mode lost the real filename");
}
}

int main(int argc,char** argv) {
    try {
        if (argc==2 && std::string_view(argv[1])=="--probe") probe(96);
        else if (argc==2 && std::string_view(argv[1])=="--probe-ns") probe(96,true);
        else { probe(5); exercise(); }
        return 0;
    } catch (const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
