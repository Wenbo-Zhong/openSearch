// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine.hpp"
#include "watch.hpp"
#include "cli.hpp"
#include <charconv>
#include <chrono>
#include <iostream>
#include <stdexcept>

#ifndef OPENSEARCH_VERSION
#define OPENSEARCH_VERSION "unversioned"
#endif

namespace {
using namespace opens;
using Clock = std::chrono::steady_clock;
auto elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
}
void quote(std::string& line, std::string_view text) {
    static constexpr char hex[] = "0123456789abcdef";
    line += '"';
    for (unsigned char c : text) {
        if (c < 32) {
            line += "\\u00";
            line += hex[c>>4];
            line += hex[c&15];
        } else {
            if (c == '"' || c == '\\') line += '\\';
            line += char(c);
        }
    }
    line += '"';
}
void reply(const std::string& line) { std::cout << line << '\n' << std::flush; }
void error(const std::exception& ex) {
    std::string line = R"({"ok":false,"error":)";
    quote(line, ex.what());
    reply(line + "}");
}
std::size_t parse_limit(std::string_view s) {
    unsigned v = 0;
    auto [ptr,ec] = std::from_chars(s.data(), s.data()+s.size(), v);
    if (ec != std::errc{} || ptr != s.data()+s.size() || v > 1000000)
        throw std::invalid_argument("Expected limit in [0,1000000]");
    return v;
}
std::string status(Watch* w) {
    auto warning = w ? w->error() : std::string{};
    std::string line = w ? R"(,"watch":true)" : R"(,"watch":false)";
    line += R"(,"rescans":)" + std::to_string(w ? w->rescans() : 0);
    if (!warning.empty()) {
        line += R"(,"stale":true,"warning":)";
        quote(line,warning);
    } else line += R"(,"stale":false)";
    return line;
}
void stats(const Engine& db, Watch* w, Update batch, long long micros) {
    auto s = db.stats();
    using std::to_string;
    std::string line = R"({"ok":true,"generation":)" + to_string(s.generation)
        + R"(,"records":)" + to_string(s.records) + R"(,"folders":)" + to_string(s.folders)
        + R"(,"blocks":)" + to_string(s.blocks) + R"(,"record_bytes":)" + to_string(s.record_bytes)
        + R"(,"added":)" + to_string(batch.added) + R"(,"modified":)" + to_string(batch.modified)
        + R"(,"removed":)" + to_string(batch.removed) + R"(,"scanned":)" + to_string(batch.scanned)
        + R"(,"direct":)" + to_string(batch.direct)
        + R"(,"micros":)" + to_string(micros) + status(w) + "}";
    line.pop_back();
    line+=R"(,"backend":)"; quote(line,s.backend);
    line+=R"(,"storage":)"; quote(line,s.storage);
    line+=R"(,"mapped":)";
    line+=s.startup.mapped?"true":"false";
    line+=R"(,"ref_bytes":)"+to_string(s.ref_bytes)+R"(,"ref_pages":)"+to_string(s.ref_pages);
    auto& a=s.startup;
    line+=R"(,"startup":{"inspect_us":)"+to_string(a.inspect_us)
         +R"(,"decode_us":)"+to_string(a.decode_us)+R"(,"link_us":)"+to_string(a.link_us)
         +R"(,"order_us":)"+to_string(a.order_us)+R"(,"ref_us":)"+to_string(a.ref_us)
         +R"(,"child_us":)"+to_string(a.child_us)+R"(,"blocks_us":)"+to_string(a.blocks_us)+"}";
    auto& c=s.last_commit;
    line+=R"(,"last_commit":{"generation":)"+to_string(c.generation)
         +R"(,"start_us":)"+to_string(c.start_us)+R"(,"begin_us":)"+to_string(c.begin_us)
         +R"(,"scan_us":)"+to_string(c.scan_us)+R"(,"verify_us":)"+to_string(c.verify_us)
         +R"(,"commit_us":)"+to_string(c.commit_us)+R"(,"publish_us":)"+to_string(c.publish_us)
         +R"(,"prepare_us":)"+to_string(c.prepare_us)+R"(,"write_us":)"+to_string(c.write_us)
         +R"(,"flush_us":)"+to_string(c.flush_us)+R"(,"reused":)"+(c.reused ? "true" : "false")
         +R"(,"end_us":)"+to_string(c.end_us)+R"(,"events":)"+to_string(c.events)
         +R"(,"scanned":)"+to_string(c.scanned)+R"(,"added":)"+to_string(c.added)
         +R"(,"direct":)"+to_string(c.direct)
         +R"(,"modified":)"+to_string(c.modified)+R"(,"removed":)"+to_string(c.removed)+"}";
    line+=R"(,"mode":)"; quote(line,batch.mode);
    if (!s.fallback.empty()) { line+=R"(,"fallback":)";quote(line,s.fallback); }
    if (!batch.reason.empty()) { line+=R"(,"reason":)";quote(line,batch.reason); }
    line+=R"(,"mft_records":)"+to_string(batch.enumerated)+R"(,"usn_records":)"+to_string(batch.journal_records)
         +R"(,"journal":)"+to_string(s.checkpoint.journal)+R"(,"cursor":)"+to_string(s.checkpoint.cursor)+"}";
    reply(line);
}
void search(const Engine& db, Watch* w, std::string_view expression, std::size_t limit) {
    auto start = Clock::now();
    auto results = db.find(expression, limit);
    auto micros = elapsed(start);
    std::string line = R"({"ok":true,"generation":)" + std::to_string(results.generation)
        + R"(,"total":)" + std::to_string(results.total)
        + R"(,"micros":)" + std::to_string(micros) + status(w) + R"(,"paths":[)";
    bool first = true;
    for (auto& path : results.paths) {
        if (!first) line += ',';
        first = false;
        quote(line,path);
    }
    reply(line + "]}");
}

