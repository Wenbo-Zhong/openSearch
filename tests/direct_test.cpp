// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic USN records and exact-name probes. No volume handle or live journal.
#include "binary_store.hpp"
#include "engine.hpp"
#include "ntfs.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace {
using namespace opens;
namespace fs=std::filesystem;
constexpr Id root_ref=0x8000000000000001ULL, high_ref=0x9000000000000011ULL;
constexpr unsigned created=0x100, deleted=0x200, old_name=0x1000, new_name=0x2000;
constexpr unsigned new_close=0x80002000u;
constexpr unsigned folder=0x10, hard_link=0x10000, write_data=1;
constexpr Id start=100, step=32;
void check(bool ok,const char* message) {if (!ok) throw std::runtime_error(message);}
Entry dir(std::string name,Id ref) {return {std::move(name),0,1,true,ref};}
Entry file(std::string name,Id ref,Id size=2) {return {std::move(name),size,1,false,ref};}
std::string utf8(const fs::path& path) {
    auto bytes=path.u8string();
    return {bytes.begin(),bytes.end()};
}
struct Temp {
    fs::path path=fs::current_path()/("opens-direct-"+std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() {check(fs::create_directory(path),"Could not create private test directory");}
    ~Temp() {std::error_code ec;fs::remove_all(path,ec);}
};

struct Model {
    Journal now{123,root_ref,555,10,12,start};
    std::map<std::string,std::vector<Entry>> tree{
        {"",{dir("alpha",11),dir("beta",12)}},{"alpha",{}},{"beta",{}}
    };
    std::vector<UsnEntry> journal;
    std::atomic<unsigned> lists=0;
    unsigned probes=0,reads=0;
    bool split=false,fail_list=false,lose_during_probe=false;
    bool volume=false;
    NtfsIdPaths resolved;
    std::function<void()> after_read;
    std::string uncertain;

