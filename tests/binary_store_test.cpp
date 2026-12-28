// SPDX-License-Identifier: GPL-3.0-or-later
#include "binary_io.hpp"
#include "binary_store.hpp"
#include "engine.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>

using namespace opens;
namespace fs=std::filesystem;
using Bytes=std::vector<std::uint8_t>;
using Rows=std::map<Id,Row>;

struct Temp {
    fs::path path=fs::temp_directory_path()/("osb-"+std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { assert(fs::create_directory(path)); }
    ~Temp() { std::error_code ec; fs::remove_all(path,ec); }
};

template<class F> void reject(F f) {
    try { f(); } catch (const std::exception&) { return; }
    throw std::runtime_error("Invalid operation succeeded");
}
Rows read_all(BinaryStore& b) {
    Rows rows;
    b.load([&](const Row& r){assert(rows.emplace(r.id,r).second);});
    return rows;
}
void write_bytes(const fs::path& path,const Bytes& data,std::size_t n) {
    std::ofstream out(path,std::ios::binary|std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()),n);
    out.close();
    assert(out.good());
}

int main() {
    Temp tmp;
    auto file=tmp.path/u8"测试.osb";
    auto raw=file.u8string();
    std::string path(raw.begin(),raw.end());
    const std::string root="/test";
    const auto max=std::numeric_limits<Id>::max();
    Checkpoint a{max,1,2,10},b{max,1,2,20};
    const Id big=(Id(1)<<50)+7;
    std::vector<Row> rows={{big,1,max,max,false,"条目一",max},
                           {2,1,1,0,false,"条目二",0},
                           {1,0,0,1,true,"folder",7},
                           {3,0,6,max-1,false,"条目二",55}};
    auto source=[&](const auto& emit){for (auto& r:rows) emit(r);};
    std::vector<Id> gone={2};
    std::vector<Row> edits={{big,1,1,1,false,"条目三",1},{8,0,8,8,false,"z",8}};
    std::size_t base;
    {
        BinaryStore db(path);
        reject([&]{BinaryStore second(path);});
        reject([&]{db.replace(root,0,3,source,a);});
        assert(!fs::exists(file));
        assert(db.replace(root,0,rows.size(),source,a)==1);
        base=fs::file_size(file);
        reject([&]{db.apply(0,edits,gone,b);});
        reject([&]{db.replace("/other",1,4,source,b);});
        reject([&]{db.apply(1,edits,std::vector<Id>{big},b);});
        auto original=read_all(db);
        for (auto& r:rows) {
            const auto& saved=original.at(r.id);
            assert(saved.name==r.name && saved.parent==r.parent && saved.mtime==r.mtime &&
                   saved.directory==r.directory && saved.ref==r.ref && saved.size==r.size);
        }
        assert(db.apply(1,edits,gone,b)==2);
    }
    auto all=bio::read(path);
    // Interrupt the final append at every byte. Never mix checkpoints and rows.
    for (auto n=base;n<all.size();++n) {
        write_bytes(file,all,n);
        BinaryStore db(path);
        assert(db.meta().generation==1 && db.meta().checkpoint==a && read_all(db).contains(2));
        if (n==all.size()-1) assert(db.apply(1,edits,gone,b)==2);
    }
    assert(bio::read(path)==all);
    // The writer must keep each generation independently recoverable, even
    // when the next append is interrupted on a reused handle.
    {
        BinaryStore db(path);
        assert(read_all(db).size()==4);
        assert(db.apply(2,{},{},{max,1,2,30})==3);
        assert(!db.last_append().reused);
        assert(db.apply(3,{},std::vector<Id>{8},{max,1,2,40})==4);
#ifdef _WIN32
        assert(db.last_append().reused);
        reject([&]{bio::append(path,0,{});});
#endif
        auto saved=read_all(db); // remapping has to close the pinned handle
        assert(!saved.contains(8));
        assert(db.apply(4,edits,{},Checkpoint{max,1,2,50})==5);
        assert(!db.last_append().reused);
        saved.emplace(8,edits[1]);
        // Replace directly after an append, without an intervening remap.
        assert(db.replace(root,5,saved.size(),[&](auto& emit){
            for (const auto& [id,row]:saved) emit(row);
        },{max,1,2,50},true)==5);
        assert(db.apply(5,{},std::vector<Id>{8},{max,1,2,60})==6);
        assert(!db.last_append().reused);
        assert(db.apply(6,edits,{},Checkpoint{max,1,2,70})==7);
#ifdef _WIN32
        assert(db.last_append().reused);
#endif
    }
    auto multiple=bio::read(path);
    std::size_t end6=0;
    for (int frame=0;frame<2;++frame) {
        Id length=0;
        for (int j=0;j<8;++j) length|=Id(multiple.at(end6+8+j))<<(8*j);
        end6+=40+length;
    }
    assert(end6<multiple.size());
    for (auto n=end6;n<=multiple.size();++n) {
        write_bytes(file,multiple,n);
        BinaryStore db(path);
        const bool complete=n==multiple.size();
        assert(db.meta().generation==(complete?7:6));
        assert(db.meta().checkpoint.cursor==(complete?70:60));
        assert(read_all(db).contains(8)==complete);
        if (n+1==multiple.size()) {
            assert(db.apply(6,edits,{},Checkpoint{max,1,2,70})==7);
            assert(read_all(db).contains(8));
        }
    }
#ifdef _WIN32
    {
        BinaryStore db(path);
        assert(read_all(db).contains(8));
        {
            bio::Mapping pin(path);
            reject([&]{db.apply(7,{},std::vector<Id>{8},{max,1,2,80});});
        }
        assert(db.meta().generation==7 && db.meta().checkpoint.cursor==70);
        reject([&]{db.apply(7,{},std::vector<Id>{8},{max,1,2,80});});
    }
    assert(bio::read(path)==multiple);
#endif
    for (auto n:{0u,4u,12u,31u,35u}) {
        write_bytes(file,all,n);
        reject([&]{BinaryStore db(path);});
    }
    // One flipped bit in any header, body or commit seal must be rejected.
    for (std::size_t n=0;n<all.size();++n) {
        all[n]^=1;
        write_bytes(file,all,all.size());
        reject([&]{BinaryStore db(path); read_all(db);});
        all[n]^=1;
    }
    write_bytes(file,all,all.size());
    {
        BinaryStore db(path);
        assert(db.meta().generation==2 && db.meta().checkpoint==b);
        auto r=read_all(db);
        assert(r.size()==4 && r.at(big).name=="条目三" && !r.contains(2) && r.contains(8));
        assert(db.replace(root,2,r.size(),[&](auto& emit){
            for (auto& [id,row]:r) emit(row);
        },b,true)==2);
        assert(fs::file_size(file)<all.size() && !db.needs_compaction());
        // Force the size threshold with a large batch, then compact it.
        std::vector<Row> batch;
        for (int i=0;i<40;++i) batch.push_back({Id(i+10),0,0,0,false,std::string(30000,char('A'+i%26)),0});
        assert(db.apply(2,batch,{},b)==3 && db.needs_compaction());
        r=read_all(db);
        assert(r.size()==44);
        assert(db.replace(root,3,r.size(),[&](auto& emit){
            for (auto& [id,row]:r) emit(row);
        },b,true)==3);
        assert(!db.needs_compaction());
        assert(db.replace(root,3,0,[](auto&){},a)==4);
    }
    {
        BinaryStore db(path);
        assert(db.meta().generation==4 && read_all(db).empty());
    }
    // A valid checksum alone cannot justify a disconnected graph.
    rows={{1,2,0,1,true,"x"},{2,1,0,1,true,"y"}};
    { BinaryStore db(path); db.replace(root,4,2,source,a); }
    reject([&]{Engine offline(file);});
    // Populate all four link stripes and exercise the high-ID fallback on a
    // paged snapshot. Child records precede their directories on disk.
    rows.clear();
    const Id parents[]{1,17,33,49,big};
    for (Id i=0;i<17000;++i)
        rows.push_back({i+100,parents[i%5],i,0,false,"file-"+std::to_string(i),i+9});
    for (auto id:parents) rows.push_back({id,0,0,1,true,"dir-"+std::to_string(id),id});
    { BinaryStore db(path); db.replace(root,5,rows.size(),source,a); }
    {
        Engine offline(file);
        offline.validate();
        assert(offline.stats().folders==5 && offline.stats().records==rows.size());
        assert(offline.find("file:",1).total==17000);
    }
    Id gen=6;
    for (Id missing:{Id(2),big+1}) {
        rows.front().parent=missing;
        { BinaryStore db(path); db.replace(root,gen++,rows.size(),source,a); }
        reject([&]{Engine offline(file);});
    }
    std::cout<<"OSB snapshots, overlay, compaction, torn writes and corruption passed\n";
}
