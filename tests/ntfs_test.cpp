// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine.hpp"
#include "ntfs.hpp"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <map>
#include <stdexcept>
#include <utility>

namespace {
using namespace opens;
namespace fs=std::filesystem;
void check(bool cond,const char* msg) {if (!cond) throw std::runtime_error(msg);}
template<class F> void rejected(F f) {
    try { f(); } catch (const std::exception&) { return; }
    throw std::runtime_error("Expected a rejected batch");
}
struct Temp {
    fs::path dir=fs::temp_directory_path()/("opens-journal-"+std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp(){ check(fs::create_directory(dir),"Failed to create test directory"); }
    ~Temp(){std::error_code ec;fs::remove_all(dir,ec);}
};

constexpr Id root_id=0x8000000000000001ULL;
constexpr unsigned folder=0x10;
Entry dir(std::string name,Id ref) { return {std::move(name),0,1,true,ref}; }
Entry file(std::string name,Id ref,Id size=2) { return {std::move(name),size,1,false,ref}; }
struct Data {
    Journal now{123,root_id,555,10,12,100};
    std::vector<UsnEntry> records;
    std::map<std::string,std::vector<Entry>> tree{
        {"",{dir("alpha",11),dir("beta",12)}},
        {"alpha",{file("item.txt",13),file("shared.bin",14)}},
        {"beta",{file("alias.bin",14)}}
    };
    int enums=0, reads=0, unstable=0;
    bool dirty_build=false, fail=false, stall=false, lose=false;
    void push(Id ref,Id parent,unsigned reason,std::string leaf) {
        records.push_back({ref,parent,now.next,reason,0,std::move(leaf)});
        now.next+=32;
    }
};
struct Source : NtfsSource {
    Data& data;
    explicit Source(Data& d) : data(d) {}
    Journal query() override {return data.now;}
    void enumerate(const Accept& emit) override {
        ++data.enums;
        // Deliberately include unrelated entries and a reparse point.
        emit({5000,4000,0,0,folder,"other"});
        emit({5001,root_id,0,0,folder|0x400,"junction"});
        for (auto& e : data.tree.at("")) if (e.directory)
            emit({e.ref,root_id,0,0,folder,e.name});
        emit({13,11,0,0,0,"item.txt"});
    }
    Id read(Id journal,Id cursor,const Accept& emit) override {
        ++data.reads;
        check(journal==data.now.journal,"Wrong journal");
        if (data.stall) return cursor;
        if (data.lose) {
            data.lose=false;
            data.now.first=data.now.next;
            throw std::runtime_error("Entry deleted while reading");
        }
        if (data.dirty_build) {
            data.tree.at("alpha").push_back(file("late.txt",15));
            data.dirty_build=false;
        }
        for (auto& r : data.records) {
            if (r.usn>=cursor) {emit(r);return r.usn+32;}
        }
        return data.now.next;
    }
    void list(std::string_view rel,Id ref,const EntrySink& emit) override {
        check(ref!=0,"Missing directory reference");
        if (data.fail) throw std::runtime_error("Access denied");
        if (rel.empty() && data.unstable>0) {
            --data.unstable;
            emit(file("discard.tmp",999));
            throw DirectoryChanged{};
        }
        auto& tree=std::as_const(data.tree);
        for (auto& e : tree.at(std::string(rel))) emit(e);
        if (rel.empty() && data.dirty_build) data.push(15,11,0x100,"late.txt");
    }
};
void exercise(const char* filename) {
    Temp tmp;
    auto db=tmp.dir/filename;
    auto root=tmp.dir/"data";
    fs::create_directory(root);
    auto raw=root.u8string();
    auto path=std::string(raw.begin(),raw.end());
    Data d;
    auto open=[&] {return make_ntfs(path,std::make_unique<Source>(d));};
    d.dirty_build=true;
    {
        Engine engine(db,open());
        auto result=engine.sync();
        check(result.mode=="rebuild" && result.enumerated==5 && result.journal_records==1,
              "Expected MFT enumeration plus catch-up");
        check(engine.stats().records==6 && engine.find("late.txt",5).total==1 &&
              !engine.find("other",1).total && engine.stats().checkpoint.cursor==132,
              "Staged changes missing or unrelated path retained");
        auto idle=engine.sync();
        check(!idle.scanned && engine.stats().generation==1,"Idle sync scanned or wrote");
    }
    // No open watch while a rename happens. USN records span two read buffers.
    d.tree[""][0]=dir("moved",11);
    d.tree["moved"]=std::move(d.tree.at("alpha"));
    d.tree.erase("alpha");
    d.push(11,root_id,0x1000,"alpha");
    d.push(11,root_id,0x2000,"moved");
    Id last;
    {
        Engine engine(db,open());
        auto u=engine.sync();
        check(u.mode=="replay" && u.journal_records==2 && d.enums==1 &&
              engine.find("path:moved",10).total==4 && !engine.find("path:alpha",1).total,
              "Offline rename replay failed");
        d.push(5555,7777,0x100,"unrelated.txt");
        auto gen=engine.stats().generation;
        auto skipped=engine.sync();
        check(!skipped.scanned && engine.stats().generation==gen,"Unrelated event wrote the index");
        check(!engine.sync().journal_records,"Unrelated event processed twice");
        d.tree["moved"][1].size=9;
        d.tree["beta"][0].size=9;
        d.push(14,9999,1,"external.bin");
        check(engine.sync().scanned==3 && engine.find("size:9",9).total==2,
              "Hard-link metadata did not reach all aliases");
        d.tree["beta"].push_back(file("new.bin",14,9));
        d.push(14,9999,0x10000,"external.bin");
        check(engine.sync().scanned==3 && engine.find("size:9",9).total==3,
              "Uncertain hard link scope needs full reconciliation");
        d.tree["moved"].erase(d.tree["moved"].begin());
        d.push(13,11,0x200,"item.txt");
        auto old=engine.stats();
        d.stall=true;
        rejected([&]{engine.sync();});
        d.stall=false;
        d.unstable=5;
        rejected([&]{engine.sync();});
        check(d.unstable==1 && engine.stats().checkpoint==old.checkpoint,"Unbounded retry or lost cursor");
        d.fail=true;
        rejected([&]{engine.sync();});
        d.fail=false;
        check(engine.stats().generation==old.generation && engine.stats().checkpoint==old.checkpoint &&
              engine.find("item.txt",3).total==1,"Failed batch leaked");
        auto one=engine.sync();
        check(d.unstable==0 && !engine.find("discard.tmp",1).total,"Unstable rows escaped retry");
        check(one.scanned==2 && one.removed==1 && !engine.find("item.txt",1).total,"Scoped delete failed");
        d.now.next+=128;
        d.now.lowest=d.now.next;
        check(engine.sync().reason=="journal_truncated","LowestValidUsn gap ignored");
        ++d.now.journal;
        check(engine.sync().reason=="journal_changed","Journal replacement ignored");
        ++d.now.volume;
        check(engine.sync().reason=="identity_changed","Volume change ignored");
        d.push(12,root_id,1,"beta");
        d.lose=true;
        check(engine.sync().reason=="journal_truncated","Mid-read gap ignored");
        check(engine.sync(true).reason=="requested","Explicit rebuild failed");
        engine.validate();
        last=engine.stats().generation;
        d.now.journal++;
        d.fail=true;
        rejected([&]{engine.sync();});
        check(engine.stats().generation==last,"Rebuild failure displaced committed state");
    }
    Engine offline(db);
    check(offline.stats().generation==last && offline.stats().checkpoint.journal==d.now.journal-1 &&
          offline.find("size:9",4).total==3,"Failed rebuild persisted a new checkpoint");
}
}
int main() {
    try { exercise("state.db"); exercise("state.osb"); std::cout<<"MFT scope, catch-up, replay, hard links, rollback, rebuild passed\n"; }
    catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
