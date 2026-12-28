// SPDX-License-Identifier: GPL-3.0-or-later
#include "ntfs.hpp"
#include "workers.hpp"
#include "store_validation.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace opens {
namespace {
constexpr unsigned directory = 0x10, reparse = 0x400;
constexpr unsigned create = 0x100, remove = 0x200, old_name = 0x1000,
                   new_name = 0x2000, hard_link = 0x10000, close_record = 0x80000000u;
constexpr unsigned known_reasons=0x80ffff77u, reparse_change=0x00100000u;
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
        if (!e.ref || !e.parent || !e.reason || (e.reason & ~known_reasons) ||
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
        if ((e.attributes & reparse) || (e.reason & reparse_change))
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

// A failed point-update proof does not necessarily invalidate the journal.
// Only on a whole volume, recheck the exact original USN interval, then
// optionally take one bounded continuation for a rename split at its end.
// Group by affected directory instead of retaining every name.
// Never use a journal name to open anything: Plan follows verified entries
// from the root, and checks the old and new parents before publishing.
class VolumeReplay {
    NtfsSource& source;
    const Lookup& lookup;
    const Id root;
    struct Trace {
        bool moving=false, resolve=false, deleted=false, aliases=false;
    };
    std::unordered_map<Id,Trace> files;
    std::unordered_map<Id,std::string> parents;
    std::unordered_set<Id> discovered;
    std::unordered_set<std::string> folders, subtrees;
    const char* failure=nullptr;
    static constexpr std::size_t max_files=262144, max_folders=32768;

    bool fail(const char* reason) {
        if (!failure) failure=reason;
        return false;
    }
    static const char* id_failure(NtfsIdPaths::Status status) {
        switch (status) {
        case NtfsIdPaths::missing: return "id_missing";
        case NtfsIdPaths::denied: return "id_denied";
        case NtfsIdPaths::sharing: return "id_sharing";
        case NtfsIdPaths::pending: return "id_pending";
        case NtfsIdPaths::links: return "id_links";
        case NtfsIdPaths::reparse: return "id_reparse";
        case NtfsIdPaths::mismatch: return "id_mismatch";
        case NtfsIdPaths::path_error: return "id_path";
        default: return "id_unavailable";
        }
    }
    void cover(const std::string& path,bool subtree=false) {
        const auto end=path.rfind('\\');
        folders.emplace(end==path.npos ? "" : path.substr(0,end));
        if (subtree) subtrees.insert(path);
        if (folders.size()+subtrees.size()>max_folders) fail("folder_limit");
    }
    void accept(const UsnEntry& e) {
        if (!e.ref || !e.parent || !e.reason || (e.reason&~known_reasons) ||
            !validation::valid_utf8(e.name) || e.name=="." || e.name==".." ||
            e.name.find_first_of("\\/:")!=e.name.npos || e.ref==root) {
            fail("record"); return;
        }
        auto p=parents.find(e.parent);
        if (p==parents.end()) {
            auto names=lookup(e.parent);
            if (names.size()>1) {fail("parent"); return;}
            if (!names.empty()) p=parents.emplace(e.parent,std::move(names[0])).first;
        }
        const bool from=e.reason&old_name, to=e.reason&new_name;
        if ((e.attributes&directory) && (e.reason&(create|new_name)) &&
            (p!=parents.end() || discovered.contains(e.parent))) {
            if (discovered.size()>=max_folders) {fail("folder_limit"); return;}
            discovered.insert(e.ref);
        }
        auto it=files.find(e.ref);
        if (it==files.end()) {
            auto old=lookup(e.ref);
            // A new directory not yet in the old generation is discovered
            // recursively via its creation/rename in the closest known parent.
            // Unindexed subtrees (including the service store) stay excluded.
            if (old.empty() && p==parents.end() && !(e.reason&hard_link)) return;
            if (files.size()>=max_files) {fail("file_limit"); return;}
            it=files.try_emplace(e.ref).first;
            for (const auto& path:old) cover(path);
            it->second.aliases=old.size()>1;
        }
        auto& trace=it->second;
        if (p!=parents.end()) {
            folders.insert(p->second);
            if ((e.attributes&directory) && (e.reason&(create|new_name|reparse_change)))
                subtrees.insert(component(p->second,e.name));
        } else if ((to || (e.reason&create)) && !discovered.contains(e.parent)) {
            trace.resolve=true;
        }
        if ((e.reason&hard_link) || (from && to) || (trace.aliases && (from || to)))
            trace.resolve=true;
        if (from) trace.moving=true;
        if (to) trace.moving=false;
        // A later, separate terminal FILE_DELETE for the same full reference
        // can corroborate a vanished ID. A delete hint by itself cannot.
        trace.deleted=(e.reason&(remove|close_record))==(remove|close_record) &&
                      !(e.reason&(create|old_name|new_name|hard_link|reparse_change)) &&
                      p!=parents.end() && !(e.attributes&(directory|reparse));
        if (folders.size()+subtrees.size()>max_folders) fail("folder_limit");
    }
    static bool valid_path(std::string_view path) {
        if (!validation::valid_utf8(path) || path.find_first_of("/:")!=path.npos) return false;
        for (;;) {
            auto end=path.find('\\');
            auto name=path.substr(0,end);
            if (name.empty() || name=="." || name=="..") return false;
            if (end==path.npos) return true;
            path.remove_prefix(end+1);
        }
    }
public:
    VolumeReplay(NtfsSource& io,const Lookup& get,Id root_id)
        : source(io),lookup(get),root(root_id) { parents.emplace(root,""); }

    const char* diagnostic() const { return failure ? failure : "io"; }

    bool reconcile(Checkpoint saved,Batch& batch) {
        auto end=batch.checkpoint.cursor;
        Id seen=0, previous=0;
        auto read_window=[&](Id cursor,Id limit) {
            while (cursor<limit) {
                auto next=source.read(saved.journal,cursor,[&](const UsnEntry& e) {
                    if (failure || e.usn>=limit) return;
                    if (e.usn<cursor || (seen && e.usn<=previous)) {fail("read_order"); return;}
                    accept(e);
                    previous=e.usn;
                    ++seen;
                });
                if (failure) return false;
                if (next<=cursor || (seen && previous>=next)) return fail("read_range");
                cursor=next;
            }
            return true;
        };
        if (!read_window(saved.cursor,end)) return false;
        if (seen!=batch.journal_records) return fail("read_count");
        // Preserve only small, verified parent sets from the original window.
        // They let a watcher process unrelated changes in the same batch
        // during a mandatory audit. Synchronous callers still see rescan.
        std::vector<std::string> hints;
        bool moving=false, unresolved=false;
        for (const auto& [id,trace]:files) {
            moving|=trace.moving;
            unresolved|=trace.resolve;
            if (moving && unresolved) break;
        }
        if ((moving || unresolved) && folders.size()<=64)
            hints.assign(folders.begin(),folders.end());
        auto needs_audit=[&](const char* why) {
            for (auto& parent:hints)
                batch.events.emplace_back(std::move(parent),EventKind::list_directory);
            return fail(why);
        };
        // The NEW or final DELETE may already have arrived while reading the
        // original interval. Include *all* changes up to a fixed second cut,
        // never just the matching FRN. Do not chase a busy writer or expose
        // any extended cursor on rejection. NTFS USNs are byte offsets.
        if (moving) {
            const auto latest=source.query();
            if (!gap(saved,latest).empty() || latest.next<end) return fail("read_gap");
            if (latest.next>end && latest.next-end<=1024*1024) {
                if (!read_window(end,latest.next)) return false;
                end=latest.next;
            }
        }
        unsigned resolutions=0;
        for (auto& [id,trace]:files) {
            if (!trace.moving && !trace.resolve) continue;
            // A lone OLD can cross a batch boundary. Find its current name
            // by ID or keep the original tree reconciliation. Do not turn
            // an inaccessible file or an incomplete alias list into a delete.
            if (++resolutions>512) return needs_audit("id_limit");
            auto result=source.paths_by_id(id);
            // Both the explicit delete and a confirmed missing ID are
            // required. All old and reported parents still get enumerated.
            if (trace.moving && trace.deleted && !trace.resolve &&
                result.status==NtfsIdPaths::missing) continue;
            if (result.status!=NtfsIdPaths::complete || result.names.empty())
                return needs_audit(id_failure(result.status));
            for (const auto& path:result.names) {
                if (!valid_path(path)) return needs_audit("id_path");
                cover(path,true);
                if (failure) return false;
            }
        }
        if (folders.empty()) return fail("no_parent");
        batch.events.clear();
        batch.events.reserve(folders.size()+subtrees.size());
        for (auto& path:folders) batch.events.emplace_back(path,EventKind::list_directory);
        for (auto& path:subtrees) batch.events.emplace_back(path,EventKind::rename_new);
        batch.avoided_scan=std::move(batch.reason);
        batch.reason="volume_branches";
        batch.checkpoint.cursor=end;
        batch.journal_records=seen;
        return true;
    }
};

class Ntfs final : public FileSystemBackend {
    std::string path;
    std::unique_ptr<NtfsSource> source;
    std::unordered_map<std::string,std::vector<Entry>> staged;
    std::unordered_map<std::string,Id> expected;
    Checkpoint paired_until{};
    CompletedMoves paired;

    void discard_listings() {
        // A full-volume walk sizes these maps for every directory. Keep
        // only small allocations between refreshes on a long-lived service.
        auto release=[](auto& map) {
            if (map.bucket_count()>4096) std::remove_reference_t<decltype(map)>{}.swap(map);
            else map.clear();
        };
        release(staged);
        release(expected);
    }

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
            if (e.directory) {
                auto child=component(key,e.name);
                // A staged directory was already listed against this exact
                // identity. Only lazy reads need the extra parent edge.
                if (!staged.contains(child)) expected.insert_or_assign(std::move(child),e.ref);
            }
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
        discard_listings();
        auto why=gap(cp,source->query());
        if (!why.empty()) throw std::runtime_error("NTFS generation invalidated: "+why);
    }
    Batch begin(Checkpoint saved,const Lookup& lookup,bool force) override {
        discard_listings();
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
        const auto& why_full=batch.reason;
        if (source->whole_volume() &&
            (why_full=="unpaired_rename" || why_full=="ambiguous_rename" ||
             why_full=="ambiguous_move" || why_full=="name_mismatch" ||
             why_full=="hard_link" || why_full=="reparse_change" || why_full=="event_limit")) {
            VolumeReplay replay(*source,lookup,now.root_ref);
            bool narrowed=false;
            try {
                narrowed=replay.reconcile(saved,batch);
            } catch (const std::runtime_error&) {
                // The original full-scan plan is still intact. A concurrent
                // journal rollover is checked below and forces a rebuild.
            }
            if (!narrowed) {
                batch.reason.push_back('_');
                batch.reason+=replay.diagnostic();
            }
        }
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
