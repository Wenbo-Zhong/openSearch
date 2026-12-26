// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "store.hpp"
#include "store_os.hpp"
#include <climits>
#include <stdexcept>
#include <string_view>

namespace opens::validation {
inline void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Require valid Unicode scalar values, shortest encodings and no embedded NUL.
inline bool valid_utf8(std::string_view s) {
    if (s.empty() || s.size() > INT_MAX) return false;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i++]);
        if (!c) return false;
        if (c < 0x80) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        unsigned n = c < 0xe0 ? 1 : (c < 0xf0 ? 2 : 3);
        if (s.size() - i < n) return false;
        const auto b = static_cast<unsigned char>(s[i]);
        if ((c == 0xe0 && b < 0xa0) || (c == 0xed && b >= 0xa0) ||
            (c == 0xf0 && b < 0x90) || (c == 0xf4 && b >= 0x90)) return false;
        for (unsigned j = 0; j < n; ++j)
            if ((s[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

inline void validate_utf8(const std::string& s) {
    require(valid_utf8(s), "Expected non-empty UTF-8 without NUL");
}

inline void validate(const Row& row) {
    require(row.id > 0 && row.id <= INT64_MAX && row.parent <= INT64_MAX &&
            row.parent != row.id, "Invalid entry ID or parent");
    validate_utf8(row.name);
    require(row.name != "." && row.name != ".." && row.name.find('/') == std::string::npos &&
            store_os::valid_component(row.name), "Invalid filename component");
}


} // namespace opens::validation
