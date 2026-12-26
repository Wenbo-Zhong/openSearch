// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine.hpp"
#include "binary_store.hpp"
#include "binary_io.hpp"
#include <chrono>
#include <cassert>
#include <filesystem>
#include <algorithm>
#include <iostream>

namespace fs=std::filesystem;
using namespace opens;
namespace {
constexpr Id count=24577;
struct Temp {
    fs::path dir=fs::temp_directory_path()/("opens-pages-"+std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp(){assert(fs::create_directory(dir));}
    ~Temp(){std::error_code ec;fs::remove_all(dir,ec);}
};
void reject(auto f) {
    try {f();} catch (const std::exception&) {return;}
    throw std::runtime_error("Invalid snapshot accepted");
}
using Bytes=std::vector<std::uint8_t>;
void put32(Bytes& data,std::size_t off,std::uint32_t n){
    for (int i=0;i<4;++i) data[off+i]=std::uint8_t(n>>(8*i));
}
std::uint32_t crc(std::span<const std::uint8_t> bytes) {
    std::uint32_t x=~0u;
    for (auto b:bytes) {
        x^=b;
        for (int i=0;i<8;++i) x=(x>>1)^((x&1)?0x82f63b78U:0);
    }
    return ~x;
}
void seal(Bytes& image) {
    auto v=std::span(image);
    put32(image,24,crc(v.subspan(32,image.size()-40)));
    put32(image,28,crc(v.first(28)));
}
void test() {
    Temp tmp;
    auto file=tmp.dir/"test.osb";
    auto raw=file.u8string();
    std::string path(raw.begin(),raw.end());
    auto source=[](const BinaryStore::Emit& emit){
        for (Id id=1;id<=count;++id)
            emit({id,0,id%103,id*777,false,"x"+std::to_string(100000+id),(Id(13)<<48)+id%901});
    };
    {
        BinaryStore db(path);
        assert(db.replace("/r",0,count,source,{})==1);
        Id n=0;
        db.load([&](const Row& r){++n; assert(n==r.id);});
        assert(n==count);
    }
    auto original=bio::read(path);
    assert(original.at(4)==3);
    {
        Engine e(file);
        auto s=e.stats();
        assert(s.startup.mapped && s.records==count && s.ref_pages>0 && s.ref_bytes<count*6);
        assert(e.find("file:",1).paths.front()=="/r/x100001");
#if OPENSEARCH_HAS_PCRE2
        const auto filtered=e.find(R"(file:regex:^X\d{5}7$ !regex:^x100007$)",3);
        assert(filtered.total==(count+3)/10-1);
        assert((filtered.paths==std::vector<std::string>{"/r/x100017","/r/x100027","/r/x100037"}));
#endif
        e.validate();
    }
    // Snapshot metadata: five zero values, root length and "/r", three
    // bytes for the row count, zero deletes. Re-seal malformed bodies so
    // bounds checks have to work independently of the outer checksum.
    const std::size_t start=32+5+3+3+1;
    auto corrupted=original;
    put32(corrupted,start,UINT32_MAX);
    seal(corrupted);
    bio::replace(path,corrupted);
    reject([&]{Engine e(file);});
    corrupted=original;
    auto second=start+4+original[start]+(original[start+1]<<8)+(original[start+2]<<16);
    assert(original[second+4]==0x82 && original[second+5]==64);
    // 4097 -> 4096 with the same varint length. Reuses the last ID of
    // the preceding worker's page without changing any data boundaries.
    corrupted[second+4]=0x80;
    seal(corrupted);
    bio::replace(path,corrupted);
    reject([&]{Engine e(file);});
    bio::replace(path,original);
    {
        BinaryStore db(path);
        auto change=std::vector<Row>{{1,0,1234,0,false,"z-end",99},
                                      {count+1,0,1234,0,false,"a-start",99}};
        std::vector<Id> deleted{4096,4097,count};
        assert(db.apply(1,change,deleted,{})==2);
        const Row back[]={{4096,0,1234,0,false,"back",99}};
        assert(db.apply(2,back,{},{})==3);
    }
    {
        Engine e(file);
        assert(e.stats().generation==3 && e.stats().records==count-1);
        auto hits=e.find("size:1234",3);
        assert((hits.paths==std::vector<std::string>{"/r/a-start","/r/back","/r/z-end"}));
        e.validate();
    }
    {
        BinaryStore db(path);
        const Row duplicate[]={{count+2,0,0,0,false,"back",3}};
        assert(db.apply(3,duplicate,{},{})==4);
    }
    reject([&]{Engine e(file);});
}
}
int main() {
    test();
    std::cout<<"Paged mapping, invalid length and IDs, deltas and duplicate names passed\n";
}
