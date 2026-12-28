// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine.hpp"
#include "blocks.hpp"
#include "binary_store.hpp"
#include "query.hpp"
#include "pointer_table.hpp"
#include "record.hpp"
#include "ref_index.hpp"
#include "record_pool.hpp"
#include "store.hpp"
#include "workers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <deque>
#include <exception>
#include <memory_resource>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define OPEN_SEARCH_AVX2 1
#endif

namespace opens {
namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
using detail::Record;
using store_os::tick_us;
struct NameSlot {
    Record* record=nullptr;
    std::uint64_t signature=0;
    NameSlot()=default;
    NameSlot(Record* item, bool defer=false) : record(item), signature(defer ? 0 : quad_mask(item->key())) {}
    operator Record*() const noexcept {return record;}
    Record* operator->() const noexcept {return record;}
};
struct Less {
    bool operator()(const Record* a, const Record* b) const {
        if (auto cmp = a->key().compare(b->key())) return cmp < 0;
        if (auto cmp = a->name().compare(b->name())) return cmp < 0;
        return a->id() < b->id();
    }
};
std::string_view name_of(Record* r) noexcept {return r->name();}
Id reference_of(Record* r) noexcept {return r->ref;}
struct RefHash {
    std::size_t operator()(Id id) const noexcept {
        // Consecutive MFT ordinals must not form one long linear-probe cluster.
        id=(id^(id>>30))*0xbf58476d1ce4e5b9ULL;
        id=(id^(id>>27))*0x94d049bb133111ebULL;
        return id^(id>>31);
    }
};
struct Dir {
    Record* self;
    PointerTable<Record,std::string_view,name_of> children;
    // Child count, then bulk offset. Reused by verify_tree after the workers join.
    std::size_t scratch = 0;
};
struct State {
    std::array<detail::RecordPool,BinaryStore::lanes> pools;
    std::string key_scratch;
    Record root;
    Checkpoint checkpoint{};
    RefIndex<Record,reference_of,RefHash> refs;
    // Only the single writer adds/removes directories. Child-link workers
    // read stable map nodes and allocate their own independent child slots.
    std::pmr::unsynchronized_pool_resource directory_nodes;
    std::pmr::unordered_map<Id,Dir> dirs{{{0, {&root, {}}}},&directory_nodes};
    Blocks<NameSlot,Less> names{Less{}};
    Id generation = 0, next = 1, bytes = 0;