    Id identity(std::string_view path) const {
        if (path.empty()) return root_ref;
        auto pos=path.rfind('\\');
        auto parent=pos==path.npos ? "" : std::string(path.substr(0,pos));
        for (auto& e:tree.at(parent))
            if (e.directory && e.name==path.substr(pos==path.npos ? 0 : pos+1)) return e.ref;
        throw std::runtime_error("Missing model directory");
    }
    void push(Id id,Id parent,unsigned reason,std::string leaf,unsigned attrs=0) {
        journal.push_back({id,parent,now.next,reason,attrs,std::move(leaf)});
        now.next+=step;
    }
    void verify(Engine& index) const {
        index.validate();
        auto result=index.find("",100);
        std::set<std::string> expected,actual;
        for (auto& [parent,entries]:tree)
            for (auto& e:entries) expected.insert(parent.empty()?e.name:parent+"\\"+e.name);
        for (auto& path:result.paths) {
            check(path.starts_with(index.root()),"Result outside root");
            auto relative=path.substr(index.root().size()+1);
            std::replace(relative.begin(),relative.end(),'/','\\');
            actual.insert(relative);
        }
        if (result.total!=expected.size() || actual!=expected)
            throw std::runtime_error("Published paths differ from tree at cursor "+std::to_string(now.next));
        check(result.generation==index.stats().generation,"Query generation mismatch");
    }
    // Check persisted metadata (including parent mtimes) independently of search.
    void durable(const fs::path& db,Id generation) const {
        std::vector<Row> rows;
        auto inspect=[&](auto& store) {
            auto m=store.meta();
            check(m.generation==generation && m.checkpoint.cursor==now.next,
                  "Checkpoint not committed with generation");
            store.load([&](const Row& row){rows.push_back(row);});
        };
        if (db.extension()==".osb") {BinaryStore s(utf8(db));inspect(s);}
        else {Store s(utf8(db));inspect(s);}
        std::map<Id,Id> parents{{0,root_ref}};
        for (auto& r:rows) if (r.directory) parents.emplace(r.id,r.ref);
        std::size_t count=0;
        for (auto& [parent,entries]:tree) for (auto& e:entries) {
            ++count;
            auto matches=std::count_if(rows.begin(),rows.end(),[&](const Row& r) {
                return parents.at(r.parent)==identity(parent) && r.name==e.name &&
                    r.ref==e.ref && r.mtime==e.mtime && r.size==e.size && r.directory==e.directory;
            });
            check(matches==1,"Missing or stale persistent metadata");
        }
        check(count==rows.size(),"Extra persistent rows");
    }
};

struct Source final: NtfsSource {
    Model& d;
    explicit Source(Model& m):d(m){}
    bool whole_volume() const noexcept override {return d.volume;}
    NtfsIdPaths paths_by_id(Id) override {return d.resolved;}
    Journal query() override {return d.now;}
    void enumerate(const Accept& emit) override {
        for (auto& [path,entries]:d.tree)
            for (auto& e:entries) emit({e.ref,d.identity(path),0,0,e.directory?folder:0,e.name});
    }
    Id read(Id journal,Id cursor,const Accept& emit) override {
        ++d.reads;
        check(journal==d.now.journal && cursor>=start && (cursor-start)%step==0,"Bad read cursor");
        // Continue by position even if a test corrupts the record's own USN.
        do {
            emit(d.journal.at((cursor-start)/step));
            cursor+=step;
        } while (!d.split && cursor<d.now.next);
        if (auto after=std::exchange(d.after_read,{})) after();
        return cursor;
    }
    void list(std::string_view parent,Id expected,const EntrySink& emit) override {
        ++d.lists;
        if (d.fail_list) throw std::runtime_error("Injected scan failure");
        check(expected==d.identity(parent),"Wrong scan identity");
        for (auto& e:std::as_const(d.tree).at(std::string(parent))) emit(e);
    }
    Probe probe(std::string_view parent,Id expected,std::string_view leaf) override {
        ++d.probes;
        if (d.lose_during_probe) d.now.first=d.now.next;
        check(expected==d.identity(parent),"Wrong probe identity");
        if (leaf==d.uncertain) return {};
        Id mtime=0;
        for (auto& [path,entries]:d.tree)
            for (auto& e:entries) if (e.directory && e.ref==expected) mtime=e.mtime;
        for (auto& e:d.tree.at(std::string(parent)))
            if (e.name==leaf) return {ProbeState::present,e,mtime};
        return {ProbeState::missing,{},mtime};
    }
};

void mixed_audit_batch() {
    Model d;
    d.volume=true;
    d.resolved={NtfsIdPaths::denied};
    const Checkpoint saved{d.now.volume,d.now.root_ref,d.now.journal,d.now.next};
    auto backend=make_ntfs("model",std::make_unique<Source>(d));
    auto lookup=[](Id ref)->std::vector<std::string> {
        if (ref==11) return {"alpha"};
        if (ref==12) return {"beta"};
        if (ref==30) return {"alpha\\old"};
        return {};
    };
    d.push(30,11,old_name,"old");
    d.push(31,12,created,"live");
    auto b=backend->begin(saved,lookup,false);
    check(b.events.size()==3 && b.events.front().kind==EventKind::rescan &&
          b.points.empty() && b.reason=="unpaired_rename_id_denied",
          "Lost mandatory audit on unresolved rename");
    std::set<std::string> hints;
    for (auto& e:b.events) if (e.kind==EventKind::list_directory) hints.insert(e.relative);
    check(hints==std::set<std::string>{"alpha","beta"},"Lost same-batch directory hints");
    d.push(32,12,0x40000000u,"unknown");
    auto unsafe=backend->begin(saved,lookup,false);
    check(unsafe.events.size()==1 && unsafe.events.front().kind==EventKind::rescan,
          "Retained hints from an invalid batch");
}

void exercise_volume(const char* filename) {
    Temp tmp;
    auto db=tmp.path/filename,root=tmp.path/"data";
    fs::create_directory(root);
    Model d;
    d.volume=true;
    auto open=[&]{return make_ntfs(utf8(root),std::make_unique<Source>(d));};
    auto& a=d.tree.at("alpha");
    auto& b=d.tree.at("beta");
    a.push_back(file("old",30));
    for (int i=0;i<20;++i) {
        auto name="stable"+std::to_string(i);
        d.tree.at("").push_back(dir(name,50+i));
        d.tree[name].push_back(file("retained",100+i));
    }
    Id gen;
    {
        Engine index(db,open());
        check(index.sync().full_scan,"Initial snapshot not recorded");
        auto scoped=[&](unsigned scans,const char* why) {
            auto u=index.sync();
            check(!u.direct && !u.full_scan && u.scanned==scans &&
                  u.avoided_scan==why && u.reason=="volume_branches","Unexpected volume scope");
            d.verify(index);
            index.validate();
            return u;
        };
        auto full=[&](const char* why) {
            auto u=index.sync();
            if (!u.full_scan || u.scanned!=d.tree.size() || u.reason!=why || !u.avoided_scan.empty())
                throw std::runtime_error(std::string("Expected full scan for ")+why+", got "+u.reason);
            d.verify(index);
        };
        d.split=true;
        d.push(30,11,old_name,"old");
        d.push(30,12,new_name,"moved");
        d.push(30,12,write_data,"moved");
        d.push(30,12,new_close|write_data,"moved");
        a.clear();
        b.push_back(file("moved",30,999));
        scoped(3,"unpaired_rename");
        d.push(30,12,new_close,"moved");
        scoped(2,"unpaired_rename");
        d.push(30,12,old_name,"moved");
        d.resolved={NtfsIdPaths::complete,{"alpha\\final"}};
        b.clear();
        a.push_back(file("final",30));
        scoped(3,"unpaired_rename");
        d.resolved={};
        d.push(30,11,old_name,"final");
        full("unpaired_rename_id_unavailable");
        d.resolved={NtfsIdPaths::complete,{"..\\escape"}};
        d.push(30,11,old_name,"final");
        full("unpaired_rename_id_path");
        d.resolved={NtfsIdPaths::missing};
        d.push(30,11,old_name,"final");
        full("unpaired_rename_id_missing"); // no terminal DELETE
        d.push(30,11,old_name,"final");
        d.push(30,11,deleted,"final");
        full("unpaired_rename_id_missing"); // no CLOSE

        // The OLD and NEW straddle a query boundary. A separate file
        // appears between them and must be covered by the same checkpoint.
        d.push(30,11,old_name,"final");
        d.after_read=[&] {
            d.tree.at("stable0").push_back(file("extra",202));
            d.push(202,50,created,"extra");
            a.clear();
            b.push_back(file("boundary",30));
            d.push(30,12,new_name,"boundary");
        };
        auto advanced=scoped(4,"unpaired_rename");
        check(advanced.journal_records==3 && index.stats().checkpoint.cursor==d.now.next,
              "Rename lookahead skipped an intervening change");
        check(!index.sync().journal_records,"Committed continuation was replayed twice");

        // A short-lived file can vanish before its name can be read by ID.
        // Cross-check the final delete, including the reported parent.
        d.push(30,12,old_name,"boundary");
        d.after_read=[&] {
            b.clear();
            d.push(30,11,deleted|0x80000000u,"vanished");
        };
        check(scoped(3,"unpaired_rename").journal_records==2 &&
              index.stats().checkpoint.cursor==d.now.next,"Missing terminal DELETE");

        // Never infer removal on sharing failure, even with a DELETE hint.
        d.resolved={NtfsIdPaths::sharing};
        d.push(30,12,old_name,"gone");
        d.push(30,12,deleted|0x80000000u,"gone");
        a.push_back(file("final",30));
        full("unpaired_rename_id_sharing");
        d.resolved={NtfsIdPaths::missing};
        d.push(30,11,old_name,"final");
        d.push(30,11,hard_link,"final");
        d.push(30,11,deleted|0x80000000u,"final");
        full("hard_link_id_missing");

        // A rejected continuation must not advance the original checkpoint.
        d.push(30,11,old_name,"final");
        const auto boundary=d.now.next;
        d.after_read=[&] {
            d.push(30,11,new_name,"final");
            d.journal.back().usn-=step;
        };
        full("unpaired_rename_read_order");
        check(index.stats().checkpoint.cursor==boundary,"Rejected USN lookahead was committed");
        full("journal_order");

        d.resolved={NtfsIdPaths::links};
        b.push_back(file("alias",30));
        d.push(30,11,hard_link,"final");
        full("hard_link_id_links");
        d.push(30,11,hard_link,"final");
        d.resolved={NtfsIdPaths::complete,{"alpha\\final","beta\\alias"}};
        scoped(3,"hard_link");
        d.push(31,11,0x00100000,"link",0x400);
        scoped(2,"reparse_change");
        d.push(30,12,new_close,"alias");
        d.push(30,12,0x08000000,"alias");
        full("ambiguous_move_record");
        d.push(37,11,write_data,"x");
        d.push(37,11,write_data,"x");
        d.journal.back().usn-=step;
        full("journal_order");
        d.push(38,11,new_close,"fresh");
        a.push_back(file("fresh",38));
        auto generation=index.stats().generation;
        d.fail_list=true;
        bool failed=false;
        try {index.sync();} catch (const std::runtime_error&) {failed=true;}
        check(failed && index.stats().generation==generation &&
              !index.find("fresh",1).total,"Partial branch scan leaked");
        d.fail_list=false;
        scoped(2,"unpaired_rename");
        d.resolved={};
        d.push(40,12,created,"incoming",folder);
        d.push(38,11,old_name,"fresh");
        d.push(38,40,new_name,"child");
        a.pop_back();
        b.push_back(dir("incoming",40));
        d.tree["beta\\incoming"].push_back(file("child",38));
        scoped(4,"ambiguous_move");
        d.split=false;
        for (int i=0;i<65537;++i)
            d.push(500+i,11,deleted,"gone"+std::to_string(i));
        scoped(2,"event_limit");
        gen=index.stats().generation;
    }
    d.durable(db,gen);
    {
        Engine index(db,open());
        d.verify(index);
        d.push(38,40,new_close,"child");
        d.now.first=d.now.next;
        auto u=index.sync();
        check(u.full_scan && u.mode=="rebuild" && u.reason=="journal_truncated","Gap was narrowed");
        d.verify(index);
    }
}

void exercise(const char* filename) {
    Temp tmp;
    auto db=tmp.path/filename,root=tmp.path/"data";
    fs::create_directory(root);
    Model d;
    auto open=[&]{return make_ntfs(utf8(root),std::make_unique<Source>(d));};
    auto direct=[&](Engine& index) {
        auto before=d.lists.load(), probes=d.probes;
        auto generation=index.stats().generation;
        auto u=index.sync();
        if (u.mode!="replay" || !u.direct || u.scanned || d.lists!=before || d.probes==probes)
            throw std::runtime_error("Expected direct replay of "+d.journal.back().name+
                                     " at cursor "+std::to_string(d.now.next)+": "+u.reason);
        check(index.stats().generation==generation+1 && index.stats().checkpoint.cursor==d.now.next,
              "Direct batch should advance exactly one generation");
        d.verify(index);
        return u;
    };
    auto fallback=[&](Engine& index) {
        auto before=d.lists.load();
        auto u=index.sync();
        if (u.direct || !u.scanned || d.lists<=before)
            throw std::runtime_error("Expected scan fallback for "+d.journal.back().name+
                                     " at cursor "+std::to_string(d.now.next));
        check(index.stats().checkpoint.cursor==d.now.next,"Fallback did not advance cursor");
        d.verify(index);
        return u;
    };
    auto& alpha=d.tree.at("alpha");
    auto& beta=d.tree.at("beta");
    auto& parents=d.tree.at("");
    Id gen;
    {
        Engine index(db,open());
        check(index.sync().mode=="rebuild","Missing synthetic build");
        auto initial=index.stats();
        d.push(900,999,created,"elsewhere");
        auto ignored=index.sync();
        check(!ignored.direct && !ignored.scanned && index.stats().generation==initial.generation,
              "Unrelated traffic wrote index");
        alpha.push_back(file("资料.txt",high_ref,0));
        ++parents[0].mtime;
        d.push(high_ref,11,created,"资料.txt");
        direct(index);
        alpha[0].size=(Id{1}<<32)+7;
        ++alpha[0].mtime;
        d.push(high_ref,11,write_data,"资料.txt");
        direct(index);
        check(index.find("size:4294967303",2).total==1,"Large file lost during direct update");
        gen=index.stats().generation;
    }
    d.durable(db,gen);
    beta.push_back(alpha.back());
    alpha.clear();
    beta.back().name="moved.txt";
    ++parents[0].mtime;
    ++parents[1].mtime;
    d.push(high_ref,11,old_name,"资料.txt");
    d.push(high_ref,12,new_name,"moved.txt");
    d.push(high_ref,12,new_close,"moved.txt");
    {
        Engine index(db,open());
        d.split=true;
        auto reads=d.reads;
        auto moved=direct(index);
        check(d.reads==reads+3 && moved.direct==2 && index.find("path:beta moved.txt",2).total==1,
              "Cross-buffer move lost its destination");
        d.split=false;
        auto rename=[&](std::string name,unsigned reason=new_name) {
            d.push(high_ref,12,old_name,beta[0].name);
            beta[0].name=std::move(name);
            ++parents[1].mtime;
            d.push(high_ref,12,reason,beta[0].name);
        };
        auto unpaired=[&] {
            auto u=fallback(index);
            check(u.scanned==d.tree.size() && u.reason=="unpaired_rename",
                  "Unproven rename did not request a full reconciliation");
        };
        rename("between.txt");
        direct(index);
        check(!index.sync().journal_records,"Idle poll replayed a pair");
        // A close can be read separately. It must still probe the final
        // destination, since metadata may have changed since the last commit.
        beta[0].size=113;
        d.push(high_ref,12,new_close,"between.txt");
        check(direct(index).direct==1 && index.find("size:113",2).total==1,
              "Delayed close failed to refresh destination");
        d.push(high_ref,12,new_close,"between.txt");
        unpaired(); // a completed pair only permits one trailing close
        rename("once.txt",new_close);
        direct(index); // OLD followed by NEW|CLOSE is already complete
        d.push(high_ref,12,new_close,"once.txt");
        unpaired();
        rename("same.txt");
        d.push(high_ref,12,new_name,"same.txt");
        unpaired();
        rename("different.txt");
        d.push(high_ref,12,new_close,"other.txt");
        unpaired();
        rename("parent.txt");
        d.push(high_ref,11,new_close,"parent.txt");
        unpaired();
        rename("ref.txt");
        d.push(high_ref+1,12,new_close,"ref.txt");
        unpaired();
        rename("flags.txt");
        d.push(high_ref,12,new_close|write_data,"flags.txt");
        unpaired();
        rename("interleaved.txt");
        d.push(high_ref,12,write_data,"interleaved.txt");
        d.push(high_ref,12,new_close,"interleaved.txt");
        unpaired();
        rename("moved.txt");
        direct(index);
        gen=index.stats().generation;
    }
    d.durable(db,gen);
    {
        Engine index(db,open());
        d.verify(index);
        // Without the paired sequence in memory, even an exact destination
        // match is insufficient to accept a lone NEW|CLOSE after restart.
        d.push(high_ref,12,new_close,"moved.txt");
        check(fallback(index).reason=="unpaired_rename","Inferred pair from path alone");
        beta.clear();
        ++parents[1].mtime;
        d.push(high_ref,12,deleted,"moved.txt");
        direct(index);

        // Full short-lived file trace observed on D:, including accumulated
        // creation flags, rename confirmation and a final delete.
        d.push(60,11,created,"A");
        d.push(60,11,0x102,"A");
        d.push(60,11,0x80000102u,"A");
        d.push(60,11,old_name,"A");
        d.push(60,11,new_name,"B");
        d.push(60,11,new_close,"B");
        d.push(60,11,0x80000200u,"B");
        ++parents[0].mtime;
        auto transient=direct(index);
        check(transient.direct==2 && !transient.added && !transient.removed,
              "Transient rename left a stale file");

        alpha.push_back(dir("nested",20));
        d.tree["alpha\\nested"]={file("descendant",21)};
        d.push(20,11,created,"nested",folder);
        fallback(index);
        d.tree.at("alpha\\nested").push_back(file("deep",22));
        ++alpha[0].mtime;
        d.push(22,20,created,"deep");
        direct(index);
        beta.push_back(dir("relocated",20));
        alpha.clear();
        d.tree["beta\\relocated"]=std::move(d.tree.at("alpha\\nested"));
        d.tree.erase("alpha\\nested");
        d.push(20,11,old_name,"nested",folder);
        d.push(20,12,new_name,"relocated",folder);
        fallback(index);
        d.tree.erase("beta\\relocated");
        beta.clear();
        d.push(20,12,deleted,"relocated",folder);
        fallback(index);

        alpha.push_back(file("source",30));
        d.push(30,11,new_name,"source"); // moved in with no old side
        fallback(index);
        alpha.clear();
        beta.push_back(file("unknown-target",30));
        d.push(30,11,old_name,"source"); // destination absent from journal
        fallback(index);
        beta.clear();
        d.push(30,12,old_name,"unknown-target");
        d.push(30,999,new_name,"outside");
        fallback(index);

        alpha.push_back(file("first",31));
        beta.push_back(file("alias",31));
        d.push(31,11,hard_link,"first");
        fallback(index);
        alpha[0].size=beta[0].size=17;
        d.push(31,11,write_data,"first");
        fallback(index);
        check(index.find("size:17",9).total==2,"Hard-link alias metadata stale");
        alpha.push_back(file("reused",32));
        d.push(32,11,created,"reused");
        direct(index);
        alpha.back()=file("reused",33,80);
        d.push(32,11,write_data,"reused");
        fallback(index);
        check(index.find("size:80",9).total==1,"Replaced FRN not reconciled");

        for (bool reverse:{false,true}) {
            alpha.back().size++;
            d.push(33,11,write_data,"reused");
            d.push(33,11,write_data,"reused");
            auto& a=d.journal.at(d.journal.size()-2);
            auto& b=d.journal.back();
            if (reverse) std::swap(a.usn,b.usn);
            else b.usn=a.usn;
            fallback(index);
        }
        beta.push_back(file("future",34));
        d.push(34,12,0x40000000,"future");
        fallback(index);
        alpha.push_back(file("unreported",35));
        std::array overflow{Change{"",EventKind::overflow}};
        auto u=index.refresh(overflow);
        check(!u.direct && u.scanned==d.tree.size(),"Overflow skipped full scan at current cursor");
        d.verify(index);

        beta.push_back(file("after-loss",39));
        d.fail_list=true;
        bool lost=false;
        try {index.refresh(overflow);} catch (const std::runtime_error&) {lost=true;}
        d.fail_list=false;
        check(lost && !index.find("after-loss",1).total,"Failed overflow scan leaked changes");
        auto retry=index.sync();
        check(retry.scanned==d.tree.size() && !retry.direct &&
              index.find("after-loss",1).total==1 && !index.sync().scanned,
              "Idle reconnect failed to retry pending overflow exactly once");
        d.verify(index);

        // A late uncertain probe must discard any preceding provisional updates.
        auto before=index.stats();
        alpha.push_back(file("ready",36));
        beta.push_back(file("uncertain",37));
        d.push(36,11,created,"ready");
        d.push(37,12,created,"uncertain");
        d.uncertain="uncertain";
        d.fail_list=true;
        bool failed=false;
        try {index.sync();} catch (const std::runtime_error&) {failed=true;}
        check(failed && index.stats().checkpoint==before.checkpoint &&
              index.stats().generation==before.generation && !index.find("ready",1).total &&
              !index.find("uncertain",1).total,"Failed fallback leaked provisional changes");
        index.validate();
        d.fail_list=false;
        gen=before.generation;
    }
    {
        Engine index(db,open());
        check(index.stats().generation==gen && !index.find("ready",1).total,
              "Failed batch altered persisted generation");
        fallback(index);
        d.uncertain.clear();
        beta.push_back(file("gap",38));
        d.push(38,12,created,"gap");
        auto before=index.stats();
        d.lose_during_probe=true;
        bool rejected=false;
        try {index.sync();} catch (const std::runtime_error&) {rejected=true;}
        d.lose_during_probe=false;
        check(rejected && index.stats().checkpoint==before.checkpoint &&
              index.stats().generation==before.generation && !index.find("gap",1).total,
              "Lost journal during a successful probe published a partial generation");
        auto u=index.sync();
        check(!u.direct && u.mode=="rebuild" && u.reason=="journal_truncated",
              "Journal gap did not rebuild");
        d.verify(index);
        gen=index.stats().generation;
    }
    d.durable(db,gen);
    Engine offline(db);
    d.verify(offline);
}
} // namespace

int main() try {
    mixed_audit_batch();
    exercise("direct.db");
    exercise("direct.osb");
    exercise_volume("volume.osb");
    exercise_volume("volume.db");
    std::cout<<"Direct USN replay, fallback, rollback and persistence passed\n";
} catch (const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
