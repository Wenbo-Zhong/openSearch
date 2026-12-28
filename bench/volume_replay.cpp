// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone synthetic USN A/B. Link to opens_core. Run in a writable build
// directory. No volume handles, real file tree, privileged token or service.
#include "engine.hpp"
#include "ntfs.hpp"
#include "binary_store.hpp"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <map>
#include <stdexcept>
#include <utility>

namespace {
using namespace opens;
namespace fs=std::filesystem;
using Clock=std::chrono::steady_clock;
constexpr Id root=5, cold=8192, burst=65537;
void require(bool cond) { if (!cond) throw std::runtime_error("Synthetic replay mismatch"); }
std::string utf8(const fs::path& p) { auto u=p.u8string(); return {u.begin(),u.end()}; }
struct Workspace {
    fs::path dir=fs::current_path()/("volume-replay-"+std::to_string(Clock::now().time_since_epoch().count()));
    Workspace() { require(fs::create_directory(dir)); require(fs::create_directory(dir/"root")); }
    ~Workspace() {
        std::error_code ec;
        for (auto path:{"old.osb","new.osb","old.osb.lock","new.osb.lock","root"})
            fs::remove(dir/path,ec);
        fs::remove(dir,ec);
    }
};

struct Tree {
    std::map<std::string,std::vector<Entry>> dirs;
    std::vector<UsnEntry> log;
    Tree() {
        dirs[""]={{"archive",0,1,true,10},{"alpha",0,1,true,11},{"beta",0,1,true,12},
                  {"active",0,1,true,13}};
        for (Id i=0;i<cold;++i) {
            auto leaf="d"+std::to_string(i);
            dirs["archive"].push_back({leaf,0,1,true,100+i});
            dirs["archive\\"+leaf]={{"idle.txt",i,1,false,10000+i}};
        }
        dirs["alpha"]={{"first.txt",1,1,false,20}};
        dirs["beta"]={};
        dirs["active"]={};
    }
    Id next() const { return 100+log.size(); }
    void push(Id id,Id parent,unsigned reason,std::string name,unsigned attrs=0) {
        log.push_back({id,parent,next(),reason,attrs,std::move(name)});
    }
    void change(int stage) {
        if (stage==0) {
            dirs["alpha"]={{"renamed.txt",2,2,false,20}};
            push(20,11,0x80002000u,"renamed.txt"); // NEW | CLOSE, no OLD
        } else if (stage==1) {
            dirs["alpha"].clear();
            dirs["beta"]={{"new",0,3,true,21}};
            dirs["beta\\new"]={{"moved.txt",3,3,false,20}};
            push(21,12,0x100,"new",0x10);
            push(20,11,0x1000,"renamed.txt"); // OLD alone, locate by live ID
        } else if (stage==2) {
            // Distinct short-lived names exceed the point/event cap. Only
            // the last create survives in the final directory listing.
            for (Id i=0;i<burst-1;++i) push(100000+i,13,0x300,"tmp"+std::to_string(i));
            push(30,13,0x100,"live.txt");
            dirs["active"]={{"live.txt",4,4,false,30}};
        } else {
            // Unknown reason must still discover a change outside the hot tree.
            dirs["archive\\d0"][0].size=777;
            dirs["archive\\d0"][0].mtime=5;
            push(30,13,0x40000000u,"live.txt");
        }
    }
};

struct Source final : NtfsSource {
    const Tree& tree;
    bool volume;
    Source(const Tree& t,bool v):tree(t),volume(v){}
    bool whole_volume() const noexcept override {return volume;}
    Journal query() override {return {1,root,7,100,100,tree.next()};}
    void enumerate(const Accept& emit) override {
        for (auto [path,parent]:{std::pair{"",root},std::pair{"archive",Id{10}}})
            for (const auto& e:tree.dirs.at(path)) emit({e.ref,parent,0,0,0x10,e.name});
    }
    Id read(Id journal,Id cursor,const Accept& emit) override {
        require(journal==7 && cursor>=100);
        auto end=std::min(cursor+4096,tree.next());
        while (cursor<end) emit(tree.log.at(cursor++-100));
        return end;
    }
    void list(std::string_view path,Id,const EntrySink& emit) override {
        for (const auto& e:tree.dirs.at(std::string(path))) emit(e);
    }
    NtfsIdPaths paths_by_id(Id id) override {
        if (id==20) return {NtfsIdPaths::complete,{"beta\\new\\moved.txt"}};
        return {};
    }
};

void verify(const Engine& engine,const Tree& tree) {
    engine.validate();
    auto session=engine.search("");
    auto all=engine.page(session,0,session.total());
    std::map<std::string,std::pair<Id,bool>> expected;
    for (const auto& [dir,items]:tree.dirs) for (const auto& e:items)
        expected.emplace(engine.root()+"\\"+(dir.empty()?"":dir+"\\")+e.name,std::pair{e.size,e.directory});
    require(expected.size()==all.total && all.paths.size()==all.total && all.info.size()==all.total);
    for (std::size_t i=0;i<all.paths.size();++i)
        require(expected.at(all.paths[i])==std::pair{all.info[i].size,all.info[i].directory}
                && expected.erase(all.paths[i])==1);
    require(expected.empty() && engine.stats().checkpoint.cursor==tree.next());
}

// Check the persisted metadata independently of query results. Internal row
// numbers need not agree across strategies, so resolve both parents by FRN.
void verify_store(const fs::path& path,const Tree& tree) {
    BinaryStore db(utf8(path));
    std::vector<Row> rows;
    std::map<Id,Id> refs{{0,root}};
    db.load([&](const Row& row) {
        require(refs.emplace(row.id,row.ref).second);
        rows.push_back(row);
    });
    std::map<std::string,Id> parents{{"",root}};
    std::map<Id,std::pair<Id,const Entry*>> expected;
    for (const auto& [dir,items]:tree.dirs) for (const auto& e:items) {
        expected.emplace(e.ref,std::pair{parents.at(dir),&e});
        if (e.directory) parents.emplace(dir.empty()?e.name:dir+"\\"+e.name,e.ref);
    }
    for (const auto& row:rows) {
        auto [parent,e]=expected.at(row.ref);
        require(refs.at(row.parent)==parent && row.name==e->name && row.size==e->size &&
                row.mtime==e->mtime && row.directory==e->directory);
        expected.erase(row.ref);
    }
    require(expected.empty() && db.meta().checkpoint.cursor==tree.next());
}

void compare(const Workspace& w,Tree& tree) {
    const auto path=utf8(w.dir/"root");
    Engine old(w.dir/"old.osb",make_ntfs(path,std::make_unique<Source>(tree,false)));
    Engine now(w.dir/"new.osb",make_ntfs(path,std::make_unique<Source>(tree,true)));
    old.sync(); now.sync();
    constexpr const char* names[]={"new_close","old_to_new_dir","burst_65537","unknown"};
    for (int i=0;i<4;++i) {
        tree.change(i);
        auto sync=[](Engine& index){
            auto start=Clock::now();
            auto result=index.sync();
            return std::pair{result,std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count()};
        };
        auto [a,t]=sync(old);
        auto [b,u]=sync(now);
        constexpr Id count[]={1,2,burst,1};
        require(a.full_scan && a.scanned==tree.dirs.size() &&
                a.journal_records==count[i] && b.journal_records==count[i]);
        require(i==3 ? b.full_scan && b.scanned==a.scanned : !b.full_scan && b.scanned<=5);
        require(a.added==b.added && a.removed==b.removed && a.modified==b.modified);
        verify(old,tree); verify(now,tree);
        std::cout<<names[i]<<" records="<<a.journal_records<<" old_dirs="<<a.scanned<<" new_dirs="<<b.scanned
                 <<" old_us="<<t<<" new_us="<<u<<" old_reason="<<a.reason<<" new_reason="<<b.reason
                 <<" verified="<<now.stats().records<<std::endl;
    }
}
}
int main() try {
    Workspace w;
    Tree tree;
    compare(w,tree);
    verify_store(w.dir/"old.osb",tree);
    verify_store(w.dir/"new.osb",tree);
    std::cout<<"persisted_metadata=verified\n";
    return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
