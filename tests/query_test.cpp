// SPDX-License-Identifier: GPL-3.0-or-later
#include "query.hpp"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
int checks = 0;
void verify(bool ok, int line) {
    ++checks;
    if (!ok) throw std::runtime_error("query test failed at line " + std::to_string(line));
}
#define CHECK(x) verify((x), __LINE__)

bool match(std::string_view expression, std::string_view name, bool folder = false,
           std::uint64_t size = 0, std::string_view path = {}, char separator = '\\') {
    opens::Query query(expression, separator);
    auto folded = opens::fold(name);
    auto exact = query.matches(name, folded, path, folder, size);
    if (exact && !query.candidate(opens::trigram_mask(folded)))
        throw std::runtime_error("trigram prefilter lost a match");
    if (exact && !query.candidate_block_entry(opens::quad_mask(folded)))
        throw std::runtime_error("four-byte prefilter lost a match");
    return exact;
}

void invalid(std::string_view expression, char separator = '\\') {
    try {
        const opens::Query unused(expression, separator);
    } catch (const std::invalid_argument&) {
        CHECK(true);
        return;
    }
    CHECK(false);
}

void test_search() {
    CHECK(opens::fold("A_B.C") == "a_b.c");
    CHECK(opens::fold("Été Ω 图") == "ete ω 图");
    CHECK(opens::fold("CAFÉ") == opens::fold("Cafe\u0301"));
    CHECK(opens::fold("한글") == "한글");
    CHECK(opens::fold("カ\u3099") == "ガ");
    CHECK(opens::fold("Iİ Σςσ") == "ii σσσ");
    CHECK(opens::fold("\u0301").empty());
    CHECK(opens::fold(std::string(4096, 'A') + "É") == std::string(4096, 'a') + "e");
    CHECK(match("", "a"));
    CHECK(match("  \t ", "a"));
    CHECK(match("cap !!", "CAP"));
    CHECK(match("\"!hi\"", "!Hi"));
    CHECK(match("图 CAFÉ", "cafe 资料图.txt"));
    CHECK(match("a b", "bA"));
    CHECK(!match("a b", "a"));
    CHECK(match("\"a b\"", "B A B"));
    CHECK(!match("\"a b\"", "a-b"));
    CHECK(match("notes !old", "New NOTES.md"));
    CHECK(!match("notes !\"old file\"", "Notes OLD file.md"));
    CHECK(match("FiLe:abc", "abc.txt"));
    CHECK(!match("file:", "name", true));
    CHECK(match("folder:\"a b\"", "A B", true));
    CHECK(!match("dir:", "abc.txt"));
    CHECK(match("!folder:abc", "abc.txt"));
    CHECK(match("file: ext:.md;txt", "报告.TXT"));
    CHECK(match("ext:*.jpg,jpeg", "demo.Jpeg"));
    CHECK(!match("ext:gz", "a.gz", true));
    CHECK(match("ext:gz", "a.tar.gz"));
    CHECK(match("ext:", ".env"));
    CHECK(!match("ext:env", ".env"));
    CHECK(match("ext:inI", ".test.ini"));
    CHECK(!match("!ext:exe;com", "sample.Exe"));
}

void test_paths() {
    CHECK(!opens::Query("file: ext:md size:>20").needs_path());
    CHECK(opens::Query(R"(folder:logs/档案)").needs_path());
    CHECK(opens::Query("!path:temp").needs_path());
    const auto path = R"(D:\我的 笔记\Café\报告.txt)";
    CHECK(match("path:\"我的 笔记\" path:cafe ext:txt", "报告.txt", false, 1, path));
    CHECK(match(R"(path:*笔记\cafe\??.txt)", "报告.txt", false, 1, path));
    CHECK(match("cafe/报告", "报告.txt", false, 1, path));
    CHECK(!match("!path:笔记", "报告.txt", false, 1, path));
    CHECK(!match("笔记", "报告.txt", false, 1, path));
    const std::string long_path = std::string(8192, 'a') + path;
    CHECK(match("path:CAFÉ *.txt", "报告.txt", false, 1, long_path));
    CHECK(!match("!folder:path:abc path:笔记", "报告.txt", true, 1, "ABC笔记"));
    CHECK(match("!folder:path:abc path:笔记", "报告.txt", false, 1, "ABC笔记"));
}