std::filesystem::path path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(),s.end()));
}
int run(const std::vector<std::string>& args) {
    const auto argc=args.size();
    auto cmd=argc>1 ? args[1] : "";
    if (argc==2 && cmd=="--version") {
        reply("openSearch " OPENSEARCH_VERSION " (GPL-3.0-or-later)"
#if OPENSEARCH_HAS_PCRE2
              " +PCRE2"
#else
              " -PCRE2"
#endif
        );
        return 0;
    }
    if (argc==2 && cmd=="--license") {
        reply("openSearch is licensed under the GNU General Public License, version 3 or later "
              "(GPL-3.0-or-later). It comes with ABSOLUTELY NO WARRANTY.\n"
              "See LICENSE and THIRD_PARTY.md in the distribution.");
        return 0;
    }
    if (cmd=="search" && (argc==4 || argc==5)) {
        Engine engine(path(args[2]));
        search(engine,nullptr,args[3],argc==5 ? parse_limit(args[4]) : 100);
        return 0;
    }
    bool serve=cmd=="serve", watch=false, force=false;
    BackendKind kind=BackendKind::directory;
    if (argc<4 || (!serve && cmd!="build" && cmd!="sync")) {
        std::string usage="opensearch build|sync|serve ROOT DB [--backend=directory|ntfs|auto] [--rebuild] [--watch (serve only)] | search DB EXPR [LIMIT]";
        if (cmd=="--help") {
            usage+="\n  --version | --license";
#if OPENSEARCH_HAS_PCRE2
            usage+="\n  regex:PATTERN matches original filenames (UTF-8, case insensitive)";
#endif
            reply(usage);
            return 0;
        }
        throw std::invalid_argument(usage);
    }
    for (std::size_t i=4;i<argc;++i) {
        auto& flag=args[i];
        if (flag=="--watch" && serve) watch=true;
        else if (flag=="--rebuild") force=true;
        else if (flag=="--backend=directory") kind=BackendKind::directory;
        else if (flag=="--backend=ntfs") kind=BackendKind::ntfs;
        else if (flag=="--backend=auto") kind=BackendKind::automatic;
        else throw std::invalid_argument("Unsupported option: "+flag);
    }
    auto start=Clock::now();
    Engine engine(path(args[3]),path(args[2]),kind);
    auto watcher = watch ? std::make_unique<Watch>(engine) : nullptr;
    auto batch = engine.sync(force);
    if (watcher) watcher->start();
    stats(engine,watcher.get(),batch,elapsed(start));
    if (!serve) return 0;
    std::string input;
    while (std::getline(std::cin,input)) {
        try {
            std::string_view line(input);
            if (line == "quit") { reply(R"({"ok":true})"); break; }
            if (line.starts_with("find\t")) {
                line.remove_prefix(5);
                auto pos = line.find('\t');
                if (pos == std::string_view::npos) throw std::invalid_argument("Expected find<TAB>limit<TAB>expression");
                search(engine,watcher.get(),line.substr(pos+1),parse_limit(line.substr(0,pos)));
            } else {
                auto t = Clock::now();
                Update u;
                if (line == "sync" || line=="rebuild") u = engine.sync(line=="rebuild");
                else if (line == "validate") engine.validate();
                else if (line != "stats") throw std::invalid_argument("Expected find, sync, rebuild, validate, stats or quit");
                stats(engine,watcher.get(),u,elapsed(t));
            }
        } catch (const std::exception& ex) { error(ex); }
    }
    return 0;
}
} // namespace

int opens_main(const std::vector<std::string>& args) {
    try { return run(args); }
    catch (const std::exception& ex) { error(ex); return 1; }
}
