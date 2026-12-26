// SPDX-License-Identifier: GPL-3.0-or-later
#include "binary_store.hpp"
#include "binary_io.hpp"
#include "workers.hpp"
#include <atomic>
#include "store_validation.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <nmmintrin.h>
#endif

namespace opens {
namespace {
using validation::require;
using u64 = std::uint64_t;
using u32 = std::uint32_t;
using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
using View = std::span<const Byte>;
constexpr u32 base = 1, delta = 2, paged = 3;
constexpr std::size_t page_rows = 4096;
constexpr std::size_t header = 32, trailer = 8;
constexpr std::array<Byte,4> magic{'O','S','B','1'};
constexpr u64 seal = 0x31444e4542534f21ULL; // "!OSBEND1"

// CRC32C detects torn writes and accidental changes. It is not authentication.
constexpr auto crc_table = [] {
    std::array<u32,256> table{};
    for (u32 i=0;i<256;++i) {
        auto c=i;
        for (int j=0;j<8;++j) c=(c>>1)^((c&1)?0x82f63b78U:0);
        table[i]=c;
    }
    return table;
}();
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#if defined(__clang__)
__attribute__((target("sse4.2,crc32")))
#else
__attribute__((target("sse4.2")))
#endif
u32 fast_crc(View v) {
    u64 c=0xffffffffU;
    while (v.size()>=8) {
        u64 word;
        std::memcpy(&word,v.data(),8);
        c=_mm_crc32_u64(c,word);
        v=v.subspan(8);
    }
    for (Byte b:v) c=_mm_crc32_u8(static_cast<u32>(c),b);
    return ~static_cast<u32>(c);
}
#endif
u32 crc(View v) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (__builtin_cpu_supports("sse4.2")) return fast_crc(v);
#endif
    u32 c=0xffffffffU;
    for (Byte b:v) c=crc_table[(c^b)&255]^(c>>8);
    return ~c;
}

template<class T> void put(Byte* dst,T x) {
    for (std::size_t i=0;i<sizeof(T);++i) dst[i]=static_cast<Byte>(x>>(8*i));
}
template<class T> T get(const Byte* in) {
    T x=0;
    for (std::size_t i=0;i<sizeof(T);++i) x|=T(in[i])<<(8*i);
    return x;
}
void var(Bytes& dst,u64 x) {
    while (x>=128) {
        dst.push_back(static_cast<Byte>(x|128));
        x>>=7;
    }
    dst.push_back(static_cast<Byte>(x));
}
void text(Bytes& dst,std::string_view s) {
    dst.insert(dst.end(),s.begin(),s.end());
}
struct Reader {
    View in;
    u64 var() {
        u64 value=0;
        for (unsigned shift=0;shift<=63;shift+=7) {
            require(!in.empty(),"Truncated OSB integer");
            auto b=in.front();
            in=in.subspan(1);
            require(shift<63 || b<=1,"Overflow in OSB integer");
            value|=u64(b&127)<<shift;
            if (!(b&128)) {
                require(!shift || b,"Noncanonical OSB integer");
                return value;
            }
        }
        throw std::runtime_error("Invalid OSB integer");
    }
    std::string_view take(u64 n) {
        require(n<=in.size(),"Truncated OSB string");
        auto p=reinterpret_cast<const char*>(in.data());
        in=in.subspan(n);
        return {p,static_cast<std::size_t>(n)};
    }
};

// Zigzag encode a modular difference without signed overflow, including
// extreme 64-bit timestamps. Split the NTFS sequence number from its ordinal.
u64 diff(u64 value,u64 before) {
    auto x=value-before;
    return (x<<1)^(0-(x>>63));
}
u64 undiff(u64 x,u64 before) {
    return before+((x>>1)^(0-(x&1)));
}
constexpr u64 low48=(u64(1)<<48)-1;
struct Encoder {
    Bytes& dst;
    Row prev{};
    void add(const Row& r) {
        validation::validate(r);
        require(r.name.size()<=32767,"OSB filename too long");
        std::size_t same=0;
        auto common=std::min(r.name.size(),prev.name.size());
        while (same<common && r.name[same]==prev.name[same]) ++same;
        var(dst,diff(r.id,prev.id));
        var(dst,diff(r.parent,prev.parent));
        var(dst,r.size);
        var(dst,diff(r.mtime,prev.mtime));
        var(dst,diff(r.ref&low48,prev.ref&low48));
        var(dst,diff(r.ref>>48,prev.ref>>48));
        var(dst,same);
        var(dst,((r.name.size()-same)<<1)|r.directory);
        text(dst,std::string_view(r.name).substr(same));
        prev=r;
    }
};
void next_row(Reader& in,Row& r) {
    r.id=undiff(in.var(),r.id);
    r.parent=undiff(in.var(),r.parent);
    r.size=in.var();
    r.mtime=undiff(in.var(),r.mtime);
    u64 lo=undiff(in.var(),r.ref&low48);
    u64 hi=undiff(in.var(),r.ref>>48);
    require(lo<=low48 && hi<=65535,"Invalid OSB reference");
    r.ref=(hi<<48)|lo;
    auto same=in.var(), tag=in.var();
    r.directory=tag&1;
    require(same<=r.name.size() && (tag>>1)<=32767-same,"Invalid OSB name prefix or suffix");
    r.name.resize(same);
    r.name.append(in.take(tag>>1));
    validation::validate(r);
}

struct Frame {
    u32 kind, chain;
    u64 generation;
    Checkpoint cp;
    std::string_view root;
    u64 rows, removed;
    View data;
};
// Only a short final delta can be discarded. A complete frame with an
// invalid checksum, sequence or commit marker stops recovery.
bool frame(View& file,Frame& f,u32 previous,bool verify,u64 expected=0) {
    if (file.size()<header) {
        std::array<Byte,24> prefix{};
        std::copy(magic.begin(),magic.end(),prefix.begin());
        put(prefix.data()+4,delta);
        put(prefix.data()+16,expected);
        for (std::size_t i=0;i<std::min(file.size(),prefix.size());++i)
            if (i<8 || i>=16) require(file[i]==prefix[i],"Invalid OSB tail");
        return false;
    }
    auto p=file.data();
    require(std::equal(magic.begin(),magic.end(),p) &&
            crc(file.first(28))==get<u32>(p+28),"Invalid OSB header");
    f.kind=get<u32>(p+4);
    auto len=get<u64>(p+8);
    f.generation=get<u64>(p+16);
    f.chain=get<u32>(p+24);
    require(f.generation && f.generation<=INT64_MAX && len>=7,"Invalid OSB frame");
    if (expected) require(f.kind==delta && f.generation==expected,"Unexpected OSB generation");
    if (len>file.size()-header || file.size()-header-len<trailer) return false;
    View body=file.subspan(header,len);
    require(get<u64>(p+header+len)==(seal^f.generation),"Invalid OSB commit marker");
    if (verify) require(crc(body)==f.chain,"OSB payload checksum mismatch");
    file=file.subspan(header+len+trailer);
    Reader r{body};
    require(r.var()==previous,"Broken OSB frame chain");
    f.cp={r.var(),r.var(),r.var(),r.var()};
    f.root=f.kind==base || f.kind==paged ? r.take(r.var()) : std::string_view{};
    f.rows=r.var();
    f.removed=r.var();
    require(f.rows<=r.in.size()/8 && f.removed<=r.in.size()-8*f.rows,"Invalid OSB row count");
    f.data=r.in;
    return true;
}
void begin(Bytes& out,Checkpoint cp,u32 previous) {
    out.resize(header);
    var(out,previous);
    var(out,cp.volume); var(out,cp.root_ref); var(out,cp.journal); var(out,cp.cursor);
}
u32 finish(Bytes& out,u32 kind,u64 gen) {
    auto p=out.data();
    std::copy(magic.begin(),magic.end(),p);
    put(p+4,kind);
    put(p+8,u64(out.size()-header));
    put(p+16,gen);
    auto c=crc(View(out).subspan(header));
    put(p+24,c);
    put(p+28,crc(View(out).first(28)));
    out.resize(out.size()+trailer);
    put(out.data()+out.size()-trailer,seal^gen);
    return c;
}

// Dense local IDs use one bit each. High IDs after long-lived churn must
// never result in an allocation proportional to an untrusted maximum ID.
struct Seen {
    std::vector<u64> bits;
    std::unordered_set<u64> overflow;
    explicit Seen(std::size_t n) : bits(n/64+1) {}
    bool first(u64 id) {
        if (id/64>=bits.size()) return overflow.insert(id).second;
        auto& w=bits[id/64];
        auto bit=u64(1)<<(id%64);
        auto old=w;
        w|=bit;
        return !(old&bit);
    }
};
std::filesystem::path local(const std::string& path) {
    validation::validate_utf8(path);
    return std::filesystem::path(std::u8string(path.begin(),path.end()));
}
} // namespace

