// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine.hpp"
#include "ntfs.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <iterator>
#include <map>
#include <random>
#include <stdexcept>
#include <utility>

namespace {
using namespace opens;
namespace fs=std::filesystem;
constexpr Id root_ref=0x2100000003ULL, first_parent=root_ref+1;
constexpr Id first_usn=1024, stride=128;
constexpr std::array<Id,4> sizes{0,17,65536,0x100000007ULL};

void check(bool ok,const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

struct Workspace {
    fs::path dir=fs::current_path()/("replay-diff-"+std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Workspace() {check(fs::create_directory(dir),"Cannot reserve scratch directory");}
    ~Workspace() {std::error_code ec;fs::remove_all(dir,ec);}
};

struct Folder {
    Entry self;
    std::map<std::string,Entry,std::less<>> files;
};

// The journal reports identities and names. Only the independent directory
// model carries the final size, timestamp and set of surviving names.
struct Model {
    Journal now{17,root_ref,23,first_usn,first_usn,first_usn};
    std::vector<UsnEntry> journal;
    std::array<Folder,16> dirs;
    Id next_ref=0x4300000100ULL,stamp=1;
    std::mt19937 rng{0x4f534231};

    Model() {
        for (unsigned i=0;i<dirs.size();++i) {
            auto& d=dirs[i];
            d.self={"subtree-"+std::to_string(i),0,stamp,true,first_parent+i};
            for (unsigned j=0;j<64;++j) {
                auto name="base-"+std::to_string(j)+".dat";
                d.files.emplace(name,Entry{name,sizes[j%sizes.size()],stamp,false,next_ref++});
            }
        }
    }
    const Folder& folder(std::string_view path,Id expected) const {
        const auto& d=dirs.at(expected-first_parent);
        check(d.self.name==path,"Parent identity mismatch");
        return d;
    }
    void push(Folder& d,const Entry& e,unsigned reason) {
        journal.push_back({e.ref,d.self.ref,now.next,reason,0,e.name});
        now.next+=stride;
        if (reason & 0x3300) d.self.mtime=++stamp;
    }
    void put(Folder& d,Entry e,unsigned reason) {
        auto name=e.name;
        auto [it,ok]=d.files.emplace(std::move(name),std::move(e));
        check(ok,"Test model name collision");
        push(d,it->second,reason);
    }
    void create(Folder& d,std::string name) {
        put(d,{std::move(name),sizes[rng()%sizes.size()],++stamp,false,next_ref++},0x100);
    }
    void write(Folder& d,const std::string& name) {
        auto& e=d.files.at(name);
        auto i=std::find(sizes.begin(),sizes.end(),e.size)-sizes.begin();
        e.size=sizes[(i+1)%sizes.size()];
        e.mtime=++stamp;
        push(d,e,0x80000001u);
    }
    Entry take(Folder& d,const std::string& name,unsigned reason) {
        auto node=d.files.extract(name);
        check(!node.empty(),"Missing synthetic input");
        auto e=std::move(node.mapped());
        push(d,e,reason);
        return e;
    }
    void move(Folder& src,const std::string& name,Folder& dst,std::string target) {
        auto e=take(src,name,0x1000);
        e.name=std::move(target);
        put(dst,std::move(e),0x2000);
    }
    void mutate(unsigned action) {
        auto& src=dirs[rng()%dirs.size()];
        auto& dst=dirs[rng()%dirs.size()];
        auto fresh="edit-"+std::to_string(now.next)+".bin";
        if (src.files.empty() || action==0) return create(src,fresh);
        auto name=std::next(src.files.begin(),rng()%src.files.size())->first;
        switch (action) {
            case 1: write(src,name); break;
            case 2: take(src,name,0x200); break;
            case 3: move(src,name,dst,fresh); break;
            case 4: // Same name, different FRN, then mutate the new file.
                take(src,name,0x200);
                create(src,name);
                write(src,name);
                break;
            case 5: // Intermediate destination disappears before replay.
                move(src,name,dst,fresh);
                write(dst,fresh);
                move(dst,fresh,src,fresh+".final");
                break;
            case 6:
                create(dst,fresh);
                write(dst,fresh);
                take(dst,fresh,0x200);
                break;
            default:
                write(src,name);
                write(src,name);
        }
    }
};

struct Source final : NtfsSource {
    const Model& m;
    bool probes;
    Source(const Model& model,bool enabled):m(model),probes(enabled) {}
    // The model is immutable for the entire duration of a replay.
    bool parallel_probes() const noexcept override { return true; }
    Journal query() override {return m.now;}
    void enumerate(const Accept& emit) override {
        for (const auto& d:m.dirs) emit({d.self.ref,root_ref,0,0,0x10,d.self.name});
    }
    Id read(Id journal,Id cursor,const Accept& emit) override {
        check(journal==m.now.journal && cursor>=first_usn && cursor<m.now.next &&
              (cursor-first_usn)%stride==0,"Invalid read position");
        // Small reads also split rename pairs across buffers.
        for (unsigned n=0;n<3 && cursor<m.now.next;++n,cursor+=stride)
            emit(m.journal.at((cursor-first_usn)/stride));
        return cursor;
    }
    void list(std::string_view path,Id expected,const EntrySink& emit) override {
        if (path.empty()) {
            check(expected==root_ref,"Unexpected root");
            for (const auto& d:m.dirs) emit(d.self);
        } else {
            for (const auto& [_,e]:m.folder(path,expected).files) emit(e);
        }
    }
    Probe probe(std::string_view path,Id expected,std::string_view leaf) override {
        if (!probes) return {};
        if (path.empty()) {
            check(expected==root_ref,"Unexpected root probe");
            for (const auto& d:m.dirs)
                if (d.self.name==leaf) return {ProbeState::present,d.self,1};
            return {ProbeState::missing,{},1};
        }
        const auto& d=m.folder(path,expected);
        auto it=d.files.find(leaf);
        if (it==d.files.end()) return {ProbeState::missing,{},d.self.mtime};
        return {ProbeState::present,it->second,d.self.mtime};
    }
};

void verify(const Engine& engine,const Model& m,unsigned round) {
    engine.validate();
    const auto stats=engine.stats();
    check(stats.checkpoint.cursor==m.now.next,"Checkpoint mismatch");
    auto root=engine.root();
    std::replace(root.begin(),root.end(),'\\','/');
    std::vector<std::string> all,subset;
    std::map<Id,std::vector<std::string>> by_size;
    const auto& chosen=m.dirs[round%m.dirs.size()];
    for (const auto& d:m.dirs) for (const auto& [name,e]:d.files) {
        auto path=root+"/"+d.self.name+"/"+name;
        all.push_back(path);
        by_size[e.size].push_back(path);
        if (&d==&chosen) subset.push_back(path);
    }
    check(stats.records==all.size()+m.dirs.size() && stats.folders==m.dirs.size(),"Record count");
    auto compare=[&](std::string text,const std::vector<std::string>& expected) {
        auto result=engine.find(text,stats.records+1);
        for (auto& path:result.paths) std::replace(path.begin(),path.end(),'\\','/');
        std::sort(result.paths.begin(),result.paths.end());
        check(result.generation==stats.generation && result.total==expected.size() &&
              result.paths==expected,"Round "+std::to_string(round)+" failed: "+text);
    };
    std::sort(all.begin(),all.end());
    compare("file:",all);
    compare("file: path:"+chosen.self.name+"/",subset);
    for (Id size:sizes) {
        auto& paths=by_size[size];
        std::sort(paths.begin(),paths.end());
        compare("size:"+std::to_string(size),paths);
    }
}

void exercise() {
    Workspace work;
    auto root=work.dir/"root";
    fs::create_directory(root);
    auto raw=root.u8string();
    std::string path(raw.begin(),raw.end());
    Model m;
    auto db=work.dir/"probe.osb";
    auto open=[&](bool probes) {
        return std::make_unique<Engine>(probes?db:work.dir/"scan.osb",
            make_ntfs(path,std::make_unique<Source>(m,probes)));
    };
    auto probe=open(true),scan=open(false);
    for (auto* e:{probe.get(),scan.get()}) {
        check(e->sync().mode=="rebuild","Initial snapshot");
        verify(*e,m,0);
    }
    Id direct=0,scanned=0,baseline=0;
    constexpr unsigned rounds=40;
    for (unsigned i=1;i<=rounds;++i) {
        const auto start=m.journal.size();
        if (i==1) {
            for (unsigned j=0;j<96;++j)
                m.create(m.dirs[j%m.dirs.size()],"added-"+std::to_string(j)+".bin");
        } else {
            const auto count=1+m.rng()%5;
            for (unsigned j=0;j<count;++j) m.mutate(i<=9 ? i-2 : m.rng()%8);
        }
        auto a=probe->sync(),b=scan->sync();
        check(a.mode=="replay" && b.mode=="replay" &&
              a.journal_records==m.journal.size()-start && b.journal_records==a.journal_records,
              "Replay lost journal entries");
        direct+=a.direct;
        scanned+=a.scanned;
        baseline+=b.scanned;
        verify(*probe,m,i);
        verify(*scan,m,i);
        if (i==1) {
            check(a.direct==96 && !a.scanned && b.scanned==17,"Burst did not use exact names");
            std::cout<<"96 synthetic creates: direct="<<a.direct<<", scans="<<a.scanned
                     <<", scans without probes="<<b.scanned<<'\n';
        }
        if (i%10==0) {
            probe.reset();
            {Engine offline(db);verify(offline,m,i);}
            probe=open(true);
            auto idle=probe->sync();
            check(!idle.journal_records && !idle.scanned,"Reopen replayed committed records");
            verify(*probe,m,i);
        }
    }
    check(direct>0 && scanned<baseline,"No reduction in directory scans");
    std::cout<<rounds<<" synthetic batches, journal records="<<m.journal.size()
             <<", direct="<<direct<<", scans="<<scanned<<", scans without probes="<<baseline<<'\n';

    // Same operation mix as the offline benchmark, without a real volume.
    probe.reset();
    scan.reset();
    for (unsigned j=0;j<128;++j) {
        auto& d=m.dirs[j%16];
        auto name="stage-"+std::to_string(j);
        m.create(d,name);
        m.push(d,d.files.at(name),0x102); // create + extend
        m.push(d,d.files.at(name),0x80000102u); // accumulated create + extend + close
        if (j<32) {
            m.move(d,name,d,name+"-moved");
            m.push(d,d.files.at(name+"-moved"),0x80002000u); // NEW repeated on close
        }
        else if (j<64) m.take(d,name,0x80000200u);
    }
    probe=open(true);
    scan=open(false);
    auto a=probe->sync(),b=scan->sync();
    check(a.direct==160 && !a.scanned && a.added==96 && a.removed==0 &&
          b.scanned==17 && b.added==96 && b.removed==0,"Offline catch-up mix");
    verify(*probe,m,41);
    verify(*scan,m,41);
    std::cout<<"Offline 128 creates + 32 moves + 32 deletes: direct="<<a.direct
             <<", scans="<<a.scanned<<", scans without probes="<<b.scanned
             <<", final additions="<<a.added<<'\n';
    probe.reset();
    {Engine offline(db);verify(offline,m,41);}
}
}

int main() try {
    exercise();
    return 0;
} catch (const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
