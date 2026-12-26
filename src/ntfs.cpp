// SPDX-License-Identifier: GPL-3.0-or-later
#include "ntfs.hpp"
#include "workers.hpp"
#include "store_validation.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace opens {
namespace {
constexpr unsigned directory = 0x10, reparse = 0x400;
constexpr unsigned create = 0x100, remove = 0x200, old_name = 0x1000,
                   new_name = 0x2000, hard_link = 0x10000, close_record = 0x80000000u;
std::string component(const std::string& parent, const std::string& name) {
    if (name.empty() || name=="." || name==".." || name.find_first_of("\\/:")!=std::string::npos ||
        name.find('\0')!=std::string::npos) throw std::runtime_error("Invalid NTFS component");
    return parent.empty() ? name : parent + "\\" + name;
}
std::string gap(Checkpoint saved, Journal now) {
    if (!saved.root_ref) return "no_checkpoint";
    if (saved.volume!=now.volume || saved.root_ref!=now.root_ref) return "identity_changed";
    if (saved.journal!=now.journal) return "journal_changed";
    if (saved.cursor<std::max(now.first,now.lowest)) return "journal_truncated";
    if (saved.cursor>now.next) return "journal_rewound";
    return {};
}

// Only completed pairs can have a trailing NEW|CLOSE in the next batch.
// This short-lived hint is dispensable: loss or a cursor mismatch means scan.
struct RenameTarget { Id parent; std::string path; };
using CompletedMoves=std::unordered_map<Id,RenameTarget>;

// A journal record is a hint, not proof of a live file or its size. Build an
// optional list of final names while retaining the conservative scan plan.
// A move can span read buffers, but never carry a half-pair across a commit.
class Replay {
    Batch& batch;
    const Lookup& lookup;
    Id root;
    const CompletedMoves& previous;
    bool full=false, scoped=false;
    std::unordered_set<std::string> touched;
    std::unordered_map<std::string,std::size_t> names;
    struct Track { std::string path; bool moving=false; Id paired_parent=0; };
    std::unordered_map<Id,Track> files;