BinaryStore::BinaryStore(const std::string& path)
    : path_(path), lock_(local(path+".lock"),false) {
    if (std::filesystem::exists(std::filesystem::symlink_status(local(path)))) inspect();
}

void BinaryStore::inspect() {
    writer_.reset();
    image_=std::make_unique<bio::Mapping>(path_);
    View file=image_->view();
    Frame f{};
    require(frame(file,f,0,true) && (f.kind==base || f.kind==paged) && !f.removed,"Missing OSB snapshot");
    require(validation::valid_utf8(f.root),"Invalid OSB root");
    meta_={std::string(f.root),f.generation,f.cp};
    valid_=snapshot_=image_->view().size()-file.size();
    count_=f.rows;
    chain_=f.chain;
    frames_=0;
    while (!file.empty() && frame(file,f,chain_,true,meta_.generation+1)) {
        count_+=f.rows;
        meta_.generation=f.generation;
        meta_.checkpoint=f.cp;
        chain_=f.chain;
        valid_=image_->view().size()-file.size();
        ++frames_;
    }
}

void BinaryStore::load(const Emit& accept) {
    load_indexed([&](unsigned,std::size_t,const Row& r){accept(r);},false);
}

void BinaryStore::load_indexed(const IndexedEmit& accept,bool concurrent) {
    if (!valid_) return;
    if (!image_) inspect();
    auto buffer=std::move(image_);
    View file=buffer->view().first(valid_);
    Frame first{},f{};
    require(frame(file,first,0,false),"Missing OSB snapshot");
    // Resolve the latest mutation of each touched ID before streaming the
    // base. Keep only a small overlay, not a second copy of all filenames.
    struct Edit { u64 gen; Row value; };
    std::unordered_map<u64,Edit> overlay;
    u32 prev=first.chain;
    while (!file.empty()) {
        require(frame(file,f,prev,false),"Truncated OSB delta");
        prev=f.chain;
        Reader in{f.data};
        auto edit=[&](u64 id,const Row& row) {
            auto& e=overlay[id];
            require(id && id<=INT64_MAX && e.gen!=f.generation,"Invalid OSB mutation ID");
            e={f.generation,row};
        };
        for (u64 i=0;i<f.removed;++i) edit(in.var(),Row{});
        Row r{};
        for (u64 i=0;i<f.rows;++i) {
            next_row(in,r);
            edit(r.id,r);
        }
        require(in.in.empty(),"Unexpected OSB delta data");
    }
    // Each compressed page restarts the differential encoder. The length
    // table is implicit in the stream. Bound each reader before dispatch.
    std::vector<View> pages;
    if (first.kind==paged) {
        auto body=first.data;
        for (u64 i=0;i<first.rows;i+=page_rows) {
            require(body.size()>=4,"Missing OSB page length");
            auto n=get<u32>(body.data());
            body=body.subspan(4);
            require(n<=body.size() && n>=8*std::min<u64>(first.rows-i,page_rows),"Invalid OSB page length");
            pages.push_back(body.first(n));
            body=body.subspan(n);
        }
        require(body.empty(),"Unexpected OSB page data");
    } else pages.push_back(first.data);
    const unsigned workers=concurrent && pages.size()>=4 ? lanes : 1;
    std::vector<Seen> seen;
    for (unsigned i=0;i<workers;++i) seen.emplace_back(first.rows);
    std::atomic<unsigned> next{0};
    parallel(workers,[&]{
        const auto k=next.fetch_add(1,std::memory_order_relaxed);
        auto& ids=seen[k];
        Row row{};
        for (auto p=pages.size()*k/workers;p<pages.size()*(k+1)/workers;++p) {
            Reader in{pages[p]};
            row=Row{};
            auto start=p*page_rows;
            auto end=first.kind==paged ? std::min<u64>(first.rows,start+page_rows) : first.rows;
            for (auto i=start;i<end;++i) {
                next_row(in,row);
                require(ids.first(row.id),"Duplicate OSB ID");
                if (overlay.empty() || !overlay.contains(row.id)) accept(k,i,row);
            }
            require(in.in.empty(),"Unexpected OSB snapshot data");
        }
    });
    // Check IDs across pages without atomics on every decoded row.
    for (unsigned k=1;k<workers;++k) {
        for (std::size_t i=0;i<seen[k].bits.size();++i) {
            auto bits=seen[k].bits[i];
            require(!(bits&seen[0].bits[i]),"Duplicate OSB ID across pages");
            seen[0].bits[i]|=bits;
        }
        for (auto id:seen[k].overflow) require(seen[0].first(id),"Duplicate sparse OSB ID");
    }
    auto pos=first.rows;
    for (auto& [id,e]:overlay) if (e.value.id) accept(0,pos++,e.value);
}

