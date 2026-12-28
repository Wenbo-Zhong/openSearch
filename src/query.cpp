// SPDX-License-Identifier: GPL-3.0-or-later
#include "query.hpp"

#include "platform/unicode.hpp"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cstring>
#include <limits>
#include <memory>
#include <memory_resource>
#include <utility>
#include <stdexcept>
#include <system_error>

#if OPENSEARCH_HAS_PCRE2
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#endif

namespace opens {
namespace {
using View = std::string_view;

#if OPENSEARCH_HAS_PCRE2
std::string pattern_error(int error) {
    PCRE2_UCHAR message[256];
    const int n=pcre2_get_error_message(error,message,sizeof(message));
    return n<0 ? "PCRE2 error "+std::to_string(error)
               : std::string(reinterpret_cast<const char*>(message),static_cast<std::size_t>(n));
}

// A shared Query owns immutable code. Each worker has its own bounded
// interpreter workspace. A single output pair suffices for a yes/no search.
struct RegexWorkspace {
    std::unique_ptr<pcre2_match_context,decltype(&pcre2_match_context_free)> context{
        pcre2_match_context_create(nullptr),pcre2_match_context_free};
    std::unique_ptr<pcre2_match_data,decltype(&pcre2_match_data_free)> data{
        pcre2_match_data_create(1,nullptr),pcre2_match_data_free};
    RegexWorkspace() {
        if (!context || !data) throw std::bad_alloc();
        if (pcre2_set_match_limit(context.get(),50000) ||
            pcre2_set_depth_limit(context.get(),256) ||
            pcre2_set_heap_limit(context.get(),1024))
            throw std::runtime_error("failed to set regex match limits");
    }
};
#endif

template<class String>
void fold_into(View in, String& out) {
    if (in.size() > INT_MAX) throw std::length_error("search key too long");
    out.resize(in.size());
    std::size_t i = 0;
    // Lowercase eight ASCII bytes at once. Adding 128-'A' and 128-('Z'+1)
    // differs in the high bit only for A..Z. ASCII lanes cannot carry.
    constexpr std::uint64_t ones = 0x0101010101010101ULL;
    constexpr auto high = ones * 128;
    while (in.size() - i >= 8) {
        std::uint64_t x;
        std::memcpy(&x, in.data() + i, sizeof x);
        if (x & high) break;
        const auto upper = ((x + ones * (128 - 'A')) ^ (x + ones * (127 - 'Z'))) & high;
        x |= upper >> 2;
        std::memcpy(out.data() + i, &x, sizeof x);
        i += sizeof x;
    }
    while (i < in.size()) {
        const auto c = static_cast<unsigned char>(in[i]);
        if (c < 0x80) {
            out[i++] = static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
            continue;
        }
        // U+4E00..U+9FFF are unchanged by NFD, mark removal, NFC and lowercase.
        // Require exact UTF-8 (E4 B8 80 through E9 BF BF). All other sequences
        // need the full original string, including any preceding ASCII base.
        if (c >= 0xe4 && c <= 0xe9 && in.size() - i >= 3) {
            const auto b = static_cast<unsigned char>(in[i+1]);
            const auto d = static_cast<unsigned char>(in[i+2]);
            if (b >= (c == 0xe4 ? 0xb8 : 0x80) && b <= 0xbf && (d & 0xc0) == 0x80) {
                std::memcpy(out.data() + i, in.data() + i, 3);
                i += 3;
                continue;
            }
        }
        detail::fold_non_ascii(in, out);
        return;
    }
}

bool whitespace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

bool take(View& word, View prefix) noexcept {
    if (!word.starts_with(prefix)) return false;
    word.remove_prefix(prefix.size());
    return true;
}

// Both arguments are folded UTF-8. Match literal bytes inline. A retry
// after '*' starts at the next scalar boundary, never a continuation byte.
std::size_t next_scalar(View text, std::size_t pos) noexcept {
    ++pos;
    while (pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xc0) == 0x80)
        ++pos;
    return pos;
}

bool wildcard(View text, View pattern) noexcept {
    std::size_t i = 0, j = 0, retry = 0, star = View::npos;
    while (i < text.size()) {
        if (j < pattern.size() && pattern[j] == '*') {
            star = ++j;
            retry = i;
            if (j == pattern.size()) return true;
        } else if (j < pattern.size() && pattern[j] == '?') {
            i = next_scalar(text, i);
            ++j;
        } else if (j < pattern.size() && text[i] == pattern[j]) {
            ++i;
            ++j;
        } else if (star != View::npos) {
            i = retry = next_scalar(text, retry);
            j = star;
        } else {
            return false;
        }
    }
    while (j < pattern.size() && pattern[j] == '*') ++j;
    return j == pattern.size();
}

[[noreturn]] void bad_size() {
    throw std::invalid_argument("invalid size: expected bytes or a binary unit such as 1.5MiB");
}

std::uint64_t size_bytes(View value) {
    std::uint64_t whole = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), whole);
    if (result.ec != std::errc{}) bad_size();
    value.remove_prefix(static_cast<std::size_t>(result.ptr - value.data()));
    std::uint64_t fraction = 0, denominator = 1;
    if (take(value, ".")) {
        while (!value.empty() && value.front() >= '0' && value.front() <= '9') {
            if (denominator == 1'000'000) bad_size();
            fraction = fraction * 10 + (value.front() - '0');
            denominator *= 10;
            value.remove_prefix(1);
        }
        if (denominator == 1) bad_size();
    }
    std::uint64_t factor = 1;
    if (!value.empty() && value != "b") {
        const auto power = View("kmgtpe").find(value.front());
        if (power == View::npos) bad_size();
        value.remove_prefix(1);
        if (!value.empty() && value != "b" && value != "ib") bad_size();
        factor <<= 10 * (power + 1);
    }
    // Evaluate the fractional part without overflowing fraction * factor.
    const auto part = (factor / denominator) * fraction +
                      ((factor % denominator) * fraction) / denominator;
    if (whole > (std::numeric_limits<std::uint64_t>::max() - part) / factor) bad_size();
    return whole * factor + part;
}

} // namespace