    void add(const std::string& path,EventKind kind) {
        const bool descend=kind==EventKind::created || kind==EventKind::rename_new;
        if (touched.insert((descend ? "+" : "-")+path).second)
            batch.events.emplace_back(path,kind);
        if (touched.size()>65536) rescan("event_limit");
    }
    void scope(const char* why) {
        scoped=true;
        if (batch.reason.empty()) batch.reason=why;
    }
public:
    Replay(Batch& b,const Lookup& index,Id root_ref,const CompletedMoves& prior)
        : batch(b),lookup(index),root(root_ref),previous(prior) {}
    void rescan(const char* why) {
        if (!full) batch.reason=why;
        full=true;
    }
    void accept(const UsnEntry& e) {
        ++batch.journal_records;
        if (full) return;
        // Documented V2 data/named data, metadata, namespace and close flags.
        constexpr unsigned known=0x80ffff77u;
        if (!e.ref || !e.parent || !e.reason || (e.reason & ~known) ||
            !validation::valid_utf8(e.name) || e.name=="." || e.name==".." ||
            e.name.find_first_of("\\/:")!=std::string::npos)
            return rescan("unknown_record");
        if (e.reason & hard_link) return rescan("hard_link");
        const bool from=e.reason & old_name, to=e.reason & new_name;
        const bool changed_name=from || to;
        auto parents=e.parent==root ? std::vector<std::string>{""} : lookup(e.parent);
        auto old=lookup(e.ref);
        if (e.ref==root || parents.size()>1) return rescan("ambiguous_parent");
        if (parents.empty() && old.empty() && !files.contains(e.ref)) return;
        if (from && to) return rescan("ambiguous_rename");
        if (old.size()>1 || parents.empty()) {
            if (changed_name || files.contains(e.ref)) return rescan("ambiguous_move");
            scope("alias");
        }
        for (auto& path:old) add(path,EventKind::modified);
        if (parents.empty()) return;
        const auto& parent=parents.front();
        auto path=component(parent,e.name);
        auto kind=to ? EventKind::rename_new : from ? EventKind::rename_old :
                  (e.reason&create) ? EventKind::created :
                  (e.reason&remove) ? EventKind::removed : EventKind::modified;
        add(path,kind);
        if (full) return;
        if ((e.attributes & reparse) || (e.reason & 0x00100000u))
            return rescan("reparse_change");
        if (e.attributes & directory) scope("directory");
        auto [it,first]=files.try_emplace(e.ref);
        if (files.size()>65536) return rescan("event_limit");
        auto& trace=it->second;
        // NTFS can repeat NEW on close. Only the very next record for this
        // reference can complete that sequence. Across commits also require
        // the published index to contain exactly the paired destination.
        Id paired=std::exchange(trace.paired_parent,Id{});
        if (first && !old.empty()) {
            trace.path=old.front();
            if (to && old.size()==1) {
                auto p=previous.find(e.ref);
                if (p!=previous.end() && p->second.path==trace.path) paired=p->second.parent;
            }
        }
        if (from) {
            if (trace.moving || trace.path!=path) return rescan("unpaired_rename");
            trace.moving=true;
            trace.path.clear();
        } else if (to) {
            if (trace.moving) {
                trace.moving=false;
                trace.path=path;
                if (e.reason==new_name) trace.paired_parent=e.parent;
            } else if (e.reason!=(new_name|close_record) || paired!=e.parent || trace.path!=path) {
                return rescan("unpaired_rename");
            }
            // Keep the normal point check, including metadata and link count.
        } else {
            if (trace.moving) return rescan("unpaired_rename");
            if (!trace.path.empty() && trace.path!=path) return rescan("name_mismatch");
            if ((e.reason & create) && (e.reason & remove)) scope("mixed_lifetime");
            if (e.reason & remove) {
                if (trace.path.empty()) scope("unknown_delete");
                trace.path.clear();
            } else if (e.reason & create) {
                trace.path=path;
            } else if (trace.path.empty()) {
                scope("unknown_file");
            }
        }
        if (changed_name && (e.reason & (create|remove))) scope("mixed_lifetime");
        if (scoped) return;
        auto [slot,inserted]=names.emplace(path,batch.points.size());
        if (inserted) {
            if (names.size()>4096) return scope("probe_limit");
            batch.points.push_back({parent,e.name,e.parent,e.ref,!trace.path.empty()});
        } else {
            auto& point=batch.points[slot->second];
            if (point.ref!=e.ref || point.parent_ref!=e.parent) return scope("replacement");
            point.present=!trace.path.empty();
        }
    }
    CompletedMoves finish() {
        for (const auto& [ref,t]:files)
            if (t.moving) {rescan("unpaired_rename");break;}
        if (full) batch.events={{"",EventKind::rescan}};
        if (full || scoped) {
            batch.points.clear();
            return {};
        }
        CompletedMoves next;
        for (auto& [ref,t]:files)
            if (t.paired_parent)
                next.emplace(ref,RenameTarget{t.paired_parent,std::move(t.path)});
        return next;
    }
};

class Ntfs final : public FileSystemBackend {
    std::string path;
    std::unique_ptr<NtfsSource> source;
    std::unordered_map<std::string,std::vector<Entry>> staged;
    std::unordered_map<std::string,Id> expected;
    Checkpoint paired_until{};
    CompletedMoves paired;

    std::vector<Entry> stable_list(std::string_view rel,Id ref) {
        // A stamp change invalidates all entries emitted during that attempt.
        // Retry only this directory; never retry permission or identity errors.
        std::vector<Entry> items;
        for (int attempt=0;;++attempt) {
            try {
                source->list(rel,ref,[&](Entry e){items.push_back(std::move(e));});
                return items;
            } catch (const DirectoryChanged&) {
                if (attempt==3) throw;
                items.clear();
                std::this_thread::sleep_for(std::chrono::milliseconds(5<<attempt));
            }
        }
    }

    // MFT V2 has no EOF/last-write fields and not all hard-link names.
    // Retain only directory edges from the volume, then validate each against
    // its parent's actual directory listing before opening it in parallel.
    void snapshot(Batch& batch) {
        struct Edge { Id parent; std::string name; };
        std::unordered_map<Id,Edge> dirs;
        source->enumerate([&](const UsnEntry& e){
            ++batch.enumerated;
            if ((e.attributes & (directory|reparse))==directory && e.ref!=e.parent)
                dirs.insert_or_assign(e.ref,Edge{e.parent,e.name});
        });
        struct Work { std::string rel; Id ref; };
        std::vector<Work> level{{"",batch.checkpoint.root_ref}};
        std::unordered_set<Id> seen{batch.checkpoint.root_ref};
        while (!level.empty()) {
            std::vector<std::vector<Entry>> results(level.size());
            std::atomic<std::size_t> next{0};
            parallel(std::min<std::size_t>(4,level.size()),[&] {
                for (;;) {
                    auto i=next.fetch_add(1,std::memory_order_relaxed);
                    if (i>=level.size()) return;
                    results[i]=stable_list(level[i].rel,level[i].ref);
                }
            });
            std::vector<Work> children;
            for (std::size_t i=0;i<level.size();++i) {
                for (const auto& e : results[i]) {
                    if (!e.directory) continue;
                    auto p=dirs.find(e.ref);
                    if (p!=dirs.end() && p->second.parent==level[i].ref && p->second.name==e.name) {
                        if (!seen.insert(e.ref).second) throw std::runtime_error("Repeated NTFS directory");
                        children.push_back({component(level[i].rel,p->second.name),e.ref});
                    }
                    // Directories created during MFT enumeration are read lazily
                    // from their verified parent by list() below.
                }
                staged.emplace(std::move(level[i].rel),std::move(results[i]));
            }
            level=std::move(children);
        }
    }

