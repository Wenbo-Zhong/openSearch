// SPDX-License-Identifier: GPL-3.0-or-later
// Link with query.cpp and either platform backend. Use --bench for timings.
#include "platform/unicode.hpp"
#include "query.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using View = std::string_view;

// Retain the original ASCII-only shortcut as the reference and timing baseline.
std::string original(View in) {
    std::string out;
    if (std::all_of(in.begin(), in.end(), [](unsigned char c) { return c < 0x80; })) {
        out.resize(in.size());
        for (std::size_t i = 0; i < in.size(); ++i) {
            const char c = in[i];
            out[i] = c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
        }
    } else {
        opens::detail::fold_non_ascii(in, out);
    }
    return out;
}

void check(View input) {
    if (opens::fold(input) != original(input))
        throw std::runtime_error("Incorrect fold for fallback or malformed UTF-8");
}

void exhaustive() {
    for (unsigned cp = 0; cp <= 127; ++cp) {
        std::string c(1, static_cast<char>(cp));
        for (unsigned offset = 0; offset < 16; ++offset) {
            check(std::string(offset, 'B') + c + std::string(16 - offset, 'Z'));
            check("中文" + c + "漢字");
        }
    }
    for (unsigned cp = 0x4e00; cp <= 0x9fff; ++cp) {
        const std::string c{static_cast<char>(0xe0 | (cp >> 12)),
                            static_cast<char>(0x80 | ((cp >> 6) & 63)),
                            static_cast<char>(0x80 | (cp & 63))};
        std::string platform;
        opens::detail::fold_non_ascii(c, platform);
        if (platform != c || opens::fold(c) != platform)
            throw std::runtime_error("Non-identity Han code point " + std::to_string(cp));
        check("A" + c + "名称-FILE.TXT");
    }
    for (View s : {"", "CAFÉ-报告", "İΣςß", "e\u0301", "ガかな", "한글", "🙂",
                   "中文\U00020000", "\u4dff", "\ua000", "\uf900", "\ufa10",
                   "\xe4", "\xe4\xb8", "\xe4\x80!", "\xe5\xff\x80",
                   "\xe9\xbf\x7f", "\x80", "\xc0\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80"}) {
        check(s);
        check("NAME汉字0123456789" + std::string(s));
    }
    for (unsigned byte = 0; byte <= 255; ++byte) {
        const char b = static_cast<char>(byte);
        check(std::string{b, '\xb8', '\x80'});
        check(std::string{'\xe4', b, '\x80'});
        check(std::string{'\xe9', '\xbf', b});
    }
    std::cout << "PASS 128 ASCII values, 20992 Han code points, mixed names and UTF-8 fallback\n";
}

using Clock = std::chrono::steady_clock;
using Names = std::vector<std::string>;

double measure(const Names& names, std::string (*fold)(View), std::size_t& sum) {
    const auto start = Clock::now();
    std::size_t local = 0;
    for (const auto& name : names) {
        const auto key = fold(name);
        local += key.size() + static_cast<unsigned char>(key[key.size()/2]);
    }
    const auto elapsed = Clock::now() - start;
    sum += local;
    return std::chrono::duration<double, std::nano>(elapsed).count() / names.size();
}

void benchmark(View label, View stem) {
    Names names;
    names.reserve(32768);
    for (unsigned i = 0; i < 32768; ++i)
        names.push_back(std::string(stem) + std::to_string(1000000+i) + ".TXT");
    std::size_t old_sum = 0, new_sum = 0;
    std::array<double, 9> before{}, after{};
    for (int i = -1; i < static_cast<int>(before.size()); ++i) {
        double old_ns, new_ns;
        if (i % 2) {
            old_ns = measure(names, original, old_sum);
            new_ns = measure(names, opens::fold, new_sum);
        } else {
            new_ns = measure(names, opens::fold, new_sum);
            old_ns = measure(names, original, old_sum);
        }
        if (i >= 0) {
            before[i] = old_ns;
            after[i] = new_ns;
        }
    }
    if (old_sum != new_sum) throw std::runtime_error("Different checksums");
    std::sort(before.begin(), before.end());
    std::sort(after.begin(), after.end());
    std::cout << label << " ns/name before=" << before[4] << " after=" << after[4]
              << " ratio=" << before[4]/after[4] << "x\n";
}
} // namespace

int main(int argc, char** argv) {
    try {
        exhaustive();
        if (argc == 2 && View(argv[1]) == "--bench") {
            benchmark("ASCII-short", "X");
            benchmark("ASCII", "Report-FINAL-Revision-");
            benchmark("Mixed", "Report-项目资料-Revision-");
            benchmark("Han", "项目资料年度报告更新记录");
            benchmark("Fallback", "Café-한글-Revision-");
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
