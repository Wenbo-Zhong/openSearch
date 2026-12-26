// SPDX-License-Identifier: GPL-3.0-or-later
// Real private directories, but synthetic MFT edges, journal state and V2 bytes.
// No volume handle, live journal, event feed or administrator token required.
#include "engine.hpp"
#include "ntfs.hpp"
#include "platform/windows/ntfs_io.hpp"
#include "platform/windows/win.hpp"

#include <windows.h>
#include <atomic>
#include <fstream>
#include <iostream>
#include <map>
#include <set>

namespace {
using namespace opens;
namespace fs = std::filesystem;
using Bytes = std::vector<std::byte>;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct Temp {
    fs::path path = fs::current_path() / ("local-replay-" + std::to_string(GetCurrentProcessId()) +
                                         "-" + std::to_string(GetTickCount64()));
    Temp() { check(fs::create_directory(path),"Cannot reserve private test directory"); }
    ~Temp() { std::error_code ec; fs::remove_all(path,ec); }
};

Id reference(const fs::path& path) {
    HANDLE h = CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS |
                           FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (h == INVALID_HANDLE_VALUE) win_error("Open local fixture",GetLastError());
    std::unique_ptr<void,decltype(&CloseHandle)> owner(h,CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    check(GetFileInformationByHandle(h,&info),"Cannot stat local fixture");
    return (Id(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
}

void write_file(const fs::path& path, std::string_view text) {
    std::ofstream out(path,std::ios::binary);
    out << text;
    out.close();
    check(out.good(),"Failed to write local fixture");
}

struct Fixture {
    std::string base;
    Journal now;
    Id sub;
    std::map<Id,Bytes> pages;
    std::atomic<unsigned> listings{0};
    unsigned probes=0, enumerations=0;
    explicit Fixture(const fs::path& root)
        : base(utf8(root.native())), now{77,reference(root),91,1,1,0x100000100ULL},
          sub(reference(root/"sub")) {}

    // A separate reply per event deliberately splits rename pairs across reads.
    Bytes& append(const fs::path& path, Id ref, unsigned reason) {
        auto name = path.filename().u16string();
        const Id cursor=now.next;
        const auto n=(60+name.size()*2+7)/8*8;
        now.next+=n;
        auto& b=pages[cursor];
        b.resize(8+n);
        auto put=[&](std::size_t pos, Id value, unsigned width) {
            for (unsigned i=0; i<width; ++i) b.at(pos+i)=std::byte((value>>(8*i))&255);
        };
        put(0,now.next,8);
        put(8,n,4);
        put(12,2,2);
        put(16,ref,8);
        put(24,reference(path.parent_path()),8);
        put(32,cursor,8);
        put(48,reason,4);
        put(60,0x20,4);
        put(64,name.size()*2,2);
        put(66,60,2);
        for (std::size_t i=0; i<name.size(); ++i) put(68+2*i,name[i],2);
        return b;
    }
};

struct LocalSource final : NtfsSource {
    Fixture& f;
    explicit LocalSource(Fixture& fixture) : f(fixture) {}
    Journal query() override { return f.now; }
    void enumerate(const Accept& emit) override {
        ++f.enumerations;
        emit({f.sub,f.now.root_ref,0,0,0x10,"sub"});
    }
    Id read(Id journal, Id cursor, const Accept& emit) override {
        check(journal==f.now.journal,"Unexpected synthetic journal");
        try {
            return parse_usn_batch(f.pages.at(cursor),UsnStream::journal,cursor,emit);
        } catch (const InvalidUsnBatch&) {
            // A successful rebuild must use the newly queried boundary.
            f.now.next+=8;
            throw;
        }
    }
    void list(std::string_view parent, Id ref, const EntrySink& emit) override {
        ++f.listings;
        ntfs_list(f.base,parent,ref,emit);
    }
    Probe probe(std::string_view parent, Id ref, std::string_view leaf) override {
        ++f.probes;
        return ntfs_probe(f.base,parent,ref,leaf);
    }
};

void files(const Engine& e, std::initializer_list<fs::path> expected) {
    e.validate();
    std::set<std::string> wanted;
    for (const auto& p:expected) wanted.insert(utf8(p.native()));
    auto result=e.find("file:",16);
    check(result.total==wanted.size() && result.paths.size()==wanted.size() &&
          std::set<std::string>(result.paths.begin(),result.paths.end())==wanted,
          "Unexpected indexed paths");
}

void exercise(const char* filename) {
    Temp temp;
    const auto db=temp.path/filename, root=temp.path/"tree", sub=root/"sub";
    check(fs::create_directories(sub),"Cannot create fixture tree");
    Fixture f(root);
    auto backend=[&] {return make_ntfs(f.base,std::make_unique<LocalSource>(f));};
    auto direct=[&](Engine& e, unsigned n) {
        const auto scans=f.listings.load(), probes=f.probes;
        auto u=e.sync();
        auto s=e.stats();
        check(u.mode=="replay" && u.direct==n && u.scanned==0 && !u.enumerated &&
              f.listings==scans && f.probes==probes+n && s.last_commit.direct==n &&
              s.checkpoint.cursor==f.now.next,"Unexpected scan, probe count or checkpoint");
    };
    const auto file=root/"before.txt", nested=sub/L"\u8d44\u6599-\U0001f600.bin", moved=sub/"after.txt";
    Id id, child;
    {
        Engine e(db,backend());
        check(e.sync().mode=="rebuild" && f.listings==2,"Initial scan failed");
        write_file(file,"x");
        id=reference(file);
        f.append(file,id,0x80000100);
        direct(e,1);
        files(e,{file});
        write_file(file,"1234567");
        f.append(file,id,0x80000002);
        direct(e,1);
        check(e.find("size:7",2).total==1 && !e.find("size:1",2).total,"Stale size");
        write_file(nested,"abc");
        child=reference(nested);
        f.append(nested,child,0x100);
        direct(e,1);
        files(e,{file,nested});
    }
    fs::rename(file,moved);
    f.append(file,id,0x1000);
    f.append(moved,id,0x2000);
    {
        Engine e(db,backend());
        files(e,{file,nested});
        direct(e,2);
        files(e,{moved,nested});
        check(e.find("path:sub size:7",2).paths==std::vector{utf8(moved.native())},"Move lost metadata");
        fs::remove(nested);
        f.append(nested,child,0x200);
        direct(e,1);
        files(e,{moved});
    }
    {
        Engine offline(db);
        files(offline,{moved});
        check(offline.stats().checkpoint.cursor==f.now.next,"Direct replay was not durable");
    }
    {
        Engine e(db,backend());
        check(!e.sync().scanned && f.enumerations==1,"Clean restart rescanned");
        const auto alias=root/"alias";
        const auto extra=sub/"extra.bin";
        write_file(extra,"new");
        fs::create_hard_link(extra,alias);
        // Only the root-level name is reported. The record and its
        // second name are both new, so the link count is the only clue.
        f.append(alias,reference(alias),0x100);
        auto unexpected=e.sync();
        check(!unexpected.direct && unexpected.scanned==2,"Unexpected alias lost");
        files(e,{alias,extra,moved});
        fs::remove(alias);
        fs::remove(extra);
        fs::create_hard_link(moved,alias);
        f.append(alias,id,0x10000);
        auto links=e.sync();
        check(!links.direct && links.scanned==2 && links.reason=="hard_link","Hard-link scan missing");
        files(e,{alias,moved});
        fs::remove(alias);
        f.append(alias,id,0x10000);
        e.sync();
        fs::rename(moved,file);
        f.append(moved,id,0x1000);
        auto single=e.sync();
        check(!single.direct && single.scanned==2 && single.reason=="unpaired_rename",
              "Unpaired move failed to reconcile");
        files(e,{file});

        for (bool truncate:{true,false}) {
            write_file(file,truncate ? "1234" : "12345");
            auto& b=f.append(file,id,1);
            if (truncate) b.pop_back(); else b.at(12)=std::byte{3};
            auto recovery=e.sync();
            check(recovery.mode=="rebuild" && recovery.reason=="invalid_journal_batch" &&
                  !recovery.direct && recovery.scanned==2 && e.stats().checkpoint.cursor==f.now.next,
                  "Invalid V2 stream did not trigger fresh-boundary recovery");
            check(e.find(truncate ? "size:4" : "size:5",1).total==1,"Rebuild lost latest size");
        }
    }
    Engine offline(db);
    files(offline,{file});
    check(offline.stats().checkpoint.cursor==f.now.next && offline.find("size:5",1).total==1,
          "Rebuilt checkpoint was not durable");
}
} // namespace

int main() try {
    exercise("local.osb");
    exercise("local.db");
    std::cout << "Synthetic V2 replay with local NTFS named probes passed\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