    Batch rebuild(Journal now, std::string reason) {
        paired.clear();
        Batch batch;
        batch.mode=SyncMode::rebuild;
        batch.reason=std::move(reason);
        batch.checkpoint={now.volume,now.root_ref,now.journal,now.next};
        expected.emplace("",now.root_ref);
        snapshot(batch);
        return batch;
    }
public:
    Ntfs(std::string root,std::unique_ptr<NtfsSource> io)
        : path(std::move(root)),source(std::move(io)) {}
    std::string_view name() const noexcept override {return "ntfs";}
    const std::string& root() const noexcept override {return path;}
    char separator() const noexcept override {return '\\';}
    std::unique_ptr<EventFeed> arm() const override {return source->wakeups();}
    void list(std::string_view rel, const EntrySink& emit) override {
        auto key=std::string(rel);
        auto check=[&](Entry e) {
            if (!e.ref) throw std::runtime_error("NTFS file reference unavailable");
            if (e.directory) expected.insert_or_assign(component(key,e.name),e.ref);
            emit(std::move(e));
        };
        auto it=staged.find(key);
        if (it==staged.end()) {
            const auto ref=expected.at(key);
            for (auto& entry : stable_list(rel,ref)) check(std::move(entry));
        } else {
            for (auto& entry : it->second) check(std::move(entry));
            staged.erase(it);
        }
    }
    bool parallel_probes() const noexcept override { return source->parallel_probes(); }
    Probe probe(std::string_view parent,Id ref,std::string_view leaf) override {
        try { return source->probe(parent,ref,leaf); }
        catch (const std::runtime_error&) { return {}; }
    }
    void verify(Checkpoint cp) override {
        auto why=gap(cp,source->query());
        if (!why.empty()) throw std::runtime_error("NTFS generation invalidated: "+why);
    }
    Batch begin(Checkpoint saved,const Lookup& lookup,bool force) override {
        staged.clear();
        expected.clear();
        auto now=source->query();
        auto why=gap(saved,now);
        if (force || !why.empty()) return rebuild(now,force ? "requested" : why);
        expected.emplace("",now.root_ref);
        Batch batch;
        batch.mode=SyncMode::replay;
        batch.checkpoint=saved;
        auto& cursor=batch.checkpoint.cursor;
        if (saved!=paired_until) paired.clear();
        if (cursor==now.next) return batch;
        Replay changes(batch,lookup,now.root_ref,paired);
        try {
            while (cursor<now.next) {
                bool received=false;
                Id previous=0;
                Id next=source->read(saved.journal,cursor,[&](const UsnEntry& e) {
                    if (e.usn<cursor || (received && e.usn<=previous))
                        changes.rescan("journal_order");
                    previous=e.usn;
                    received=true;
                    changes.accept(e);
                });
                if (next<=cursor) throw std::runtime_error("NTFS read did not advance");
                if (received && previous>=next) changes.rescan("journal_range");
                cursor=next;
            }
        } catch (const InvalidUsnBatch&) {
            // The wire parser publishes no partial batch. Restart from a
            // fresh boundary and enumerate the tree before saving a cursor.
            return rebuild(source->query(),"invalid_journal_batch");
        } catch (const std::exception&) {
            auto retry=source->query();
            auto reason=gap(saved,retry);
            if (!reason.empty()) return rebuild(retry,reason);
            throw;
        }
        auto next_pairs=changes.finish();
        auto after=source->query();
        auto reason=gap(saved,after);
        if (!reason.empty()) return rebuild(after,reason);
        if (cursor>after.next) throw std::runtime_error("USN continuation exceeds journal");
        // A failed apply will retry with the earlier checkpoint and therefore
        // cannot use a pair from the uncommitted batch.
        paired=std::move(next_pairs);
        paired_until=batch.checkpoint;
        return batch;
    }
};
} // namespace
std::unique_ptr<FileSystemBackend> make_ntfs(std::string root,std::unique_ptr<NtfsSource> io) {
    return std::make_unique<Ntfs>(std::move(root),std::move(io));
}
} // namespace opens
