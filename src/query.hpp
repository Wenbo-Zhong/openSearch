// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace opens {

// Normalized UTF-8 search key. Keep the original name for display and identity.
std::string fold(std::string_view utf8);
// Reuse a writer's buffer across records. utf8 may not refer to scratch.
void fold_record(std::string_view utf8, std::string& scratch);
std::uint32_t trigram_mask(std::string_view folded_name) noexcept;
std::uint64_t quad_mask(std::string_view folded_name) noexcept;

class Query {
public:
    // Own one scratch object per scan worker. Never share it concurrently.
    class Workspace {
        friend class Query;
        struct Data;
        std::unique_ptr<Data> data;
    public:
        Workspace();
        ~Workspace();
    };
    // Use the indexed paths' separator. POSIX names may contain a literal backslash.
    explicit Query(std::string_view expression, char separator = '\\');
    [[nodiscard]] bool needs_path() const noexcept { return path_; }
    [[nodiscard]] std::uint64_t required_quads() const noexcept { return quads_; }
    [[nodiscard]] bool candidate_block_entry(std::uint64_t value) const noexcept {
        return (value & quads_) == quads_;
    }
    [[nodiscard]] bool matches_name(std::string_view key, bool directory, std::uint64_t size) const;
    // Regex terms require the unmodified filename, including its accents.
    [[nodiscard]] bool matches_name(std::string_view key, bool directory, std::uint64_t size,
                                    std::string_view name) const;
    [[nodiscard]] bool matches_name(std::string_view key, bool directory, std::uint64_t size,
                                    std::string_view name, Workspace& scratch) const;
    [[nodiscard]] bool matches_path(std::string_view path, bool directory) const {
        return !path_ || check_paths(path,directory,path_start_);
    }
    [[nodiscard]] bool candidate(std::uint32_t mask) const noexcept {
        return (mask & required_) == required_;
    }

    // folded_name must be fold(name). full_path may be empty when !needs_path().
    [[nodiscard]] bool matches(std::string_view name, std::string_view folded_name,
                               std::string_view full_path, bool directory,
                               std::uint64_t size) const;

private:
    enum class Field { name, path, extension, size, regex };
    enum class Kind { both, file, folder };
    enum class Comparison { equal, unequal, less, less_equal, greater, greater_equal, range };
    struct Pattern;
    struct Term {
        Field field = Field::name;
        Kind kind = Kind::both;
        bool exclude = false;
        bool glob = false;
        std::string text;
        std::vector<std::string> extensions;
        std::shared_ptr<const Pattern> pattern;
        Comparison comparison = Comparison::equal;
        std::uint64_t first = 0, last = 0;
        bool accepts(bool directory) const noexcept;
        bool search(std::string_view text) const noexcept;
    };

    static void parse_size(std::string_view value, Term& term);
    static bool check_size(const Term& term, std::uint64_t size) noexcept;
    bool check_paths(std::string_view full_path, bool directory, std::size_t start) const;
    std::vector<Term> terms_;
    std::uint32_t required_ = 0;
    std::uint64_t quads_ = 0;
    std::size_t path_start_ = 0;
    bool path_ = false, regex_ = false;
};

} // namespace opens
