// SPDX-License-Identifier: GPL-3.0-or-later
#include "record.hpp"
#include "query.hpp"
#include "engine.hpp"

#include <array>
#include <cassert>
#include <chrono>
#include <memory_resource>
#include <string>

namespace {
using namespace opens;
using detail::Record;
constexpr Id boundary = Id(1) << 30;
constexpr Id four_gib = Id(1) << 32;
constexpr Id top = ~Id(0);
constexpr Id sizes[] = {0, 1, four_gib - 1, four_gib, top};

// Track exact request lengths and a guard after the tail, even for odd sizes.
struct Guard : std::pmr::memory_resource {
    std::size_t length = 0;
    alignas(Record) std::array<unsigned char, 65700> bytes{};
    void* do_allocate(std::size_t n, std::size_t alignment) override {
        assert(length == 0 && n < bytes.size() && alignment == alignof(Record));
        bytes[n] = 0xa5;
        length = n;
        return bytes.data();
    }
    void do_deallocate(void* p, std::size_t n, std::size_t) override {
        assert(p == bytes.data() && n == length && bytes[n] == 0xa5);
        length = 0;
    }
    bool do_is_equal(const memory_resource& rhs) const noexcept override { return this == &rhs; }
};

void exercise(Guard& pool, Id id, Id initial, bool folder, std::string_view name, std::string_view key) {
    const auto mask = trigram_mask(key);
    auto* r = Record::create(pool, id, initial, top, top-3, folder, name, key, mask);
    const auto suffix = id >= boundary ? 16 : folder || initial >= four_gib ? 8 : initial ? 4 : 0;
    const auto bytes = 36 + name.size() + (name == key ? 0 : key.size()) + suffix;
    assert(r->size() == initial && pool.length == bytes && r->directory == folder);
    for (auto value : sizes) {
        const auto before = r->size();
        const bool fits = suffix >= 8 || !value || (suffix == 4 && value < four_gib);
        assert(r->try_resize(value) == fits);
        assert(r->size() == (fits ? value : before));
        assert(r->id() == id && r->mtime == top && r->ref == top-3);
        assert(r->bytes() == bytes && r->mask == mask);
        assert(r->name() == name && r->key() == key);
    }
    std::destroy_at(r);
    pool.deallocate(r, bytes, alignof(Record));
}

// Simulate a 4 GiB transition without creating a huge or sparse file. The
// two names share a reference, so replacement must also preserve both aliases.
namespace fs = std::filesystem;
struct Model : FileSystemBackend {
    std::string path;
    Id size = 0;
    std::string_view name() const noexcept override { return "test"; }
    const std::string& root() const noexcept override { return path; }
    char separator() const noexcept override { return char(fs::path::preferred_separator); }
    std::unique_ptr<EventFeed> arm() const override { return {}; }
    void list(std::string_view rel, const EntrySink& emit) override {
        if (rel.empty()) {
            emit({"dir", 0, 10, true, 71});
            emit({"root.txt", size, 11, false, 72});
        } else {
            assert(rel == "dir");
            emit({"nested.txt", size, 11, false, 72});
        }
    }
};

void transitions() {
    auto temp = fs::temp_directory_path()/("opens-record-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(temp)) throw std::runtime_error("Test directory exists");
    auto root = temp/"tree";
    fs::create_directory(root);
    auto db = temp/"test.osb";
    {
        auto model = std::make_unique<Model>();
        auto* fs_model = model.get();
        auto raw = root.u8string();
        model->path.assign(raw.begin(), raw.end());
        Engine index(db, std::move(model));
        assert(index.sync().added == 3);
        for (Id n : {Id(1), four_gib-1, four_gib, Id(0), four_gib+1}) {
            fs_model->size = n;
            auto result = index.sync();
            assert(result.modified == 2 && !result.added && !result.removed);
            index.validate();
            assert(index.find("file: size:" + std::to_string(n), 2).total == 2);
        }
    }
    {
        Engine offline(db);
        offline.validate();
        assert(offline.find("file: size:4294967297", 2).total == 2);
    }
    fs::remove_all(temp);
}
} // namespace

int main() {
    Guard pool;
    Record root;
    assert(root.id() == 0 && root.size() == 0 && root.name().empty() && root.key().empty());
    std::string scratch;
    for (const std::string name : {"x", "aBc", "资料-id0000050.json", "café", "\xcc\x81"}) {
        fold_record(name, scratch);
        assert(scratch == fold(name));
        for (Id id : {Id(1), boundary-1, boundary, four_gib-1, top})
            for (Id size : sizes)
                for (bool dir : {false, true})
                    exercise(pool, id, size, dir, name, scratch);
    }
    std::string longest(32767, 'a');
    exercise(pool, top, top, true, longest, std::string(32767,'A'));
    auto rejects = [&](std::string_view name, std::string_view key) {
        try {
            Record::create(pool, 1, 2, 3, 4, false, name, key, 0);
            assert(false);
        } catch (const std::runtime_error&) { assert(!pool.length); }
    };
    rejects("", "");
    longest += 'a';
    rejects(longest, "");
    rejects("x", longest);
    transitions();
}
