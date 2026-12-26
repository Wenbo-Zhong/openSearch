// SPDX-License-Identifier: GPL-3.0-or-later
#include "../src/store.hpp"

#include "store_sqlite.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
using opens::Store;
using opens::Checkpoint;
using opens::Row;
using u64 = std::uint64_t;

void check(bool ok, const char* label) {
    if (!ok) throw std::runtime_error(label);
}

template<typename F>
void rejected(F attempt) {
    try { attempt(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error("Expected operation to fail");
}

std::string utf8(const fs::path& path) {
    auto s = path.u8string();
    return {reinterpret_cast<const char*>(s.data()),s.size()};
}

struct Temp {
    fs::path dir = fs::temp_directory_path() /
        ("opens-store-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { check(fs::create_directory(dir),"Cannot create fresh test folder"); }
    ~Temp() { std::error_code ec; fs::remove_all(dir,ec); }
};

void verify(const Store& store, const std::string& root, u64 gen, std::span<const Row> rows,
            Checkpoint expected = {}) {
    auto m = store.meta();
    check(m.generation == gen && m.root == root && m.checkpoint == expected,"Incorrect metadata");
    std::size_t i = 0;
    store.load([&](Row r) {
        check(i < rows.size(),"Unexpected extra row");
        auto& e = rows[i++];
        check(r.id == e.id && r.parent == e.parent && r.directory == e.directory &&
              r.size == e.size && r.mtime == e.mtime && r.name == e.name && r.ref == e.ref,"Row mismatch");
    });
    check(i == rows.size(),"Missing rows");
}

constexpr Checkpoint first{UINT64_MAX,1ULL<<63,UINT64_MAX-2,123};
constexpr Checkpoint second{UINT64_MAX,1ULL<<63,UINT64_MAX-2,567};
constexpr Checkpoint third{UINT64_MAX,1ULL<<63,UINT64_MAX-2,UINT64_MAX};

void transactions(const fs::path& dir) {
    auto db = utf8(dir / u8"索引 ①.db");
    auto root = utf8(dir / u8"测试根目录");
    Row f{1,2,UINT64_MAX,1ULL<<63,false,utf8(u8"笔记🗂.md")};
    Row d{2,0,0,123,true,utf8(u8"目录"),UINT64_MAX};
    Row a{INT64_MAX,0,111,222,false,"a.txt"};
    const Row original[] = {f,d,a};
    Row renamed{1,0,12,333,false,"renamed.txt"};
    Row moved{INT64_MAX,0,111,444,false,"b.txt"};
    const Row changed[] = {renamed,moved};
    {
        Store s(db);
        verify(s,"",0,{});
        rejected([&]{ s.apply(0,{},{}); });
        rejected([&]{ Store other(db); });
        check(s.replace(root,0,original,first) == 1,"Replace failed");
        verify(s,root,1,original,first);
        rejected([&]{ s.load([](Row){ throw std::runtime_error("stop"); }); });
        rejected([&]{ s.replace("wrong",0,{}); });
        rejected([&]{ s.apply(2,{},{}); });
        const Row duplicates[] = {d,d};
        rejected([&]{ s.replace("other",1,duplicates); });
        const u64 erase[] = {INT64_MAX};
        const Row invalid[] = {renamed,{3,0,0,0,false,"\xff"}};
        rejected([&]{ s.apply(1,invalid,erase); });
        const u64 orphan[] = {2};
        rejected([&]{ s.apply(1,{},orphan,second); }); // Deferred FK fails at COMMIT.
        const Row zero[] = {{0,0,0,0,true,"root"}};
        rejected([&]{ s.replace(root,1,zero); });
        verify(s,root,1,original,first);
        const u64 removed[] = {2,1};
        auto writer = std::async(std::launch::async,[&]{ return s.apply(1,changed,removed,second); });
        check(writer.get() == 2,"Cross-thread apply failed");
        verify(s,root,2,changed,second);
        check(s.apply(2,{},{},third) == 3,"Checkpoint-only update failed");
        rejected([&]{ s.apply(2,{},{},first); });
        verify(s,root,3,changed,third);
    }
    Store s(db);
    verify(s,root,3,changed,third);
    check(s.apply(3,{},{}) == 4,"Clear checkpoint failed");
    verify(s,root,4,changed);
    check(s.replace(root,4,{}) == 5,"Empty scan failed");
    verify(s,root,5,{});
}

std::string bytes(const fs::path& p) {
    std::ifstream in(p,std::ios::binary);
    check(in.good(),"Read test file");
    return {std::istreambuf_iterator<char>(in),{}};
}

void bulk_replace(const fs::path& dir) {
    Store s(utf8(dir/"bulk.db"));
    std::vector<Row> rows;
    for (u64 i = 1; i <= 2102; ++i)
        rows.push_back({i,2103,i,33,false,"file-" + std::to_string(i)});
    rows.push_back({2103,0,0,34,true,"parent",UINT64_MAX});
    check(s.replace("root",0,rows,first) == 1,"Bulk forward reference failed");
    verify(s,"root",1,rows,first);
    auto broken = rows;
    broken.front().parent = 3000;
    rejected([&]{ s.replace("other",1,broken,second); });
    broken.front() = broken.back();
    rejected([&]{ s.replace("other",1,broken,second); });
    const u64 parent[] = {2103};
    rejected([&]{ s.apply(1,{},parent,second); });
    verify(s,"root",1,rows,first);
    check(s.replace("other",1,rows,second) == 2,"Subsequent bulk replace failed");
    verify(s,"other",2,rows,second);
}

void component_names(const fs::path& dir) {
    Store s(utf8(dir/"component.db"));
    for (std::string name : {".", "..", "a/b", "\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe2\x82"}) {
        Row invalid[] = {{1,0,0,0,false,name}};
        rejected([&]{ s.replace("root",0,invalid); });
    }
    Row nul[] = {{1,0,0,0,false,std::string("a\0b",3)}};
    rejected([&]{ s.replace("root",0,nul); });
    Row special[] = {{1,0,0,0,false,"a\\b:c"}};
#ifdef _WIN32
    rejected([&]{ s.replace("root",0,special); });
#else
    check(s.replace("root",0,special) == 1, "POSIX component must accept backslash and colon");
    verify(s,"root",1,special);
#endif
}

// Build a real v1 fixture independently of the current Store's definitions.
void legacy(const fs::path& p, const char* extra = "") {
    sqlite3* raw = nullptr;
    auto rc = sqlite3_open_v2(utf8(p).c_str(),&raw,6,nullptr);
    std::unique_ptr<sqlite3,decltype(&sqlite3_close_v2)> db(raw,&sqlite3_close_v2);
    check(rc == 0,"Cannot create v1 fixture");
    const char* sql =
        "PRAGMA application_id=0x4F504E53; PRAGMA user_version=1;"
        "CREATE TABLE meta(id INTEGER PRIMARY KEY CHECK(id=1),root TEXT NOT NULL,"
        "generation INTEGER NOT NULL CHECK(generation>=0));"
        "CREATE TABLE entries(id INTEGER PRIMARY KEY CHECK(id>0),"
        "parent INTEGER REFERENCES entries(id) DEFERRABLE INITIALLY DEFERRED,"
        "size INTEGER NOT NULL,mtime INTEGER NOT NULL,"
        "directory INTEGER NOT NULL CHECK(directory IN(0,1)),name TEXT NOT NULL);"
        "CREATE INDEX by_parent ON entries(parent);"
        "INSERT INTO meta VALUES(1,'old-root',7);"
        "INSERT INTO entries VALUES(2,NULL,0,20,1,'docs'),(1,2,-1,10,0,'a.txt');"
        "PRAGMA journal_mode=WAL;";
    check(sqlite3_exec(raw,sql,nullptr,nullptr,nullptr) == 0 &&
          sqlite3_exec(raw,extra,nullptr,nullptr,nullptr) == 0,"Cannot populate v1 fixture");
}

void migration(const fs::path& dir) {
    auto p = dir / "legacy.db";
    legacy(p);
    Row rows[] = {{1,2,UINT64_MAX,10,false,"a.txt"},{2,0,0,20,true,"docs"}};
    {
        Store s(utf8(p));
        verify(s,"old-root",7,rows);
        rows[1].ref = UINT64_MAX;
        check(s.apply(7,rows,{},first) == 8,"No update after migration");
    }
    check(bytes(p).at(63) == 2,"Migration version not persisted");
    Store reopened(utf8(p));
    verify(reopened,"old-root",8,rows,first);
    for (auto extra : {"CREATE TABLE extra(k TEXT)", "UPDATE entries SET parent=2 WHERE id=2",
                       "INSERT INTO entries VALUES(3,2,10,11,0,'a.txt')",
                       "UPDATE entries SET name='a/b' WHERE id=1"}) {
        auto invalid = dir / "invalid-v1.db";
        legacy(invalid,extra);
        auto before = bytes(invalid);
        rejected([&]{ Store s(utf8(invalid)); });
        check(bytes(invalid) == before,"Invalid v1 database modified");
        fs::remove(invalid);
    }
}

void reject_foreign(const fs::path& dir) {
    auto p = dir / "foreign.db";
    auto unchanged = [&] {
        auto before = bytes(p);
        rejected([&]{ Store s(utf8(p)); });
        check(before == bytes(p),"Foreign file modified");
    };
    std::ofstream(p,std::ios::binary).close();
    unchanged();
    std::ofstream(p,std::ios::binary) << "[settings]\nexample=1\n";
    unchanged();
    p = dir / "version.db";
    { Store s(utf8(p)); }
    auto patch = [&](unsigned offset, char v) {
        std::fstream stream(p,std::ios::in|std::ios::out|std::ios::binary);
        stream.seekp(offset).put(v);
        check(stream.good(),"Cannot prepare version test");
    };
    patch(63,3);
    unchanged();
    patch(63,1); // v2 tables with a forged legacy header
    unchanged();
    patch(63,2);
    patch(68,0);
    unchanged();
    p = dir / "missing.db";
    std::ofstream(dir/"missing.db-wal",std::ios::binary) << "orphan";
    rejected([&]{ Store s(utf8(p)); });
    check(!fs::exists(p),"Orphan sidecar should block creation");
}

const Row latest[] = {{1,0,999,456,false,"after.txt"}};

void abrupt_child() {
    check(!fs::exists("wal-smoke.db"),"Child database already exists");
    legacy("wal-smoke.db");
    Store s("wal-smoke.db");
    const Row before[] = {{1,0,12,123,false,"before.txt"}};
    s.replace("root",7,before,first);
    s.apply(8,latest,{},second);
    check(fs::file_size("wal-smoke.db-wal") > 0,"Missing live WAL");
    // End the process with its SQLite connection open and committed frames in WAL.
    std::_Exit(0);
}

#ifndef _WIN32
fs::path executable;
#endif

void run_child(const fs::path& dir, const char* flag) {
#ifdef _WIN32
    std::array<wchar_t,32768> exe{};
    DWORD n = GetModuleFileNameW(nullptr,exe.data(),static_cast<DWORD>(exe.size()));
    check(n && n < exe.size(),"Cannot locate test executable");
    const std::string flags(flag);
    auto command = L"\"" + std::wstring(exe.data(),n) + L"\" " + std::wstring(flags.begin(),flags.end());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    check(CreateProcessW(exe.data(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,
                         nullptr,dir.c_str(),&si,&pi),"Could not start WAL writer");
    CloseHandle(pi.hThread);
    DWORD result = WaitForSingleObject(pi.hProcess,30000);
    DWORD code = 1;
    bool ok = result == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess,&code) && code == 0;
    CloseHandle(pi.hProcess);
#else
    auto pid = ::fork();
    check(pid >= 0,"Cannot fork store test");
    if (pid == 0) {
        if (::chdir(dir.c_str()) == 0)
            ::execl(executable.c_str(),executable.c_str(),flag,static_cast<char*>(nullptr));
        ::_exit(127);
    }
    int status{};
    pid_t result;
    do { result = ::waitpid(pid,&status,0); } while (result < 0 && errno == EINTR);
    bool ok = result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
    check(ok,"Store test child process failed");
}

void restart(const fs::path& dir) {
    run_child(dir,"--abrupt");
    check(fs::file_size(dir/"wal-smoke.db-wal") > 0,"WAL did not survive abrupt exit");
    Store s(utf8(dir/"wal-smoke.db"));
    run_child(dir,"--locked");
    verify(s,"root",9,latest,second);
}
} // namespace

int main(int argc,char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--abrupt") abrupt_child();
        if (argc == 2 && std::string_view(argv[1]) == "--locked") {
            check(fs::exists("wal-smoke.db"),"Missing lock test database");
            rejected([]{ Store s("wal-smoke.db"); });
            return 0;
        }
        check(argc == 1,"Unexpected test arguments");
#ifndef _WIN32
        executable = fs::absolute(argv[0]);
#endif
        Temp t;
        transactions(t.dir);
        bulk_replace(t.dir);
        component_names(t.dir);
        reject_foreign(t.dir);
        migration(t.dir);
        restart(t.dir);
        std::cout << "store tests passed (transactions, checkpoints, locking, v1 migration, foreign DB, WAL restart)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "store test failure: " << e.what() << '\n';
        return 1;
    }
}