    Record* allocate(const Row& row, bool defer=false) {
        check(!row.name.empty() && row.name.size() <= 32767, "Invalid name length");
        fold_record(row.name, key_scratch);
        auto* rec = Record::create(pools[0], row.id, row.size, row.mtime, row.ref, row.directory,
                                   row.name, key_scratch, defer ? 0 : trigram_mask(key_scratch));
        if (rec->directory)
            check(dirs.emplace(row.id, Dir{rec,{}}).second, "Duplicate folder ID");
        next = std::max(next, row.id + 1);
        bytes += rec->bytes();
        return rec;
    }
    void link_child(Record* r, Id parent) {
        auto& d = dirs.at(parent);
        r->parent = d.self;
        check(d.children.insert(r,true), "Duplicate directory entry");
    }
    void link(Record* r, Id parent) {
        link_child(r,parent);
        if (r->ref) refs.insert(r);
    }
    // Stream database rows directly into the record pool. Only pointers and
    // parent IDs survive until the directory graph can be linked.
    template<class Read> void assemble(std::size_t count, Read read) {
        std::vector<NameSlot> items;
        std::vector<Id> parents;
        items.reserve(count);
        parents.reserve(count);
        std::size_t referenced=0;
        read([&](const Row& row) {
            items.emplace_back(allocate(row,true),true);
            parents.push_back(row.parent);
            referenced+=row.ref!=0;
        });
        // The unpublished pool is now stable. One job owns all directory
        // edges, another owns the reference table. Remaining jobs write
        // only their own range of masks. No worker allocates from the pool.
        auto ranges=items.size()>=16384 ? 4u : 1u;
        std::atomic<unsigned> next_job{0};
        auto job=[&] {
            auto k=next_job.fetch_add(1,std::memory_order_relaxed);
            if (!k) {
                for (auto parent:parents) ++dirs.at(parent).scratch;
                for (auto& [id,d]:dirs) d.children.reserve(d.scratch+d.scratch/64);
                for (std::size_t i=0;i<items.size();++i) link_child(items[i].record,parents[i]);
            } else if (k==1) {
                // Growth headroom prevents the first live insert from
                // doubling an exactly full, million-entry reference table.
                refs.reserve(referenced+referenced/64);
                for (auto& slot:items) if (slot->ref) refs.insert(slot.record);
            } else {
                auto end=items.size()*(k-1)/ranges;
                for (auto i=items.size()*(k-2)/ranges;i<end;++i) {
                    auto& slot=items[i];
                    auto key=slot->key();
                    slot->mask=trigram_mask(key);
                    slot.signature=quad_mask(key);
                }
            }
        };
        if (ranges==1) { job(); job(); job(); }
        else parallel(2+ranges,job);
        std::vector<Id>().swap(parents);

        verify_tree();
        auto n=items.size();
        names.build(std::move(items));
        check(names.size()==n,"Duplicate name index key");
    }
    void verify_tree() {
        // Each entry has one checked parent. Checking directory chains suffices
        // to prove reachability, without looking up every filename a second time.
        for (auto& [id,d]:dirs) d.scratch=0;
        dirs.at(0).scratch=2;
        for (auto& [id,d] : dirs) {
            if (d.scratch==2) continue;
            auto* cur=&d;
            while (!cur->scratch) {
                cur->scratch=1;
                cur=&dirs.at(cur->self->parent->id());
            }
            check(cur->scratch==2,"Directory cycle");
            cur=&d;
            while (cur->scratch==1) {
                cur->scratch=2;
                cur=&dirs.at(cur->self->parent->id());
            }
        }
    }
    void build(const std::vector<Row>& rows) {
        assemble(rows.size(),[&](auto accept) {for (auto& row : rows) accept(row);});
    }
    void restore_index(BinaryStore& db,Startup& times) {
        const auto started=tick_us();
        auto count=db.reserve_count();
        std::vector<NameSlot> items(count);
        // Only parent IDs are needed while records are being decoded. Reuse
        // each record's immutable FRN instead of keeping a second copy.
        auto edges=std::make_unique_for_overwrite<Id[]>(count);
        struct alignas(64) Lane {
            std::string scratch;
            Id bytes=0, next=1, max_parent=0;
            std::size_t referenced=0, rows=0;
            std::vector<Record*> folders;
        };
        std::array<Lane,BinaryStore::lanes> lanes;
        db.load_indexed([&](unsigned k,std::size_t i,const Row& row) {
            auto& lane=lanes[k];
            fold_record(row.name,lane.scratch);
            auto* r=Record::create(pools[k],row.id,row.size,row.mtime,row.ref,row.directory,
                                  row.name,lane.scratch,trigram_mask(lane.scratch));
            if (row.directory) {
                lane.folders.push_back(r);
                if (row.id<=count) lane.max_parent=std::max(lane.max_parent,row.id);
            }
            lane.next=std::max(lane.next,row.id+1);
            lane.bytes+=r->bytes();
            lane.referenced+=row.ref!=0;
            ++lane.rows;
            items.at(i)=NameSlot(r);
            edges[i]=row.parent;
        });
        std::size_t referenced=0, live=0, folders=1;
        Id max_id=0;
        for (auto& lane:lanes) {
            folders+=lane.folders.size();
            max_id=std::max(max_id,lane.max_parent);
        }
        dirs.reserve(folders);
        // Local IDs are usually dense. Never allocate a table based on an
        // untrusted high ID: look up sparse parents via the regular map.
        std::vector<Dir*> parents(max_id+1);
        parents[0]=&dirs.at(0);
        std::array<std::vector<Dir*>,4> sparse;
        // Keep neighbouring IDs on one worker to avoid false sharing when
        // adjacent directories have their counts and hash slots written.
        constexpr unsigned group=16;
        const unsigned stripes=count>=16384 ? 4 : 1;
        auto owner=[&](Id id){return (id/group)&(stripes-1);};
        for (auto& lane:lanes) {
            for (auto* r:lane.folders) {
                auto [it,ok]=dirs.emplace(r->id(),Dir{r,{}});
                check(ok,"Duplicate folder ID");
                if (r->id()<parents.size()) parents[r->id()]=&it->second;
                else sparse[owner(r->id())].push_back(&it->second);
            }
            bytes+=lane.bytes;
            next=std::max(next,lane.next);
            referenced+=lane.referenced;
            live+=lane.rows;
        }
        if (live!=count) {
            // Remove skipped IDs and any unused space reserved for edits.
            std::size_t n=0;
            for (std::size_t i=0;i<count;++i) if (items[i].record) {
                items[n]=items[i]; edges[n]=edges[i]; ++n;
            }
            check(n==live,"Invalid restored index length");
            items.resize(live);
        }
        const auto decoded=tick_us();
        times.decode_us=decoded-started;
        // Each directory has exactly one owner. Other tasks read only the
        // immutable fields and do not touch the parent pointer being wired.
        auto parent_of=[&](Id id)->Dir& {
            if (id>=parents.size()) return dirs.at(id);
            check(parents[id],"Missing parent");
            return *parents[id];
        };
        std::array<Id,4> child_times{};
        bool ordered=false;
        std::atomic<unsigned> jobs{0};
        auto job=[&] {
            const unsigned k=jobs.fetch_add(1,std::memory_order_relaxed);
            auto begin=tick_us();
            if (k==0) {
                refs.reserve(referenced+referenced/64);
                for (std::size_t i=0;i<live;++i) {
                    if (i+32<live) refs.prefetch(items[i+32]->ref);
                    if (items[i]->ref) refs.insert(items[i].record);
                }
                times.ref_us=tick_us()-begin;
            } else if (k==1) {
                ordered=names.try_restore(items);
                times.blocks_us=tick_us()-begin;
            } else {
                auto own=[&](Id p){return owner(p)==k-2;};
                for (std::size_t i=0;i<live;++i)
                    if (auto p=edges[i];own(p)) ++parent_of(p).scratch;
                std::size_t total=0;
                auto prepare=[&](Dir& d) {
                    d.children.reserve(d.scratch+d.scratch/64);
                    d.scratch=total;
                    total+=d.children.slots_count();
                };
                for (std::size_t i=group*(k-2);i<parents.size();i+=group*stripes) {
                    auto end=std::min(i+group,parents.size());
                    for (auto j=i;j<end;++j) if (parents[j]) prepare(*parents[j]);
                }
                for (auto* dir:sparse[k-2]) prepare(*dir);
                std::vector<unsigned char> tags(total);
                for (std::size_t i=0;i<live;++i) {
                    auto p=edges[i];
                    if (!own(p)) continue;
                    auto& d=parent_of(p);
                    auto* r=items[i].record;
                    r->parent=d.self;
                    check(d.children.bulk_insert(r,tags.data()+d.scratch),"Duplicate directory entry");
                }
                child_times[k-2]=tick_us()-begin;
            }
        };
        if (stripes==1) {job();job();job();}
        else parallel(2+stripes,job);
        times.child_us=*std::max_element(child_times.begin(),child_times.end());
        verify_tree();
        auto linked=tick_us();
        times.link_us=linked-decoded;
        if (!ordered) names.build(std::move(items));
        check(names.size()==live,"Duplicate restored key");
        times.order_us=tick_us()-linked;
    }
    void snapshot(const BinaryStore::Emit& emit) const {
        Row row{};
        for (std::size_t i=0;i<names.block_count();++i) {
            for (auto r:names.block(i)) {
                row.id=r->id();
                row.parent=r->parent->id();
                row.name.assign(r->name());
                row.directory=r->directory;
                row.size=r->size();
                row.mtime=r->mtime;
                row.ref=r->ref;
                emit(row);
            }
        }
    }
    void validate() const {
        names.validate();
        std::vector<Id> stack{0};
        Id seen = 0, sum = 0;
        while (!stack.empty()) {
            auto& d = dirs.at(stack.back());
            stack.pop_back();
            d.children.each([&](Record* r){
                check(r->parent == d.self && d.children.find(r->name())==r, "Invalid parent link");
                if (r->directory) stack.push_back(r->id());
                check(++seen <= names.size(), "Directory cycle");
                sum += r->bytes();
                if (r->ref) {
                    unsigned times=0;
                    refs.matches(r->ref,[&](Record* p){times+=p==r;});
                    check(times==1,"Broken file reference");
                }
            });
        }
        check(seen == names.size() && sum == bytes, "Disconnected records or cycle");
        for (std::size_t i=0; i<names.block_count(); ++i)
            for (auto r : names.block(i))
                check(dirs.at(r->parent->id()).children.find(r->name()) == r.record, "Dangling index");
    }
    void remove(Record* rec) {
        check(names.erase(rec), "Missing record in name index");
        auto& d = dirs.at(rec->parent->id());
        check(d.children.erase(rec), "Missing child");
        if (rec->directory) {
            check(dirs.at(rec->id()).children.empty(), "Nonempty directory");
            dirs.erase(rec->id());
        }
        if (rec->ref) check(refs.erase(rec),"Missing file reference");
        auto n = rec->bytes();
        bytes -= n;
        std::destroy_at(rec);
        pools[0].recycle(rec,n);
    }
};

// Walk a directory at most once per batch. New and renamed folders need full
// descent even when no child notifications were delivered.
struct Plan {
    const State& s;
    FileSystemBackend& backend;
    char sep;
    bool bulk=false;
    BinaryStore::Emit stream;
    Id next;
    Update counts;
    std::vector<Row> rows;
    std::vector<Record*> targets, victims;
    std::vector<Id> removed;
    std::unordered_set<std::string> branches, descend;
    struct Work {
        std::string rel;
        Id id;
        bool full;
        Id ref=0;
    };
    Id audit_root=0;
    std::function<void(const Work&,const EntrySink&)> audit_read;
    std::deque<Work> queue;
    Plan(const State& state, FileSystemBackend& fs) : s(state), backend(fs), sep(fs.separator()), next(s.next) {}

