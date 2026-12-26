// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "backend.hpp"

#include <cstring>
#include <limits>
#include <memory_resource>
#include <stdexcept>

namespace opens::detail {

// The root has length zero and no tail. All other entries are one allocation:
// [fixed header][tagged ID][original UTF-8][optional key][optional metadata].
// Tag and suffix are copied as bytes, so an odd name length is safe on ARM.
struct Record {
    Id mtime = 0, ref = 0;
    Record* parent = nullptr;
    std::uint32_t mask = 0;
    std::uint16_t length : 15 = 0;
    std::uint16_t directory : 1 = 1;
    std::uint16_t extra : 15 = 0;
    std::uint16_t separate : 1 = 0;

private:
    // The upper two bits encode the trailing payload, leaving 30 ID bits.
    // 00: implicit zero size, 01: 32-bit size, 10: 64-bit size,
    // 11: 64-bit size followed by a full-width 64-bit ID.
    using Word = std::uint32_t;
    static constexpr Word small = Word{1} << 30;
    static constexpr Word large = Word{2} << 30;
    static constexpr Word wide = Word{3} << 30;
    static constexpr Word id_mask = small - 1;
    static constexpr Word max_small = std::numeric_limits<Word>::max();
    static Word encode(Id id, Id size, bool directory) noexcept {
        if (id > id_mask) return wide;
        // Reserve a mutable wide size for directories. Their addresses must
        // stay fixed because descendant records hold direct parent pointers.
        const Word tag = directory || size > max_small ? large : size ? small : 0;
        return tag | Word(id);
    }
    static std::size_t suffix_bytes(Word tag) noexcept {
        return tag < small ? 0 : tag < large ? 4 : tag < wide ? 8 : 16;
    }
    const char* tail() const noexcept { return reinterpret_cast<const char*>(this + 1); }
    const char* suffix() const noexcept { return tail() + sizeof(Word) + length + extra; }
    char* suffix() noexcept {
        return reinterpret_cast<char*>(this + 1) + sizeof(Word) + length + extra;
    }
    template<class T> static T get(const char* p) noexcept {
        T value;
        std::memcpy(&value, p, sizeof value);
        return value;
    }
    Word tag() const noexcept { return length ? get<Word>(tail()) : 0; }
    void write_size(Word t, Id n) noexcept {
        if (t >= large) {
            std::memcpy(suffix(), &n, sizeof n);
        } else if (t >= small) {
            auto narrow = Word(n);
            std::memcpy(suffix(), &narrow, sizeof narrow);
        }
    }

public:
    Id id() const noexcept {
        const Word t = tag();
        return t < wide ? t & id_mask : get<Id>(suffix() + sizeof(Id));
    }
    Id size() const noexcept {
        const Word t = tag();
        if (t < small) return 0;
        return t < large ? get<Word>(suffix()) : get<Id>(suffix());
    }
    // Returns false without mutation if growing a file needs a larger record.
    bool try_resize(Id n) noexcept {
        const Word t = tag();
        if (t < small) return n == 0;
        if (t < large && n > max_small) return false;
        write_size(t, n);
        return true;
    }
    std::string_view name() const noexcept {
        if (!length) return {};
        return {tail() + sizeof(Word), length};
    }
    std::string_view key() const noexcept {
        return separate ? std::string_view(name().data() + length, extra) : name();
    }
    std::size_t bytes() const noexcept {
        return sizeof(Record) + (length ? sizeof(Word) + length + extra + suffix_bytes(tag()) : 0);
    }
    static Record* create(std::pmr::memory_resource& pool, Id id, Id size, Id mtime, Id ref,
                          bool directory, std::string_view name, std::string_view key,
                          Word mask) {
        if (name.empty() || name.size() > 32767 || key.size() > 32767)
            throw std::runtime_error("Invalid name or folded key length");
        const bool different = key != name;
        const auto extra = different ? key.size() : 0;
        const Word t = encode(id, size, directory);
        const auto n = sizeof(Record) + sizeof(Word) + name.size() + extra + suffix_bytes(t);
        auto* mem = pool.allocate(n, alignof(Record));
        auto* rec = std::construct_at(static_cast<Record*>(mem),
            Record{mtime, ref, nullptr, mask, std::uint16_t(name.size()), directory,
                   std::uint16_t(extra), different});
        auto* p = reinterpret_cast<char*>(rec + 1);
        std::memcpy(p, &t, sizeof t);
        p += sizeof t;
        std::memcpy(p, name.data(), name.size());
        if (extra) std::memcpy(p + name.size(), key.data(), extra);
        rec->write_size(t, size);
        if (t >= wide) std::memcpy(p + name.size() + extra + sizeof(Id), &id, sizeof id);
        return rec;
    }
};
static_assert(sizeof(Record) == 32);

} // namespace opens::detail