struct Query::Workspace::Data {
#if OPENSEARCH_HAS_PCRE2
    RegexWorkspace regex;
#endif
};
Query::Workspace::Workspace() = default;
Query::Workspace::~Workspace() = default;

#if OPENSEARCH_HAS_PCRE2
struct Query::Pattern {
    std::unique_ptr<pcre2_code,decltype(&pcre2_code_free)> code{nullptr,pcre2_code_free};
    explicit Pattern(View body) {
        if (body.size()>4096) throw std::invalid_argument("regex exceeds 4096 UTF-8 bytes");
        std::unique_ptr<pcre2_compile_context,decltype(&pcre2_compile_context_free)> context{
            pcre2_compile_context_create(nullptr),pcre2_compile_context_free};
        if (!context) throw std::bad_alloc();
        if (pcre2_set_parens_nest_limit(context.get(),64))
            throw std::runtime_error("failed to set regex compile limit");
        int error=0;
        PCRE2_SIZE offset=0;
        code.reset(pcre2_compile(reinterpret_cast<PCRE2_SPTR>(body.data()),body.size(),
                                 PCRE2_UTF | PCRE2_UCP | PCRE2_CASELESS | PCRE2_NEVER_BACKSLASH_C,
                                 &error,&offset,context.get()));
        if (!code) throw std::invalid_argument("invalid regex at byte "+std::to_string(offset)+
                                              ": "+pattern_error(error));
    }

    bool search(View name, RegexWorkspace& scratch) const {
        const auto subject=reinterpret_cast<PCRE2_SPTR>(name.empty() ? "" : name.data());
        const auto rc=pcre2_match(code.get(),subject,name.size(),0,0,
                                  scratch.data.get(),scratch.context.get());
        if (rc>=0) return true; // zero means a match with truncated capture output
        if (rc==PCRE2_ERROR_NOMATCH) return false;
        // In particular a limit error must not become a hit under negation.
        throw std::runtime_error("regex match failed: "+pattern_error(rc));
    }
};
#endif

std::string fold(std::string_view utf8) {
    std::string out;
    fold_into(utf8, out);
    return out;
}

void fold_record(std::string_view utf8, std::string& scratch) {
    fold_into(utf8, scratch);
}

void Query::parse_size(View value, Term& term) {
    term.field = Field::size;
    if (const auto split = value.find(".."); split != View::npos) {
        term.comparison = Comparison::range;
        term.first = size_bytes(value.substr(0, split));
        term.last = size_bytes(value.substr(split + 2));
        if (term.first > term.last) bad_size();
        return;
    }
    if (take(value, ">=")) term.comparison = Comparison::greater_equal;
    else if (take(value, "<=")) term.comparison = Comparison::less_equal;
    else if (take(value, "!=")) term.comparison = Comparison::unequal;
    else if (take(value, ">")) term.comparison = Comparison::greater;
    else if (take(value, "<")) term.comparison = Comparison::less;
    else if (take(value, "=")) term.comparison = Comparison::equal;
    term.first = size_bytes(value);
}