    void drop(Record* r) {
        auto start = victims.size();
        victims.push_back(r);
        for (auto i=start; i<victims.size(); ++i) {
            auto node = victims[i];
            if (node->directory)
                s.dirs.at(node->id()).children.each([&](Record* child){victims.push_back(child);});
        }
        std::reverse(victims.begin() + start, victims.end());
        for (auto i=start; i<victims.size(); ++i) removed.push_back(victims[i]->id());
        counts.removed = victims.size();
    }

    void change(Row row, Record* prev) {
        if (prev && row.size==prev->size() && row.mtime==prev->mtime) return;
        if (prev) ++counts.modified;
        else ++counts.added;
        if (stream) stream(row);
        else rows.push_back(std::move(row));
        if (!bulk) targets.push_back(prev);
    }

    // Check all names against the same immutable generation before building
    // any rows or victims. A failed probe cannot leak a partial plan into scan.
    enum class Resolution { applied, branches, tree };
    Resolution direct(const Batch& batch) {
        struct Checked { Record* old; Id parent; Probe result; };
        std::vector<Checked> checked;
        checked.reserve(batch.points.size());
        std::unordered_map<Record*,Id> stamps;
        for (const auto& p:batch.points) {
            Id parent=0;
            if (p.parent_ref!=batch.checkpoint.root_ref) {
                Record* dir=nullptr;
                unsigned aliases=0;
                s.refs.matches(p.parent_ref,[&](Record* r){dir=r; ++aliases;});
                if (aliases!=1 || !dir->directory) return Resolution::tree;
                parent=dir->id();
            }
            const auto& d=s.dirs.at(parent);
            auto* old=d.children.find(p.name);
            if (old && (old->directory || old->ref!=p.ref)) return Resolution::branches;
            checked.push_back({old,parent,{}});
        }
        // All parent identities are checked first. Only the native path opts
        // in. Join every independent read before deciding to publish or scan.
        auto probe=[&](std::size_t i) {
            const auto& p=batch.points[i];
            checked[i].result=backend.probe(p.parent,p.parent_ref,p.name);
        };
        if (checked.size()>=16 && backend.parallel_probes()) {
            std::atomic<std::size_t> cursor{};
            parallel(std::min<std::size_t>(6,checked.size()/4),[&]{
                for (;;) {
                    auto i=cursor.fetch_add(1,std::memory_order_relaxed);
                    if (i>=checked.size()) break;
                    probe(i);
                }
            });
        } else {
            for (std::size_t i=0;i<checked.size();++i) probe(i);
        }
        for (std::size_t i=0;i<checked.size();++i) {
            const auto& p=batch.points[i];
            const auto& hit=checked[i].result;
            const auto& d=s.dirs.at(checked[i].parent);
            if (hit.state==ProbeState::multiple_links) return Resolution::tree;
            if (p.present) {
                const auto& e=hit.entry;
                if (hit.state!=ProbeState::present || e.directory || e.ref!=p.ref || e.name!=p.name)
                    return Resolution::branches;
            } else if (hit.state!=ProbeState::missing) {
                return Resolution::branches;
            }
            auto [where,first]=stamps.emplace(d.self,hit.parent_mtime);
            if (!first && where->second!=hit.parent_mtime) return Resolution::branches;
        }
        for (auto& [old,parent,hit]:checked) {
            if (hit.state==ProbeState::missing) {
                if (old) drop(old);
                continue;
            }
            auto& e=hit.entry;
            change({old ? old->id() : next++,parent,e.size,e.mtime,false,std::move(e.name),e.ref},old);
        }
        for (const auto& [dir,stamp]:stamps)
            if (dir->parent && dir->mtime!=stamp)
                change({dir->id(),dir->parent->id(),dir->size(),stamp,true,
                        std::string(dir->name()),dir->ref},dir);
        counts.direct=checked.size();
        return Resolution::applied;
    }
    bool replay(const Batch& batch, bool defer_tree=false) {
        counts.reason=batch.reason;
        counts.avoided_scan=batch.avoided_scan;
        if (!batch.points.empty()) {
            const auto result=direct(batch);
            if (result==Resolution::applied) return true;
            counts.reason="probe_fallback";
            if (result==Resolution::tree) {
                counts.reason="probe_tree";
                if (defer_tree) {
                    std::unordered_set<std::string> parents;
                    for (const auto& p:batch.points) {
                        parents.insert(p.parent);
                        if (parents.size()>64) return false;
                    }
                    std::vector<Change> hints;
                    for (const auto& parent:parents) hints.emplace_back(parent,EventKind::list_directory);
                    run(false,hints);
                    return false;
                }
                run(true,{});
                return true;
            }
        }
        if (defer_tree && std::any_of(batch.events.begin(),batch.events.end(),[](const Change& c){
            return c.kind==EventKind::rescan || c.kind==EventKind::overflow;
        })) {
            // A failed identity check only invalidates the coverage guarantee.
            // Independently verified parents still give useful online updates.
            std::vector<Change> local;
            for (const auto& e:batch.events)
                if (e.kind==EventKind::list_directory) local.push_back(e);
            if (!local.empty()) run(false,local);
            return false;
        }
        run(false,batch.events);
        return true;
    }

