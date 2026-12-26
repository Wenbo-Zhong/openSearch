// SPDX-License-Identifier: GPL-3.0-or-later
// In-process OSB recovery only. No volume handles, watcher, IPC or real file tree.
// Usage: restore_probe [files=1000000] [restarts=5] [new_work_dir]
// An explicit, previously nonexistent directory retains the database for inspection.
#include "engine.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace {
using namespace opens;
namespace fs=std::filesystem;
using Clock=std::chrono::steady_clock;
constexpr Checkpoint position{17,(Id{1}<<48)|5,32769,1'000'000'000};

void check(bool ok,const char* error) {
    if (!ok) throw std::runtime_error(error);
}
unsigned number(std::string_view s,unsigned maximum) {
    unsigned n=0;
    auto [end,ec]=std::from_chars(s.data(),s.data()+s.size(),n);
    check(ec==std::errc{} && end==s.data()+s.size() && n && n<=maximum,
          "Expected 1..1000000 files and 1..1000 restarts");
    return n;
}
auto micros(Clock::time_point start,Clock::time_point end) {
    return std::chrono::duration_cast<std::chrono::microseconds>(end-start).count();
}

struct Workspace {
    fs::path dir;
    bool temporary;
    explicit Workspace(const char* name) : temporary(!name) {
        dir=name ? fs::absolute(name) : fs::temp_directory_path() /
            ("opens-restore-"+std::to_string(Clock::now().time_since_epoch().count()));
        check(fs::create_directory(dir),"Probe directory already exists");
    }
    ~Workspace() {
        if (!temporary) return;
        std::error_code ec;
        for (const char* file:{"index.osb","index.osb.lock","root"})
            fs::remove(dir/file,ec);
        fs::remove(dir,ec);
    }
};

struct Model final : FileSystemBackend {
    std::string path;
    unsigned files;
    bool building;
    Model(const std::string& p,unsigned count,bool first)
        : path(p),files(count),building(first) {}
    std::string_view name() const noexcept override { return "synthetic"; }
    const std::string& root() const noexcept override { return path; }
    char separator() const noexcept override { return char(fs::path::preferred_separator); }
    std::unique_ptr<EventFeed> arm() const override { return {}; }
    void verify(Checkpoint cp) override { check(cp==position,"Wrong checkpoint"); }
    Batch begin(Checkpoint saved,const Lookup&,bool force) override {
        Batch batch;
        check(!force,"Unexpected forced rebuild");
        if (saved==Checkpoint{}) {
            check(building,"Lost checkpoint on restart");
            batch.mode=SyncMode::rebuild;
        } else {
            verify(saved);
            batch.mode=SyncMode::replay;
        }
        batch.checkpoint=position;
        return batch;
    }
    void list(std::string_view rel,const EntrySink& emit) override {
        check(building,"Unexpected directory scan during restore");
        constexpr Id epoch=134'263'429'600'000'000;
        if (rel.empty()) {
            for (unsigned i=0;i<std::min(files,1000u);++i) {
                char folder[6];
                std::snprintf(folder,sizeof folder,"p%04u",i);
                emit({folder,0,epoch+i,true,(Id{1}<<48)+1024+i});
            }
            return;
        }
        check(rel.size()==5 && rel.front()=='p',"Invalid synthetic directory");
        unsigned part{};
        auto [end,ec]=std::from_chars(rel.data()+1,rel.data()+5,part);
        check(ec==std::errc{} && end==rel.data()+5 && part<1000,"Invalid partition");
        // Same numeric groups, name lengths, extensions and round-robin folders
        // as corpus.py. Timestamps and 64-bit references are deterministic.
        constexpr const char* words[]={"资料","记录","说明"};
        constexpr const char* exts[]={"txt","bin","json","log"};
        for (unsigned i=part;i<files;i+=1000) {
            char name[80];
            auto n=std::snprintf(name,sizeof name,"osx0123456789ab-k%05u-%s-id%07u.%s",
                                 i/32,words[i%3],i,exts[i%4]);
            check(n>0 && std::size_t(n)<sizeof name,"Filename too long");
            Id ordinal=Id(part)*1000+i/1000;
            Id ref=((1+(ordinal/8192)%4)<<48)+8192+ordinal;
            emit({name,0,epoch+ordinal*400,false,ref});
        }
    }
};
} // namespace

int main(int argc,char** argv) try {
    check(argc<=4,"Usage: restore_probe [files] [restarts] [new_work_dir]");
    const unsigned files=argc>1 ? number(argv[1],1'000'000) : 1'000'000;
    const unsigned rounds=argc>2 ? number(argv[2],1000) : 5;
    const unsigned folders=std::min(files,1000u);
    Workspace work(argc>3 ? argv[3] : nullptr);
    auto db=work.dir/"index.osb";
    auto root=work.dir/"root";
    // POSIX database_path checks the root's identity. This directory stays empty.
    check(fs::create_directory(root),"Cannot reserve synthetic root");
    auto utf8=root.u8string();
    const std::string path(utf8.begin(),utf8.end());
    {
        Engine engine(db,std::make_unique<Model>(path,files,true));
        auto update=engine.sync();
        check(update.mode=="rebuild" && update.added==files+folders &&
              engine.stats().checkpoint==position,"Incomplete probe snapshot");
    }
    std::cout<<"{\"backend\":\"synthetic\",\"files\":"<<files<<",\"folders\":"<<folders
             <<",\"db_bytes\":"<<fs::file_size(db)<<"}\n";
    std::vector<std::int64_t> samples;
    for (unsigned i=1;i<=rounds;++i) {
        auto source=std::make_unique<Model>(path,files,false);
        auto begin=Clock::now();
        Engine engine(db,std::move(source));
        auto constructed=Clock::now();
        auto update=engine.sync();
        auto synced=Clock::now();
        auto result=engine.find("file:",1);
        auto ready=Clock::now();
        auto stats=engine.stats();
        check(update.mode=="replay" && !update.scanned && !update.enumerated &&
              !update.added && !update.modified && !update.removed &&
              stats.storage=="binary" && stats.checkpoint==position && stats.generation==1 &&
              stats.records==files+folders && stats.folders==folders &&
              result.generation==stats.generation && result.total==files && result.paths.size()==1,
              "Invalid restored result");
        samples.push_back(micros(begin,ready));
        const auto& p=stats.startup;
        std::cout<<"{\"round\":"<<i<<",\"total_us\":"<<samples.back()
                 <<",\"construct_us\":"<<micros(begin,constructed)
                 <<",\"sync_us\":"<<micros(constructed,synced)
                 <<",\"find_us\":"<<micros(synced,ready)
                 <<",\"inspect_us\":"<<p.inspect_us<<",\"decode_us\":"<<p.decode_us
                 <<",\"link_us\":"<<p.link_us<<",\"order_us\":"<<p.order_us
                 <<",\"ref_us\":"<<p.ref_us<<",\"child_us\":"<<p.child_us
                 <<",\"blocks_us\":"<<p.blocks_us
                 <<",\"ref_bytes\":"<<stats.ref_bytes<<",\"mapped\":"<<std::boolalpha<<p.mapped
                 <<"}"<<std::endl;
        if (i==rounds) engine.validate();
    }
    std::sort(samples.begin(),samples.end());
    std::cout<<"{\"restarts\":"<<rounds<<",\"p50_us\":"<<samples[(rounds-1)/2]
             <<",\"validated\":true}\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr<<error.what()<<'\n';
    return 1;
}