void test_posix_paths() {
    const auto name = R"(a\图.txt)";
    const auto full = R"(/home/我的 文件/Café/a\图.txt)";
    CHECK(opens::Query(name).needs_path());
    CHECK(!opens::Query(name, '/').needs_path());
    CHECK(opens::Query("cafe/a", '/').needs_path());
    CHECK(opens::Query(R"(path:a\图)", '/').needs_path());
    CHECK(match(name, name, false, 0, {}, '/'));
    CHECK(match(R"(a\?.txt)", name, false, 0, {}, '/'));
    CHECK(match(R"(CAFÉ/a\图 ext:txt)", name, false, 0, full, '/'));
    CHECK(match(R"(path:*/cafe/a\?.txt)", name, false, 0, full, '/'));
    CHECK(!match("a/图", name, false, 0, full, '/'));
    CHECK(!match(R"(path:cafe\a)", name, false, 0, full, '/'));
    CHECK(!match(R"(!path:a\图)", name, false, 0, full, '/'));
    CHECK(!match("!cafe/a", name, false, 0, full, '/'));
    CHECK(match(R"(!cafe\a)", name, false, 0, full, '/'));
    invalid("foo", ':');
}

void test_globs() {
    CHECK(match("*.txt", "🙂.txt"));
    CHECK(!match("?.txt", "🙂好.txt"));
    CHECK(match("??.txt", "🙂好.txt"));
    CHECK(match("?.txt", "한.txt"));
    CHECK(match("?.txt", "e\u0301.txt"));
    CHECK(match("*.?x?", "a.b.txT"));
    CHECK(!match("a*e", "xa123e"));
    CHECK(!match("*a?b*", "a中🦊b"));
    CHECK(match("*a?b*", "a中🦊ba好b"));
    CHECK(match("a**?b*", "a中b"));
    CHECK(match("*", ""));
    CHECK(!match("?", ""));
    std::string stars(2048, '*');
    CHECK(!match(stars+"z", std::string(1024,'x')));
}

void test_regex() {
    // A normal quoted Windows path ending in a separator retains the slash.
    CHECK(match(R"(path:"D:\Logs\" ext:txt)", "a.txt", false, 0, R"(D:\Logs\a.txt)"));
    CHECK(match("path:regex:foo", "regex:foo", false, 0, "/tmp/regex:foo", '/'));
#if OPENSEARCH_HAS_PCRE2
    CHECK(!opens::Query(R"(regex:\d+\.(txt|log)$)").needs_path());
    CHECK(match(R"(ReGeX:\d+\.(txt|log)$)", "item-023.TXT"));
    CHECK(!match(R"(regex:\d+\.(txt|log)$)", "item-023.jpg"));
    CHECK(match(R"(regex:^(\D+)-(\d+)\.\1$)", "Foo-32.foo"));
    CHECK(match(R"(regex:^café$)", "CAFÉ"));
    CHECK(!match(R"(regex:^cafe$)", "CAFÉ")); // regex retains accents
    CHECK(!match(R"(regex:(?-i)^demo$)", "Demo"));
    CHECK(match(R"(file:regex:"^年度 报告\p{Nd}{2}\.pdf$" !regex:old ext:pdf)",
                "年度 报告12.PDF"));
    CHECK(match(R"(regex:^hello\ world$)", "hello world"));
    CHECK(match(R"(regex:"^a\"b$")", "a\"b", false, 0, {}, '/'));
    CHECK(match(R"(regex:"^a\\b$")", R"(a\b)", false, 0, {}, '/'));
    CHECK(match(R"("file:regex:^two words$")", "TWO words"));
    CHECK(match(R"(folder:regex:^.$)", "🙂", true));
    CHECK(!match(R"(dir:regex:^.$)", "🙂"));
    CHECK(!match(R"(file:regex:.+)", "Dir", true));
    CHECK(match(R"(!file:regex:.+)", "Dir", true));
    CHECK(!match(R"(!regex:\.tmp$)", "2026.tmp"));
    CHECK(match(R"(ext:txt regex:^\p{L}+ !regex:backup path:notes size:>1)",
                "Résumé.txt", false, 2, R"(D:\Notes\Résumé.txt)"));
    CHECK(!match(R"(regex:notes)", "data.txt", false, 2, R"(D:\Notes\data.txt)"));
    CHECK(match("regex:^$", ""));
    invalid("regex:");
    invalid("regex:\"\"");
    invalid("!regex:(");
    invalid(R"(file:regex:"unterminated)");
    invalid("regex:\\");
    invalid("regex:" + std::string(1, char(0xff)));
    invalid("regex:" + std::string(4097,'a'));
    invalid("regex:" + std::string(65,'(') + "x" + std::string(65,')'));
    std::string many;
    for (unsigned i=0;i<17;++i) many+="regex:ab ";
    invalid(many);
    bool limit=false;
    try {
        (void)match(R"(!regex:(*LIMIT_MATCH=1)^(a|aa)+$)", "aaaaaaaaaaaaaaaaa!");
    } catch (const std::runtime_error& ex) {
        limit=std::string_view(ex.what()).find("limit")!=std::string_view::npos;
    }
    CHECK(limit);
    // Cheap filters are evaluated before potentially expensive patterns.
    CHECK(!match(R"(regex:(*LIMIT_MATCH=1)^(a|aa)+$ ext:exe)", "aaaaaaaaaaaaaaaaa!"));

    const opens::Query shared(R"(regex:^(图)(\d+)\.\1$ !regex:^图0)");
    std::atomic<bool> ok{true};
    std::vector<std::thread> workers;
    for (int i=0;i<4;++i) {
        workers.emplace_back([&] {
            opens::Query::Workspace scratch;
            for (int j=0;j<500;++j) {
                if (!shared.matches_name("图2.图",false,0,"图2.图") ||
                    shared.matches_name("图0.图",false,0,"图0.图") ||
                    !shared.matches_name("图2.图",false,0,"图2.图",scratch) ||
                    shared.matches_name("图0.图",false,0,"图0.图",scratch)) ok=false;
            }
        });
    }
    for (auto& w:workers) w.join();
    CHECK(ok.load());