    void scan(const Work& work) {
        ++counts.scanned;
        auto existing = s.dirs.find(work.id);
        const Dir* old = existing == s.dirs.end() ? nullptr : &existing->second;
        std::unordered_set<Record*> kept;
        if (old) kept.reserve(old->children.size());
        std::unordered_set<std::string> added;
        auto visit=[&](Entry e) {
            if (audit_root) check(e.ref!=0,"Missing NTFS audit identity");
            auto& name=e.name;
            check(!name.empty() && name!="." && name!=".." && name.find(sep)==std::string::npos &&
                  name.find('\0')==std::string::npos, "Invalid directory entry");
            Record* prev = nullptr;
            if (old) {
                auto it = old->children.find(name);
                if (it) {
                    if (it->directory == e.directory && it->ref == e.ref) {
                        prev = it;
                        check(kept.insert(prev).second && !added.contains(name), "Duplicate scan result");
                    } else {
                        check(!kept.contains(it), "Conflicting directory entries");
                    }
                }
            }
            if (!prev && !bulk) check(added.insert(name).second,"Duplicate name in listing");
            Id id = prev ? prev->id() : next++;
            if (e.directory) {
                auto rel = work.rel.empty() ? name : work.rel + sep + name;
                bool full = work.full || !prev || descend.contains(rel);
                if (full || branches.contains(rel)) queue.push_back({std::move(rel),id,full,e.ref});
            }
            change({id,work.id,e.size,e.mtime,e.directory,std::move(name),e.ref},prev);
        };
        if (audit_root) audit_read(work,visit);
        else backend.list(work.rel,visit);
        if (old)
            old->children.each([&](Record* rec){ if (!kept.contains(rec)) drop(rec); });
    }
    void run(bool full, std::span<const Change> changes) {
        for (auto& ch : changes) {
            if (ch.kind==EventKind::rescan || ch.kind==EventKind::overflow) full=true;
            auto name = ch.relative;
            if (ch.kind==EventKind::list_directory && !name.empty()) branches.insert(name);
            if (ch.kind==EventKind::created || ch.kind==EventKind::rename_new) descend.insert(name);
            // Follow ancestors too, so a missing or renamed parent cannot leave
            // old descendants reachable. No input path is used to open a file.
            for (;;) {
                auto slash = name.rfind(sep);
                if (slash == std::string::npos) break;
                name.resize(slash);
                if (!branches.insert(name).second) break;
            }
        }
        counts.full_scan=full;
        queue.push_back({"",0,full,audit_root});
        while (!queue.empty()) {
            auto work = std::move(queue.front());
            queue.pop_front();
            scan(work);
        }
    }
    void publish(State& state) const {
        for (auto* r : victims) state.remove(r);
        for (std::size_t i=0; i<rows.size(); ++i) {
            auto& row = rows[i];
            if (auto* r = targets[i]) {
                if (r->try_resize(row.size)) {
                    r->mtime = row.mtime;
                    continue;
                }
                // Only a file can outgrow its allocation. Keep its ID and
                // replace the entry under the same generation write lock.
                state.remove(r);
            }
            auto rec = state.allocate(row);
            state.link(rec, row.parent);
            check(state.names.insert(rec), "Duplicate index record");
        }
    }
};

void materialize(std::string& path, const std::string& root, const Record* rec, char sep) {
    if (!rec->parent) { path = root; return; }
    std::size_t length = root.size();
    for (auto r=rec; r->parent; r=r->parent) length += 1 + r->length;
    if (root.back() == sep) --length;
    path.assign(root);
    path.resize(length);
    for (auto r=rec; r->parent; r=r->parent) {
        length -= r->length;
        std::memcpy(path.data()+length, r->name().data(), r->length);
        path[--length] = sep;
    }
}

void check_stop(const std::stop_token& stop) {
    if (stop.stop_requested()) throw SearchCancelled{};
}

// Each mask addresses one name block. end is the exclusive result rank after
// this block, so a random page can binary-search even very sparse matches.
struct MatchBlock {
    std::array<std::uint64_t,(decltype(State::names)::block_capacity+63)/64> bits{};
    std::size_t end=0;
};
struct EngineIdentity {};

#ifdef OPEN_SEARCH_AVX2
// Read only the signatures of each group of four sorted entries. Rejecting
// a whole group never dereferences its records. The scalar match remains
// authoritative for every candidate, including wildcard and Unicode terms.
__attribute__((target("avx2")))
std::uint64_t candidates64(const NameSlot* slots,std::uint64_t required) {
    static_assert(sizeof(NameSlot)==16 && offsetof(NameSlot,signature)==8);
    const auto mask=_mm256_set1_epi64x(std::bit_cast<long long>(required));
    std::uint64_t bits=0;
    for (int i=0;i<64;i+=4) {
        auto a=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(slots+i));
        auto b=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(slots+i+2));
        auto sig=_mm256_permute4x64_epi64(_mm256_unpackhi_epi64(a,b),_MM_SHUFFLE(3,1,2,0));
        auto hit=_mm256_cmpeq_epi64(_mm256_and_si256(sig,mask),mask);
        bits|=std::uint64_t(_mm256_movemask_pd(_mm256_castsi256_pd(hit)))<<i;
    }
    return bits;
}
#endif