bool BinaryStore::needs_compaction() const {
    return frames_>=1024 || valid_-snapshot_>=std::max<std::size_t>(1<<20,snapshot_/4);
}

std::uint64_t BinaryStore::replace(const std::string& root,u64 expected,std::size_t count,
                                   const Source& source,Checkpoint cp,bool compact) {
    require(!uncertain_ && expected==meta_.generation && expected<INT64_MAX &&
            (!expected || root==meta_.root) && (!compact || (expected && cp==meta_.checkpoint)),
            "OSB snapshot conflict or reopen required");
    validation::validate_utf8(root);
    Meta next{root,expected+!compact,cp};
    Bytes out;
    out.reserve(128+root.size()+count*32);
    begin(out,cp,0);
    var(out,root.size()); text(out,root);
    var(out,count); var(out,0);
    Encoder encoder{out};
    Seen ids(count);
    std::size_t n=0;
    const bool split=count>=4*page_rows;
    std::size_t page=0;
    source([&](const Row& row) {
        require(++n<=count && ids.first(row.id),"Duplicate or unexpected OSB ID");
        if (split && (n-1)%page_rows==0) {
            page=out.size();
            out.resize(page+4);
            encoder.prev=Row{};
        }
        encoder.add(row);
        if (split && (!(n%page_rows) || n==count))
            put(out.data()+page,static_cast<u32>(out.size()-page-4));
    });
    require(n==count,"OSB snapshot row count mismatch");
    auto chain=finish(out,split?paged:base,next.generation);
    image_.reset();
    writer_.reset();
    uncertain_=true;
    bio::replace(path_,out);
    meta_=std::move(next);
    snapshot_=valid_=out.size();
    count_=count;
    frames_=0;
    chain_=chain;
    uncertain_=false;
    return meta_.generation;
}

