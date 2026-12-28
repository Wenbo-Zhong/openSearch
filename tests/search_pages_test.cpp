// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <future>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {
using namespace opens;
namespace fs=std::filesystem;
constexpr std::size_t unlimited=std::numeric_limits<std::size_t>::max();
constexpr Id files=24617, large=Id{1}<<43;

struct Temp {
    fs::path dir=fs::temp_directory_path()/("opens-search-pages-"+std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() {
        if (!fs::create_directory(dir)) throw std::runtime_error("Test directory exists");
        fs::create_directory(dir/"tree");
    }
    ~Temp() {std::error_code ec; fs::remove_all(dir,ec);}
};

// Two identical sets of names span all six scan ranges. Keep the entries
// synthetic so the test exercises OSB and the real index without creating files.
struct Tree final : FileSystemBackend {
    std::string base;
    bool updated=false;
    explicit Tree(const fs::path& root) {
        auto bytes=root.u8string();
        base.assign(bytes.begin(),bytes.end());
    }
    std::string_view name() const noexcept override {return "pages-test";}
    const std::string& root() const noexcept override {return base;}
    char separator() const noexcept override {return char(fs::path::preferred_separator);}
    std::unique_ptr<EventFeed> arm() const override {return {};}
    void list(std::string_view relative,const EntrySink& emit) override {
        if (relative.empty()) {
            emit({"alpha",0,1,true});
            emit({"beta",0,1,true});
            // Rename moves this record from last to first, shifting every other rank.
            emit({updated ? "0new.pdf" : "资料.pdf",large+3,1,false});
            return;
        }
        for (Id i=0;i<files;++i) {
            auto name="item-"+std::to_string(100000+i)+(i%997==0 ? ".log" : ".txt");
            emit({std::move(name),i+(relative=="alpha" ? 0 : large),1,false});
        }
    }
};

template<class Error>
void expect(auto fn) {
    try {fn();}
    catch (const Error&) {return;}
    throw std::runtime_error("Expected exception missing");
}

void compare(const Engine& index,std::string_view expression) {
    auto session=index.search(expression);
    auto all=index.find(expression,unlimited);
    assert(all.info.empty() && all.total==all.paths.size());
    assert(all.total==session.total() && all.generation==session.generation());
    auto verify=[&](std::size_t offset,std::size_t limit) {
        auto page=index.page(session,offset,limit);
        assert(page.generation==all.generation && page.total==all.total);
        const auto count=offset>=all.paths.size() ? 0 : std::min(all.paths.size()-offset,limit);
        assert(page.paths.size()==count && page.info.size()==count);
        for (std::size_t j=0;j<count;++j) {
            auto& path=page.paths[j];
            assert(path==all.paths[offset+j]);
            assert(index.position(session,path)==offset+j);
            auto pos=path.find_last_of("/\\");
            auto name=path.substr(pos+1);
            const auto info=page.info[j];
            if (name=="alpha" || name=="beta") assert(info.directory && !info.size);
            else if (name.ends_with(".pdf")) assert(!info.directory && info.size==large+3);
            else {
                auto parent=path.substr(0,pos);
                Id i=std::stoull(name.substr(5,6))-100000;
                assert(!info.directory && info.size==(parent.ends_with("beta") ? large+i : i));
            }
        }
    };
    verify(0,0);
    verify(unlimited,unlimited);
    verify(session.total(),1);
    if (session.total()) verify(session.total()-1,unlimited);
    verify(63,2);
    verify(1234,991);
    // Across word, block and thread boundaries, including long gaps of no hits.
    for (std::size_t i=0;i<session.total();i+=137) verify(i,137);
}

void cancel(const Engine& index) {
    auto all=index.search("");
    std::stop_source stopped;
    stopped.request_stop();
    expect<SearchCancelled>([&]{index.search("",stopped.get_token());});
    expect<SearchCancelled>([&]{index.search("file:",stopped.get_token());});
    expect<SearchCancelled>([&]{index.page(all,0,0,stopped.get_token());});
    expect<SearchCancelled>([&]{index.page(all,1,55,stopped.get_token());});
    expect<SearchCancelled>([&]{index.position(all,"",stopped.get_token());});

    // No wall-clock assumption about which operation is active at cancellation.
    // Every successful result before the exception must be complete.
    for (bool page : {false,true}) {
        std::promise<void> ready;
        std::jthread reader([&](std::stop_token stop) {
            ready.set_value();
            expect<SearchCancelled>([&] {
                for (;;) {
                    if (page) {
                        auto batch=index.page(all,0,unlimited,stop);
                        assert(batch.paths.size()==all.total() && batch.info.size()==all.total());
                    } else {
                        auto hits=index.search("file: path:alpha",stop);
                        assert(hits.total()>=files);
                    }
                }
            });
        });
        ready.get_future().wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        reader.request_stop();
    }
    assert(index.page(all,0,1).paths.size()==1);
}

SearchSession run(const fs::path& path,const fs::path& root) {
    auto source=std::make_unique<Tree>(root);
    auto& tree=*source;
    Engine index(path,std::move(source));
    compare(index,"");
    compare(index,"xyz");
    auto empty=index.search("");
    index.sync();
    expect<StaleSearch>([&]{index.page(empty,0,0);});
    assert(index.search("").total()==2*files+3);
    // Every four-record lane, 64-entry boundary and the final partial block
    // must survive candidate filtering. Two different parents share each name.
    for (Id i=0;i<70;++i) {
        auto name="item-"+std::to_string(100000+i)+(i%997==0 ? ".log" : ".txt");
        assert(index.search(name).total()==2);
        assert(index.find(name,2).paths.size()==2);
    }
    assert(index.search("item-124616.txt").total()==2);
    assert(index.search("item-124617.txt").total()==0);
    for (const auto* term : {"","nothing","file:","folder:","资料","ext:log","item-12*.txt",
                             "size:>4GiB !ext:pdf","!path:alpha ext:txt"}) compare(index,term);
#if OPENSEARCH_HAS_PCRE2
    compare(index,R"(regex:^item-1\d+7\.txt$)");
#endif
    expect<std::invalid_argument>([&]{index.search("size:nan");});
    cancel(index);
    auto filtered=index.search("ext:pdf");
    auto direct=index.search("");
    index.sync(); // Unchanged tree leaves sessions valid.
    auto before=index.page(filtered,0,2);
    assert(before.paths.size()==1 && before.paths[0].ends_with("资料.pdf"));
    const auto selected=index.page(direct,32222,1).paths.at(0);
    assert(index.position(direct,selected)==32222);
    assert(!index.position(filtered,selected));
    assert(!index.position(index.search("missing"),selected));
    const auto prefix=index.root()+tree.separator();
    for (const auto& path_name : {index.root(), prefix, prefix+"Alpha", prefix+"missing",
                                 index.root()+"alpha", prefix+tree.separator()+"alpha",
                                 prefix+"alpha"+tree.separator(), before.paths[0]+tree.separator()+"x"})
        assert(!index.position(direct,path_name));

    std::promise<void> started;
    auto reader=std::async(std::launch::async,[&,copy=filtered] {
        started.set_value();
        expect<StaleSearch>([&] {
            for (;;) {
                auto page=index.page(copy,0,2);
                assert(page.paths==before.paths && page.generation==before.generation);
                assert(index.position(copy,before.paths[0])==0);
                std::this_thread::yield();
            }
        });
    });
    started.get_future().wait();
    tree.updated=true;
    index.sync();
    reader.get();
    expect<StaleSearch>([&]{index.page(filtered,0,1);});
    expect<StaleSearch>([&]{index.page(direct,unlimited,unlimited);});
    expect<StaleSearch>([&]{index.position(direct,selected);});
    auto refreshed=index.search("");
    assert(!index.position(refreshed,before.paths[0]));
    assert(index.position(refreshed,selected)==32223);
    assert(index.position(index.search("file:"),selected)==32221);
    compare(index,"ext:pdf");
    compare(index,"file:");
    return index.search("ext:pdf");
}
} // namespace

int main() {
    Temp temp;
    auto path=temp.dir/"fixture.osb";
    auto expired=run(path,temp.dir/"tree");
    Engine reopened(path);
    assert(reopened.stats().generation==expired.generation());
    expect<StaleSearch>([&]{reopened.page(expired,0,2);});
    expect<StaleSearch>([&]{reopened.position(expired,"");});
    auto active=reopened.search("ext:pdf");
    auto moved=std::move(active);
    expect<StaleSearch>([&]{reopened.page(active,0,1);});
    expect<StaleSearch>([&]{reopened.position(active,"");});
    assert(reopened.page(moved,0,1).paths.at(0).ends_with("new.pdf"));
    assert(reopened.position(moved,reopened.page(moved,0,1).paths.at(0))==0);
}