// A query's owner keeps the shared generation lock through the join. Workers
// only read records and accumulate per-range results. The caller merges ranges
// in index order, independent of completion order.
struct Scan {
    static constexpr std::size_t max_parts = 6;
    struct alignas(64) Part {
        Id count = 0;
        std::vector<const Record*> hits;
        std::exception_ptr failure;
    };
    const State& state;
    const std::string& root;
    const Query& q;
    char sep;
    std::size_t limit;
    std::size_t parts = 1;
    std::atomic<std::size_t> next{0};
    std::array<Part,max_parts> results{};
    const DirectoryFilter* visible = nullptr;

    template<bool paged, bool vector_filter=false>
    void work(std::span<MatchBlock> matches, const std::stop_token& stop) noexcept {
        auto k = next.fetch_add(1, std::memory_order_relaxed);
        auto& part = results[k];
        try {
            std::string path;
            Query::Workspace scratch;
            std::unordered_map<const Record*,bool> access;
            const auto blocks = state.names.block_count();
            const auto end = blocks*(k+1)/parts;
            for (std::size_t i=blocks*k/parts; i<end; ++i) {
                auto row=state.names.block(i);
#ifdef OPEN_SEARCH_AVX2
                std::uint64_t keep=0;
                const std::size_t vector_end=vector_filter ? row.size()/64*64 : 0;
#endif
                for (std::size_t j=0; j<row.size(); ++j) {
                    if constexpr (paged)
                        if ((j&63)==0 && stop.stop_requested()) return;
#ifdef OPEN_SEARCH_AVX2
                    if (j<vector_end) {
                        if ((j&63)==0) keep=candidates64(row.data()+j,q.required_quads());
                        if (!keep) { j|=63; continue; }
                        j=(j&~std::size_t{63})+std::countr_zero(keep);
                        keep&=keep-1;
                    }
#endif
                    auto r=row[j];
                    if (!q.candidate_block_entry(r.signature) || !q.candidate(r->mask)) continue;
                    if (!q.matches_name(r->key(),r->directory,r->size(),r->name(),scratch)) continue;
                    if (q.needs_path()) {
                        materialize(path,root,r,sep);
                        if (!q.matches_path(path,r->directory)) continue;
                    }
                    if constexpr (paged) {
                        if (visible) {
                            auto [it, added] = access.try_emplace(r->parent, false);
                            if (added) {
                                materialize(path,root,r->parent,sep);
                                it->second = (*visible)(path);
                            }
                            if (!it->second) continue;
                        }
                    }
                    if constexpr (paged) {
                        matches[i].bits[j/64] |= std::uint64_t{1} << (j%64);
                        ++matches[i].end;
                    } else if (part.count++ < limit) part.hits.push_back(r);
                }
            }
        } catch (...) {
            part.failure = std::current_exception();
        }
    }
    template<bool paged>
    Id collect(std::span<MatchBlock> matches, const std::stop_token& stop) {
        if (state.names.size() >= 16384) {
            static const std::size_t cpus = std::max(1u,std::thread::hardware_concurrency());
            parts = std::min({max_parts,cpus,state.names.size()/8192});
        }
        parallel(parts,[&]{
#ifdef OPEN_SEARCH_AVX2
            static const bool avx2=__builtin_cpu_supports("avx2");
            if (avx2 && std::popcount(q.required_quads())>=3)
                return work<paged,true>(matches,stop);
#endif
            work<paged>(matches,stop);
        });
        if constexpr (paged) check_stop(stop);
        Id total=0;
        for (std::size_t i=0; i<parts; ++i) {
            if (results[i].failure) std::rethrow_exception(results[i].failure);
            total += results[i].count;
        }
        if constexpr (paged) {
            for (auto& block : matches) {
                total += block.end;
                block.end = total;
            }
        }
        return total;
    }
    Result run() {
        Result result;
        result.generation = state.generation;
        result.total = collect<false>({},{});
        result.paths.reserve(std::min<std::size_t>(limit,result.total));
        for (std::size_t i=0; i<parts && result.paths.size()<limit; ++i) {
            for (auto* r : results[i].hits) {
                materialize(result.paths.emplace_back(),root,r,sep);
                if (result.paths.size()==limit) break;
            }
        }
        return result;
    }
};
} // namespace

struct SearchSession::Data {
    std::shared_ptr<const EngineIdentity> owner;
    Id generation=0, total=0;
    std::vector<MatchBlock> matches;
};
SearchSession::SearchSession(std::shared_ptr<const Data> snapshot) : data(std::move(snapshot)) {}
Id SearchSession::generation() const noexcept {return data ? data->generation : 0;}
Id SearchSession::total() const noexcept {return data ? data->total : 0;}