std::uint64_t BinaryStore::apply(u64 expected,std::span<const Row> rows,
                                 std::span<const u64> removed,Checkpoint cp) {
    require(!uncertain_ && expected && expected==meta_.generation && expected<INT64_MAX,
            "OSB update conflict or reopen required");
    Bytes out;
    begin(out,cp,chain_);
    var(out,rows.size()); var(out,removed.size());
    std::unordered_set<u64> ids;
    for (auto id:removed) {
        require(id && id<=INT64_MAX && ids.insert(id).second,"Invalid OSB delete");
        var(out,id);
    }
    Encoder encoder{out};
    for (auto& r:rows) {
        require(ids.insert(r.id).second,"Duplicate OSB update");
        encoder.add(r);
    }
    auto chain=finish(out,delta,expected+1);
    image_.reset();
    // An ambiguous flush or rename failure requires reopening from disk.
    uncertain_=true;
    try {
        if (!writer_) writer_=std::make_unique<bio::Appender>(path_);
        timing_=writer_->append(valid_,out);
    } catch (...) {
        writer_.reset();
        throw; // uncertain_ stays set until this database is reopened.
    }
    valid_+=out.size();
    chain_=chain;
    ++frames_;
    meta_.checkpoint=cp;
    count_+=rows.size();
    uncertain_=false;
    return ++meta_.generation;
}
} // namespace opens