bool Query::check_size(const Term& term, std::uint64_t size) noexcept {
    switch (term.comparison) {
    case Comparison::range: return size >= term.first && size <= term.last;
    case Comparison::equal: return size == term.first;
    case Comparison::unequal: return size != term.first;
    case Comparison::less: return size < term.first;
    case Comparison::less_equal: return size <= term.first;
    case Comparison::greater: return size > term.first;
    case Comparison::greater_equal: return size >= term.first;
    }
    return false;
}

// A required substring contributes a subset of the name's byte trigrams.
// Collisions only admit extra candidates. Always run the exact predicate.
std::uint32_t trigram_mask(View name) noexcept {
    std::uint32_t mask = 0, last = 0;
    std::size_t length = 0;
    for (unsigned char c : name) {
        last = ((last << 8) | c) & 0xffffffu;
        if (++length >= 3)
            mask |= 1u << ((last * 2654435761u) >> 27);
    }
    return mask;
}

// Kept next to the sorted pointer, so rejected candidates never load the
// scattered record. A missing literal four-byte window excludes a hit.
std::uint64_t quad_mask(View name) noexcept {
    std::uint64_t bits=0;
    std::uint32_t window=0;
    std::size_t n=0;
    for (unsigned char c : name) {
        window=(window<<8)|c;
        if (++n>=4)
            bits |= std::uint64_t{1} << ((window*0x9e3779b97f4a7c15ULL)>>58);
    }
    return bits;
}

Query::Query(View expression, char separator) {
    if (separator != '/' && separator != '\\')
        throw std::invalid_argument("path separator must be '/' or '\\'");
    const bool windows_paths = separator == '\\';
    auto kind_prefix=[](View& word) {
        if (take(word,"file:")) return Kind::file;
        if (take(word,"folder:") || take(word,"dir:")) return Kind::folder;
        return Kind::both;
    };
#if OPENSEARCH_HAS_PCRE2
    unsigned patterns=0;
#endif
    while (!expression.empty()) {
        if (whitespace(expression.front())) {
            expression.remove_prefix(1);
            continue;
        }
        Term t;
        t.exclude = take(expression, "!");
        std::string token;
        bool quoted = false;
        while (!expression.empty() && (quoted || !whitespace(expression.front()))) {
            const char c = expression.front();
            expression.remove_prefix(1);
            if (c == '"') {
                quoted = !quoted;
                continue;
            }
            token.push_back(c);
            if (t.field==Field::regex) {
                // Keep escapes intact for PCRE2. Escaped quotes and spaces
                // are not token boundaries. Ordinary paths never use this rule.
                if (c=='\\' && !expression.empty()) {
                    token.push_back(expression.front());
                    expression.remove_prefix(1);
                }
            } else if (c==':' && token.size()>=6 && token.size()<=13) {
                // Recognize [file:|folder:|dir:]regex: before folding any
                // pattern bytes. Folding would change \D to \d, for example.
                const auto prefix=fold(token);
                View suffix(prefix);
                const auto kind=kind_prefix(suffix);
                if (suffix=="regex:") {
                    t.field=Field::regex;
                    t.kind=kind;
                    token.clear();
                }
            }
        }
        if (quoted) throw std::invalid_argument("unclosed double quote");
        if (t.field==Field::regex) {
#if OPENSEARCH_HAS_PCRE2
            if (token.empty()) throw std::invalid_argument("missing pattern after regex:");
            if (++patterns>16) throw std::invalid_argument("too many regex terms (maximum 16)");
            t.pattern=std::make_shared<Pattern>(token);
            regex_=true;
            terms_.push_back(std::move(t));
            continue;
#else
            throw std::invalid_argument("regex: requires a build with PCRE2 support");
#endif
        }
        if (token.empty()) {
            if (t.exclude) throw std::invalid_argument("missing term after !");
            continue;
        }
        const auto key = fold(token);
        View word(key);
        if (word.empty()) throw std::invalid_argument("term contains only diacritics");
        t.kind=kind_prefix(word);

        if (take(word, "ext:")) {
            t.field = Field::extension;
            // ext: alone selects files with no extension.
            for (;;) {
                const auto end = word.find_first_of(";,");
                auto ext = word.substr(0, end);
                if (!take(ext, "*.")) take(ext, ".");
                t.extensions.emplace_back(ext);
                if (end == View::npos) break;
                word.remove_prefix(end + 1);
            }
        } else if (take(word, "size:")) {
            parse_size(word, t);
        } else {
            const bool explicit_path = take(word, "path:");
            if (explicit_path && word.empty()) throw std::invalid_argument("missing term after path:");
            if (explicit_path || word.find_first_of(windows_paths ? "/\\" : "/") != View::npos) {
                t.field = Field::path;
                path_ = true;
            }
            t.text = word;
            if (t.field == Field::path && windows_paths)
                std::replace(t.text.begin(), t.text.end(), '/', '\\');
            t.glob = word.find_first_of("*?") != View::npos;
            if (!t.exclude && t.field == Field::name) {
                while (!word.empty()) {
                    auto split = word.find_first_of("*?");
                    required_ |= trigram_mask(word.substr(0, split));
                    quads_ |= quad_mask(word.substr(0, split));
                    if (split == View::npos) break;
                    word.remove_prefix(split + 1);
                }
            }
        }
        terms_.push_back(std::move(t));
    }
    // Try cheap predicates before requesting a normalized path.
    path_start_=terms_.size();
    if (path_) path_start_=std::stable_partition(terms_.begin(), terms_.end(),
        [](const Term& t) { return t.field != Field::path; }) - terms_.begin();
    if (regex_) std::stable_partition(terms_.begin(),terms_.begin()+path_start_,
        [](const Term& t) { return t.field!=Field::regex; });
}