struct Engine::Impl {
    const std::shared_ptr<const EngineIdentity> identity=std::make_shared<EngineIdentity>();
    std::unique_ptr<FileSystemBackend> backend;
    std::string root;
    char sep;
    std::unique_ptr<Store> sqlite;
    std::unique_ptr<BinaryStore> binary;
    Startup startup{};
    CommitTiming last_commit{};
    std::mutex writer;
    mutable std::shared_timed_mutex view;
    std::unique_ptr<State> current;
    // Advances over irrelevant volume traffic without writing our own WAL
    // on every poll. A restart safely replays from the durable checkpoint.
    Checkpoint rolling{};
    // A lost notification cannot be acknowledged by an idle journal poll
    // after a failed scan or a watcher reconnect.
    bool pending_rescan=false;
    // While verifying a lost namespace event, rolling serves the live reader
    // only. No durable transaction may claim coverage of the skipped range.
    // A zero NTFS checkpoint already means "must rebuild" to all OSB readers.
    bool auditing=false;
    Id audit_epoch=0, request=0;
    std::string audit_reason;
    Impl(const std::filesystem::path& db, std::unique_ptr<FileSystemBackend> fs) :
        backend(std::move(fs)), root(backend ? backend->root() : ""),
        sep(backend ? backend->separator() : '/') {
        const auto started=tick_us();
        auto path=backend ? backend->store_path(db) : database_path(db,root);
        auto ext=std::filesystem::path(std::u8string(path.begin(),path.end())).extension().u8string();
        for (auto& c:ext) if (c>='A' && c<='Z') c+=32;
        if (ext==u8".osb") binary=std::make_unique<BinaryStore>(path);
        else sqlite=std::make_unique<Store>(path);
        auto m = binary ? binary->meta() : sqlite->meta();
        if (!backend) {
            check(m.generation != 0, "No committed index");
            root = m.root;
            sep = root.starts_with('/') ? '/' : '\\';
        }
        check(!m.generation || m.root == root, "Database belongs to another root");
        startup.inspect_us=tick_us()-started;
        startup.mapped=binary && binary->mapped();
        current = restore(&startup);
        rolling = current->checkpoint;
    }
    std::unique_ptr<State> restore(Startup* times=nullptr) {
        auto state = std::make_unique<State>();
        auto meta = binary ? binary->meta() : sqlite->meta();
        state->generation = meta.generation;
        state->checkpoint = meta.checkpoint;
        Startup scratch{};
        if (binary) state->restore_index(*binary,times?*times:scratch);
        else state->assemble(0,[&](auto accept) {sqlite->load(accept);});
        return state;
    }
    const State& read() const {
        check(bool(current), "Reopen database after failed in-memory publication");
        return *current;
    }
    auto lock_query(const std::stop_token& stop) const {
        std::shared_lock lock(view,std::defer_lock);
        if (!stop.stop_possible()) lock.lock();
        else {
            while (!lock.try_lock_for(std::chrono::milliseconds(2))) check_stop(stop);
            check_stop(stop);
        }
        return lock;
    }
    auto lock_session(const SearchSession& session, const std::stop_token& stop) const {
        check_stop(stop);
        if (!session.data || session.data->owner!=identity) throw StaleSearch{};
        auto lock=lock_query(stop);
        if (session.generation()!=read().generation) throw StaleSearch{};
        return lock;
    }
    Lookup lookup(const State& s) const {
        return [this,&s](Id ref) {
            std::vector<std::string> result;
            s.refs.matches(ref,[&](Record* rec) {
                auto& path=result.emplace_back();
                materialize(path,root,rec,sep);
                path.erase(0,root.size()+(root.back()!=sep));
            });
            return result;
        };
    }
    Update rebuild(const State& prev, Batch batch) {
        // Build and catch up entirely outside the published generation.
        State empty;
        Plan plan(empty,*backend);
        plan.bulk=true;
        auto fresh=std::make_unique<State>();
        if (binary) {
            // The ordered snapshot is written from the completed State.
            // Drop each transient filename as soon as it enters the pool.
            fresh->assemble(0,[&](auto accept) {
                plan.stream=accept;
                plan.run(true,{});
                plan.stream={};
            });
        } else {
            plan.run(true,{});
            fresh->build(plan.rows);
        }
        auto& u=plan.counts;
        u.mode="rebuild";
        u.reason=batch.reason;
        u.enumerated=batch.enumerated;
        u.removed=prev.names.size();
        auto cp=batch.checkpoint;
        backend->verify(cp);
        if (batch.mode==SyncMode::rebuild && cp!=Checkpoint{}) {
            auto tail=backend->begin(cp,lookup(*fresh),false);
            check(tail.mode==SyncMode::replay,"Journal gap while building snapshot");
            u.journal_records=tail.journal_records;
            if (!tail.events.empty()) {
                Plan changes(*fresh,*backend);
                changes.replay(tail);
                changes.publish(*fresh);
                fresh->validate();
                u.scanned+=changes.counts.scanned;
                u.direct=changes.counts.direct;
                u.avoided_scan=changes.counts.avoided_scan;
                if (changes.counts.full_scan) u.reason=changes.counts.reason;
                u.added=fresh->names.size();
                if (sqlite) {
                    plan.rows.clear();
                    fresh->snapshot([&](const Row& row){plan.rows.push_back(row);});
                }
            }
            backend->verify(cp);
            cp=tail.checkpoint;
        }
        fresh->checkpoint=cp;
        fresh->generation=binary
            ? binary->replace(root,prev.generation,fresh->names.size(),
                              [&](auto& emit){fresh->snapshot(emit);},cp)
            : sqlite->replace(root,prev.generation,plan.rows,cp);
        rolling=cp;
        std::unique_lock lock(view);
        current.swap(fresh);
        last_commit={};
        return u;
    }
    Update reconcile(bool force, std::span<const Change> events, bool watching=false) {
        check(bool(backend), "Offline index");
        std::lock_guard serialize(writer);
        const auto& prev=read();
        if (!watching && auditing) pending_rescan=true;
        bool poll=false;
        for (const auto& event:events) {
            if (event.kind==EventKind::overflow || event.kind==EventKind::rescan)
                pending_rescan=true;
            if (event.kind==EventKind::poll) poll=true;
        }
        auto start=tick_us();
        auto batch=backend->begin(rolling,lookup(prev),force);
        auto begun=tick_us();
        if (!prev.generation || batch.mode==SyncMode::rebuild || force) {
            auto result=rebuild(prev,std::move(batch));
            auditing=false;
            ++audit_epoch;
            pending_rescan=false;
            return result;
        }
        bool replay=batch.mode==SyncMode::replay;
        if (replay) {
            if (pending_rescan) {
                batch.events={{"",EventKind::rescan}};
                batch.points.clear();
                batch.reason="notification_rescan";
                batch.avoided_scan.clear();
            }
            events=batch.events;
        } else if (pending_rescan || poll) {
            events={};
        }
        Plan plan(prev,*backend);
        bool defer=false;
        if (!replay) plan.run(events.empty(),events);
        else if (!events.empty())
            defer=!plan.replay(batch,watching && backend->supports_audit() && rolling.root_ref);
        plan.counts.mode=defer ? "pending" : replay ? "replay" : (events.empty() ? "reconcile" : "incremental");
        plan.counts.journal_records=batch.journal_records;
        const bool repair=defer || (watching && auditing);
        const auto cp=repair ? Checkpoint{} : batch.checkpoint;
        auto scanned=tick_us();
        if (!replay || batch.checkpoint!=rolling || !events.empty()) backend->verify(replay ? rolling : cp);
        if (defer) audit_reason=plan.counts.reason;
        if (!plan.rows.empty() || !plan.removed.empty() ||
            (prev.checkpoint!=cp && (!replay || !events.empty()))) {
            commit(plan,cp,start,begun,scanned,events.size());
        }
        if (defer) ++request;
        if (repair!=auditing) ++audit_epoch;
        auditing=repair;
        rolling=batch.checkpoint;
        pending_rescan=false;
        return plan.counts;
    }
    void commit(Plan& plan,Checkpoint cp,Id start,Id begun,Id scanned,Id event_count) {
            const auto& prev=read();
            auto verified=tick_us();
            if (binary && binary->needs_compaction()) {
                binary->replace(root,prev.generation,prev.names.size(),
                                [&](auto& emit){prev.snapshot(emit);},prev.checkpoint,true);
            }
            auto gen=binary ? binary->apply(prev.generation,plan.rows,plan.removed,cp)
                            : sqlite->apply(prev.generation,plan.rows,plan.removed,cp);
            auto committed=tick_us();
            std::unique_lock lock(view);
            try {
                plan.publish(*current);
                current->generation=gen;
                current->checkpoint=cp;
            } catch (...) {
                current.reset();
                current=restore();
            }
            auto end=tick_us();
            const auto io=binary ? binary->last_append() : bio::AppendTiming{};
            last_commit={gen,start,begun-start,scanned-begun,verified-scanned,committed-verified,
                         end-committed,end,event_count,plan.counts.scanned,plan.counts.added,
                         plan.counts.modified,plan.counts.removed,plan.counts.direct,
                         io.prepare_us,io.write_us,io.flush_us,io.reused};
    }

