// SPDX-License-Identifier: GPL-3.0-or-later
#include "watch.hpp"
#include <utility>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>

namespace {
using namespace opens;
using namespace std::chrono_literals;
namespace fs=std::filesystem;
struct Model {
    std::mutex lock;
    std::condition_variable cv;
    std::map<std::string,std::vector<Entry>> tree{
        {"",{{"live",0,1,true,51},{"lost",0,1,true,52}}},
        {"lost",{{"original.txt",1,1,false,110}}},{"live",{}}
    };
    Id current=10, lost=0, journal=43;
    bool pause=false, blocked=false, fail=false;
    unsigned lost_reads=0, block_at=1;
    std::atomic_int pending{}, complete{}, repeats{}, starts{};
    void change(std::string dir,std::vector<Entry> items,bool unsafe=false) {
        std::lock_guard guard(lock);
        tree[dir]=std::move(items);
        ++current;
        if (unsafe) lost=current;
    }
    void resume() {
        std::lock_guard guard(lock);
        pause=false;
        cv.notify_all();
    }
    void wait_blocked() {
        std::unique_lock guard(lock);
        assert(cv.wait_for(guard,5s,[&]{return blocked;}));
    }
};
class Mock final : public FileSystemBackend {
    Model& model;
    std::string path;
public:
    Mock(Model& m,const fs::path& root): model(m) {
        auto bytes=root.u8string();
        path.assign(bytes.begin(),bytes.end());
    }
    const std::string& root() const noexcept override {return path;}
    std::string_view name() const noexcept override {return "ntfs";}
    char separator() const noexcept override {return '\\';}
    std::unique_ptr<EventFeed> arm() const override {return polling_feed(EventKind::poll,2);}
    bool supports_audit() const noexcept override {return true;}
    void list(std::string_view rel,const EntrySink& sink) override {
        std::lock_guard guard(model.lock);
        for(auto& e:model.tree.at(std::string(rel))) sink(e);
    }
    void audit_list(std::string_view rel,Id ref,const EntrySink& sink) override {
        assert(ref==(rel.empty()?50:rel=="live"?51:52));
        list(rel,sink);
        if (rel=="lost") {
            std::unique_lock guard(model.lock);
            if (std::exchange(model.fail,false)) throw std::runtime_error("test audit failure");
            if (++model.lost_reads>=model.block_at && model.pause) {
                model.blocked=true;
                model.cv.notify_all();
                assert(model.cv.wait_for(guard,10s,[&]{return !model.pause;}));
            }
        }
    }
    Batch begin(Checkpoint cp,const Lookup&,bool force) override {
        std::lock_guard guard(model.lock);
        Batch b;
        b.checkpoint={9,50,model.journal,model.current};
        if (force || cp.journal!=model.journal || cp.root_ref!=50) {
            ++model.starts;
            b.mode=SyncMode::rebuild;
            return b;
        }
        b.mode=SyncMode::replay;
        if (cp.cursor<model.lost) {
            b.events.emplace_back("",EventKind::rescan);
            b.events.emplace_back("live",EventKind::list_directory);
            b.reason="unpaired_rename_id_links";
        } else if (cp.cursor<model.current) {
            b.events.emplace_back("live",EventKind::list_directory);
        }
        return b;
    }
    void verify(Checkpoint cp) override {
        std::lock_guard guard(model.lock);
        if(cp.journal!=model.journal) throw std::runtime_error("journal rollover");
    }
};
template<class Condition> void until(Condition condition) {
    auto end=std::chrono::steady_clock::now()+5s;
    while(!condition()) {
        assert(std::chrono::steady_clock::now()<end);
        std::this_thread::sleep_for(1ms);
    }
}
struct Temp {
    fs::path dir=fs::current_path()/("os-audit-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path root=dir/"root";
    Temp() {assert(fs::create_directory(dir));assert(fs::create_directory(root));}
    ~Temp() {std::error_code ec;fs::remove_all(dir,ec);}
};
void exercise(bool rollover,bool crash,bool sqlite,bool resume=false) {
    Temp tmp;
    Model model;
    auto db=tmp.dir/(sqlite?"test.sqlite":"test.osb");
    auto open=[&]{return std::make_unique<Mock>(model,tmp.root);};
    {
        Engine e(db,open());
        e.sync();
        assert(model.starts==1);
        model.pause=true;
        if (sqlite || resume) model.block_at=2; // Final verification I/O.
        model.tree["live"]={{"same-batch.txt",2,2,false,120}};
        model.fail=!rollover && !crash;
        std::jthread release;
        auto watch=std::make_unique<Watch>(e);
        watch->start({},[&](const Update& u,auto){
            if(u.mode=="pending") ++model.pending;
            if(u.mode=="audit") ++model.complete;
            if(u.mode=="audit_repeat") ++model.repeats;
        });
        model.change("lost",{{"moved.txt",2,2,false,110}},true);
        model.wait_blocked();
        assert(e.find("same-batch.txt",1).total==1);
        assert(e.stats().checkpoint==Checkpoint{});
        auto old=e.search("original.txt");
        model.change("live",{{"first.txt",2,2,false,120}});
        until([&]{return e.find("first.txt",1).total==1;});
        try {e.page(old,0,1);assert(false);} catch(const StaleSearch&) {}
        model.change("live",{{"next.txt",4,4,false,120}});
        until([&]{return e.find("next.txt",1).total==1;});
        assert(!e.find("first.txt",1).total);
        model.change("live",{});
        until([&]{return !e.find("next.txt",1).total;});
        assert(!model.complete && e.stats().checkpoint==Checkpoint{});
        e.validate();
        if(crash) {
            // The watcher requests cancellation before joining the blocked reader.
            // Leave a valid WAL transaction carrying an incomplete checkpoint.
            release=std::jthread([&]{std::this_thread::sleep_for(80ms);model.resume();});
            watch.reset();
            assert(e.stats().checkpoint==Checkpoint{});
            if (resume) {
                watch=std::make_unique<Watch>(e);
                watch->start();
                until([&]{return e.stats().checkpoint.cursor==model.current;});
                assert(e.find("moved.txt",1).total==1);
            }
        } else if(rollover) {
            { std::lock_guard guard(model.lock); ++model.journal; }
            until([&]{return e.stats().checkpoint.journal==44;});
            model.resume();
            assert(model.starts==2);
        } else {
            // The first enumeration already captured moved.txt. A second
            // lost batch behind it must neither be overwritten nor acknowledged.
            model.change("lost",{{"final.txt",5,3,false,110}},true);
            until([&]{return model.pending==2;});
            model.resume();
            until([&]{return model.complete==1;});
            assert(model.repeats==1 && watch->rescans()>=1 && watch->error().empty());
            assert(e.stats().checkpoint.cursor==model.current);
            assert(e.find("final.txt",1).total==1 && !e.find("moved.txt",1).total);
            assert(!e.find("original.txt",1).total);
        }
    }
    Engine reopened(db,open());
    if (crash && !resume) assert(reopened.stats().checkpoint==Checkpoint{});
    reopened.sync();
    assert(model.starts==((crash && !resume) || rollover?2:1));
    assert(reopened.stats().checkpoint.cursor==model.current);
    assert(!reopened.find("original.txt",1).total);
    assert(reopened.find(rollover||crash?"moved.txt":"final.txt",1).total==1);
    assert(!reopened.find("next.txt",1).total);
    reopened.validate();
}
}
int main() {
    exercise(false,false,false);
    exercise(false,false,true);
    exercise(true,false,false);
    exercise(false,true,false);
    exercise(false,true,false,true);
}