bool Query::Term::accepts(bool directory) const noexcept {
    return kind == Kind::both || (kind == Kind::folder) == directory;
}

bool Query::Term::search(View candidate) const noexcept {
    return glob ? wildcard(candidate, text) : candidate.find(text) != View::npos;
}

bool Query::check_paths(View full_path, bool directory, std::size_t start) const {
    char scratch[1024];
    std::pmr::monotonic_buffer_resource arena(scratch, sizeof scratch);
    std::pmr::string path(&arena);
    fold_into(full_path, path);
    // The constructor puts all path predicates last.
    for (std::size_t i = start; i < terms_.size(); ++i) {
        const Term& t = terms_[i];
        if ((t.accepts(directory) && t.search(path)) == t.exclude) return false;
    }
    return true;
}

bool Query::matches(View name, View folded_name, View full_path,
                    bool directory, std::uint64_t size) const {
    return matches_name(folded_name,directory,size,name) && matches_path(full_path,directory);
}

bool Query::matches_name(View folded_name,bool directory,std::uint64_t size) const {
    if (regex_) throw std::invalid_argument("regex matching requires the original name");
    return matches_name(folded_name,directory,size,{});
}

bool Query::matches_name(View folded_name,bool directory,std::uint64_t size,
                         View name) const {
    Workspace scratch;
    return matches_name(folded_name,directory,size,name,scratch);
}

bool Query::matches_name(View folded_name,bool directory,std::uint64_t size,
                         [[maybe_unused]] View name, [[maybe_unused]] Workspace& scratch) const {
    for (std::size_t i = 0; i < path_start_; ++i) {
        const Term& t = terms_[i];
        bool hit = t.accepts(directory);
        if (hit) {
            switch (t.field) {
            case Field::size:
                hit = !directory && check_size(t, size);
                break;
            case Field::extension: {
                const auto dot = folded_name.rfind('.');
                const View ext = dot == View::npos || dot == 0 ? View{} : folded_name.substr(dot + 1);
                hit = !directory &&
                      std::find(t.extensions.begin(), t.extensions.end(), ext) != t.extensions.end();
                break;
            }
            case Field::name:
                hit = t.search(folded_name);
                break;
            case Field::regex:
#if OPENSEARCH_HAS_PCRE2
                if (!scratch.data) scratch.data=std::make_unique<Workspace::Data>();
                hit = t.pattern->search(name,scratch.data->regex);
#else
                throw std::logic_error("regex: requires a build with PCRE2 support");
#endif
                break;
            case Field::path:
                break; // Path terms follow the name/attribute range.
            }
        }
        if (hit == t.exclude) return false;
    }
    return true;
}

} // namespace opens