    // No directory I/O or retained Record* under the read lock. A concurrent
    // publication can at worst make us revisit a branch. Never publish rows
    // from the background walk directly: a rename might have overtaken it.
    bool equivalent(std::string_view rel,Id ref,const std::vector<Entry>& entries) const {
        std::shared_lock guard(view);
        const auto& state=read();
        const auto* dir=&state.dirs.at(0);
        while (!rel.empty()) {
            auto end=rel.find(sep);
            auto r=dir->children.find(rel.substr(0,end));
            if (!r || !r->directory) return false;
            dir=&state.dirs.at(r->id());
            if (end==rel.npos) break;
            rel.remove_prefix(end+1);
        }
        if ((dir->self->parent && dir->self->ref!=ref) || dir->children.size()!=entries.size()) return false;
        for (const auto& e:entries) {
            auto r=dir->children.find(e.name);
            if (!r || r->directory!=e.directory || r->ref!=e.ref ||
                r->mtime!=e.mtime || r->size()!=e.size) return false;
        }
        return true;
    }
    Update audit(std::stop_token stop) {
        Checkpoint first;
        Id epoch, ticket;
        std::string why;
        {
            std::lock_guard lock(writer);
            if (!auditing) return {};
            epoch=audit_epoch;
            ticket=request;
            first=rolling;
            why=audit_reason;
        }
        const auto start=tick_us();
        struct Directory {std::string path; Id ref;};
        std::vector<Directory> todo{{"",first.root_ref}};
        std::vector<Change> dirty;
        std::vector<Entry> entries;
        std::unordered_set<Id> visited;
        while (!todo.empty()) {
            check_stop(stop);
            auto [path,ref]=std::move(todo.back());
            todo.pop_back();
            if (!visited.insert(ref).second) {
                // A live directory can move across the frontier of the walk.
                // Revalidate both ancestry and descendants from the root.
                dirty.emplace_back(std::move(path),EventKind::rename_new);
                continue;
            }
            entries.clear();
            backend->audit_list(path,ref,[&](Entry e) {
                check_stop(stop);
                check(e.ref && !e.name.empty() && e.name!="." && e.name!=".." &&
                      e.name.find_first_of("\\/:")==e.name.npos && e.name.find('\0')==e.name.npos,
                      "Invalid volume audit entry");
                if (e.directory) todo.push_back({path.empty()?e.name:path+sep+e.name,e.ref});
                entries.emplace_back(std::move(e));
            });
            if (!equivalent(path,ref,entries))
                dirty.emplace_back(std::move(path),EventKind::list_directory);
        }
        std::unique_lock lock(writer);
        const auto begun=tick_us();
        // Even the verification reads for dirty branches run without the
        // writer. If publication raced the I/O, discard all borrowed pointers
        // before using any of them. Retry just the repair, never the full walk.
        struct Overtaken {};
        Id retried=0;
        std::optional<Plan> repair;
        for (;;) {
            if (!auditing || epoch!=audit_epoch) return {};
            check_stop(stop);
            backend->verify(first);
            auto& attempt=repair.emplace(read(),*backend);
            attempt.audit_root=first.root_ref;
            attempt.audit_read=[&,gen=read().generation](const Plan::Work& work,const EntrySink& emit) {
                check_stop(stop);
                lock.unlock();
                entries.clear();
                backend->audit_list(work.rel,work.ref,[&](Entry e) {
                    check_stop(stop);
                    entries.emplace_back(std::move(e));
                });
                lock.lock();
                if (epoch!=audit_epoch || gen!=read().generation) throw Overtaken{};
                for (auto& e:entries) {check_stop(stop); emit(std::move(e));}
            };
            try {
                if (!dirty.empty()) attempt.run(false,dirty);
                break;
            } catch (const Overtaken&) {
                retried+=attempt.counts.scanned;
                repair.reset();
            }
        }
        auto& plan=*repair;
        auto scanned=tick_us();
        check_stop(stop);
        backend->verify(first);
        // Another lost event may have happened behind our traversal. Keep
        // the recovery marker until a full pass covers the last such event.
        const bool again=ticket!=request;
        auto& result=plan.counts;
        result.mode=again?"audit_repeat":"audit";
        result.full_scan=true;
        result.scanned+=visited.size()+retried;
        result.reason=std::move(why);
        commit(plan,again ? Checkpoint{} : rolling,start,begun,scanned,dirty.size());
        if (!again) {auditing=false; ++audit_epoch;}
        return result;
    }
};

Engine::Engine(std::filesystem::path db, std::filesystem::path root, BackendKind kind) :
    Engine(std::move(db),root.empty() ? nullptr : open_backend(root,kind)) {}
