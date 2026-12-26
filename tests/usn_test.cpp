// SPDX-License-Identifier: GPL-3.0-or-later
#include "usn.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using opens::UsnEntry;
using opens::UsnStream;
using opens::parse_usn_batch;
using Bytes = std::vector<std::byte>;
constexpr auto journal = UsnStream::journal;
constexpr auto mft = UsnStream::mft;
constexpr std::uint64_t ref = 0xfedc000001238877ull;
constexpr std::uint64_t parent = 0x1155000012345678ull;
constexpr std::uint64_t start = 0x100000108ull;
constexpr std::uint64_t high = 1ull << 63;

void check(bool ok) {
    if (!ok) throw std::runtime_error("USN parser test failure");
}

void put(Bytes& bytes, std::size_t pos, std::uint64_t v, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        bytes.at(pos + i) = std::byte((v >> (8 * i)) & 255);
}

Bytes prefix(std::uint64_t next) {
    Bytes b(8);
    put(b, 0, next, 8);
    return b;
}

// Deliberately fill padding and unused fields. Names have no terminating zero.
std::size_t append(Bytes& b, std::uint64_t usn, std::u16string_view name,
                   std::uint32_t reason, unsigned offset = 60) {
    const auto pos = b.size();
    const auto n = (offset + name.size() * 2 + 7) / 8 * 8;
    b.resize(pos + n, std::byte{0xcc});
    put(b, pos, n, 4);
    put(b, pos + 4, 2, 2);
    put(b, pos + 6, offset != 60, 2);
    put(b, pos + 8, ref, 8);
    put(b, pos + 16, parent, 8);
    put(b, pos + 24, usn, 8);
    put(b, pos + 40, reason, 4);
    put(b, pos + 52, 0x410, 4);
    put(b, pos + 56, name.size() * 2, 2);
    put(b, pos + 58, offset, 2);
    for (std::size_t i = 0; i < name.size(); ++i)
        put(b, pos + offset + i * 2, name[i], 2);
    return pos;
}

void rejects(std::span<const std::byte> b, UsnStream kind = journal,
             std::uint64_t cursor = start, std::string_view message = {}) {
    bool called = false;
    try {
        parse_usn_batch(b, kind, cursor, [&](const UsnEntry&) { called = true; });
    } catch (const std::runtime_error& e) {
        check(!called && std::string_view(e.what()).find(message) != std::string_view::npos);
        return;
    }
    throw std::runtime_error("Unexpectedly accepted invalid USN batch");
}

void valid_batches() {
    auto data = prefix(start + 1024);
    append(data, start, u"a\u00e9\u4e2d\U0001f600", 0x1000);
    append(data, start + 512, u"new", 0x80002000u, 66);
    data.insert(data.begin(), std::byte{}); // Misaligned input address.
    const auto input = std::span(data).subspan(1);
    std::vector<UsnEntry> rows;
    const auto accept = [&](const UsnEntry& row) { rows.push_back(row); };
    check(parse_usn_batch(input, journal, start, accept) == start + 1024);
    check(rows.size() == 2 && rows[0].ref == ref && rows[0].parent == parent);
    check(rows[0].attributes == 0x410 && rows[0].reason == 0x1000);
    check(rows[0].usn == start && rows[1].usn == start + 512);
    check(rows[0].name == "a\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80");
    check(rows[1].name == "new" && rows[1].reason == 0x80002000u);

    rows.clear();
    check(parse_usn_batch(prefix(start), journal, start, accept) == start);
    check(parse_usn_batch(prefix(start + 16), journal, start, accept) == start + 16);
    check(parse_usn_batch(prefix(17), mft, 0, accept) == 17);
    check(rows.empty());

    // MFT order is unrelated to USN order. The root itself may be named ".".
    auto records = prefix(132);
    append(records, start + 2000, u".", 0);
    append(records, 0, std::u16string(255, u'z'), 0);
    check(parse_usn_batch(records, mft, 17, accept) == 132);
    check(rows.size() == 2 && rows[0].name == "." && rows[1].name.size() == 255);
    rows.clear();
    auto second=append(records,0,u"ordinary.txt",0);
    put(records,second+52,0x20u,4);
    check(parse_usn_batch(records,opens::UsnStream::mft_edges,17,accept)==132);
    check(rows.size()==3 && rows[1].name.size()==255 && rows[2].name.empty());

    unsigned calls = 0;
    try {
        parse_usn_batch(input, journal, start, [&](const UsnEntry&) {
            ++calls;
            throw std::logic_error("cancel");
        });
        check(false);
    } catch (const std::logic_error& e) {
        check(std::string_view(e.what()) == "cancel" && calls == 1);
    }
}

void damaged_batches() {
    rejects(prefix(0), mft, 0);
    rejects(prefix(12), mft, 13);
    rejects(prefix(high));
    rejects(prefix(start - 8));
    auto b = prefix(start + 512);
    append(b, start, u"old", 0x1000);
    const auto pos = append(b, start + 256, u"ab", 0x2000);
    for (std::size_t i = 0; i < b.size(); ++i)
        if (i != 8 && i != pos) rejects(std::span(b).first(i));
    auto corrupt = [&](std::size_t field, std::uint64_t value, unsigned width,
                       std::string_view message = {}) {
        auto bytes = b;
        put(bytes, pos + field, value, width);
        rejects(bytes, journal, start, message);
    };
    for (auto n : {0u, 56u, 63u, 72u, 0xffffffffu}) corrupt(0, n, 4);
    corrupt(4, 3, 2, "USN_RECORD_V3");
    corrupt(4, 4, 2, "USN_RECORD_V4");
    corrupt(24, high, 8);
    corrupt(24, start - 1, 8);
    corrupt(24, start, 8);
    corrupt(24, start + 512, 8);
    for (auto length : {0, 3, 6, 65534}) corrupt(56, length, 2);
    for (auto offset : {0, 58, 61, 62, 64, 65534}) corrupt(58, offset, 2);
    for (auto c : {0, 47, 92, 0xd800, 0xdc00}) corrupt(60, c, 2);
    corrupt(62, 0xd800, 2);
    put(b, 0, start, 8);
    rejects(b);
}
} // namespace

int main() {
    valid_batches();
    damaged_batches();
    std::cout << "USN passed: MFT and journal cursors, V2 fields, Unicode, damaged batches\n";
}