#else
    for (auto expr : {"regex:abc", "!file:regex:abc"}) {
        bool disabled=false;
        try {
            opens::Query unused(expr);
        } catch (const std::invalid_argument& ex) {
            disabled=std::string_view(ex.what()).find("PCRE2")!=std::string_view::npos;
        }
        CHECK(disabled);
    }
#endif
}

void test_size() {
    CHECK(match("size:0", "a"));
    CHECK(!match("size:0", "x", true));
    CHECK(match("size:>=1KB size:<1.5MiB", "x", false, 1024));
    CHECK(!match("size:>1k", "x", false, 1024));
    CHECK(match("size:!=5", "x", false, 0));
    CHECK(match("size:<=1.5k", "x", false, 1536));
    CHECK(match("size:=1.5KiB", "x", false, 1536));
    CHECK(match("size:1K..5K", "x", false, 5120));
    CHECK(!match("size:1K..5K", "x", false, 5121));
    CHECK(match("size:18446744073709551615", "x", false, UINT64_MAX));
    CHECK(match("size:1.5EiB", "x", false, (UINT64_C(3) << 59)));
    for (const char* s : {"size:", "size:1bad", "size:>=", "size:-1", "size:1..",
                          "size:2..1", "size:1.0.0", "size:18446744073709551616",
                          "size:16EiB", "size:2...3", "!", "path:", "\"missing"}) invalid(s);
}

void test_threads() {
    const opens::Query q("path:cafe !path:trash *.txt");
    std::atomic<bool> ok{true};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&] {
            for (int i = 0; i < 500; ++i) {
                if (!q.matches("a.TXT","a.txt",R"(D:\Café\a.TXT)",false,1) ||
                    q.matches("a.TXT","a.txt",R"(D:\Café\TRASH\a.TXT)",false,1))
                    ok.store(false);
            }
        });
    }
    for (auto& w : workers) w.join();
    CHECK(ok.load());
}
} // namespace

int main() {
    try {
        test_search();
        test_paths();
        test_posix_paths();
        test_globs();
        test_regex();
        test_size();
        test_threads();
        std::cout << "Query checks passed: " << checks << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