Engine::Engine(std::filesystem::path db, std::unique_ptr<FileSystemBackend> backend) :
    p(std::make_unique<Impl>(db,std::move(backend))) {}
Engine::~Engine() = default;
const std::string& Engine::root() const { return p->root; }
std::unique_ptr<EventFeed> Engine::arm() const {
    check(bool(p->backend),"Offline index");
    return p->backend->arm();
}
Update Engine::sync(bool force) { return p->reconcile(force,{}); }
Update Engine::watch_update(std::span<const Change> events) {return p->reconcile(false,events,true);}
bool Engine::audit_pending() const {
    std::lock_guard lock(p->writer);
    return p->auditing;
}
Update Engine::audit(std::stop_token stop) {return p->audit(stop);}
Update Engine::refresh(std::span<const Change> events) {
    if (events.empty()) return {};
    // Preserve explicit overflow/rescan requests even on a journal backend
    // whose cursor is already current. Ordinary polls still follow begin().
    return p->reconcile(false,events);
}
Stats Engine::stats() const {
    std::shared_lock lock(p->view);
    const auto& s=p->read();
    return {s.generation,s.names.size(),s.dirs.size()-1,s.names.block_count(),s.bytes,s.checkpoint,
            p->backend ? std::string(p->backend->name()) : "offline",
            p->backend ? std::string(p->backend->fallback()) : "",p->binary ? "binary" : "sqlite",
            s.refs.slot_bytes(),s.refs.page_count(),p->startup,p->last_commit};
}
void Engine::validate() const {
    std::shared_lock lock(p->view);
    p->read().validate();
}
Result Engine::find(std::string_view expression, std::size_t limit) const {
    Query query(expression,p->sep);
    std::shared_lock lock(p->view);
    return Scan{p->read(),p->root,query,p->sep,limit}.run();
}
SearchSession Engine::search(std::string_view expression, std::stop_token stop,
                             const DirectoryFilter& visible) const {
    check_stop(stop);
    Query query(expression,p->sep);
    auto lock=p->lock_query(stop);
    const auto& state=p->read();
    auto data=std::make_shared<SearchSession::Data>();
    data->owner=p->identity;
    data->generation=state.generation;
    if (expression.empty() && !visible) {
        // The name index is already ordered. No scan or per-row session storage.
        data->total=state.names.size();
    } else {
        data->matches.resize(state.names.block_count());
        Scan scan{state,p->root,query,p->sep,0};
        if (visible) scan.visible=&visible;
        data->total=scan.collect<true>(data->matches,stop);
    }
    check_stop(stop);
    return SearchSession(std::move(data));
}

Result Engine::page(const SearchSession& session, std::size_t offset,
                    std::size_t limit, std::stop_token stop) const {
    auto lock=p->lock_session(session,stop);
    const auto& data=*session.data;
    const auto& state=p->read();
    Result result;
    result.generation=data.generation;
    result.total=data.total;
    if (offset>=data.total || limit==0) return result;
    const auto count=std::min(limit,std::size_t(data.total-offset));
    result.paths.reserve(count);
    result.info.reserve(count);
    auto append=[&](const Record* r) {
        if ((result.paths.size()&63)==0) check_stop(stop);
        materialize(result.paths.emplace_back(),p->root,r,p->sep);
        result.info.push_back({r->size(),bool(r->directory)});
    };
    const auto& blocks=data.matches;
    if (blocks.empty()) {
        for (std::size_t i=0;i<count;++i) append(state.names.at(offset+i));
    } else {
        auto first=blocks.begin();
        while (result.paths.size()<count) {
            auto hit=std::upper_bound(first,blocks.end(),offset,
                [](std::size_t pos,const MatchBlock& b){return pos<b.end;});
            auto skip=offset-(hit==blocks.begin() ? 0 : std::prev(hit)->end);
            const auto row=state.names.block(hit-blocks.begin());
            for (std::size_t i=0;i<hit->bits.size() && result.paths.size()<count;++i) {
                auto bits=hit->bits[i];
                const auto n=std::size_t(std::popcount(bits));
                if (skip>=n) {skip-=n; continue;}
                while (skip>0) {bits &= bits-1; --skip;}
                while (bits && result.paths.size()<count) {
                    append(row[i*64+std::countr_zero(bits)]);
                    bits &= bits-1;
                }
            }
            offset=hit->end;
            first=std::next(hit);
        }
    }
    check_stop(stop);
    return result;
}

std::optional<std::size_t> Engine::position(const SearchSession& session,
        std::string_view full_path, std::stop_token stop) const {
    auto lock=p->lock_session(session,stop);
    const auto& state=p->read();
    if (!session.total() || !full_path.starts_with(p->root)) return {};
    full_path.remove_prefix(p->root.size());
    if (p->root.back()!=p->sep) {
        if (!full_path.starts_with(p->sep)) return {};
        full_path.remove_prefix(1);
    }

    // Resolve exact child names under the generation lock. Never reopen files
    // or use case folding here: identical leaf names can have different IDs.
    Id parent=0;
    Record* item;
    for (;;) {
        check_stop(stop);
        const auto slash=full_path.find(p->sep);
        const auto name=full_path.substr(0,slash);
        if (name.empty()) return {};
        item=state.dirs.at(parent).children.find(name);
        if (!item) return {};
        if (slash==std::string_view::npos) break;
        if (!item->directory) return {};
        parent=item->id();
        full_path.remove_prefix(slash+1);
    }
    const auto pos=state.names.position(NameSlot(item,true));
    if (!pos) return {};
    const auto& blocks=session.data->matches;
    if (blocks.empty()) return pos->rank;

    // Invert page(): count earlier matches, excluding the selected bit itself.
    const auto& bits=blocks[pos->block].bits;
    const auto word=pos->slot/64;
    const auto bit=std::uint64_t{1}<<(pos->slot%64);
    if (!(bits[word]&bit)) return {};
    std::size_t rank=pos->block ? blocks[pos->block-1].end : 0;
    for (std::size_t i=0;i<word;++i) rank+=std::popcount(bits[i]);
    return rank+std::popcount(bits[word]&(bit-1));
}
} // namespace opens
