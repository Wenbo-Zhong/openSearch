// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>
#include <string_view>
#include <memory_resource>

namespace opens::detail {

// Keep kana voicing, emoji variation selectors and other script-specific marks.
inline bool diacritic(char32_t c) noexcept {
    return (c >= 0x0300 && c <= 0x036f) || (c >= 0x1ab0 && c <= 0x1aff) ||
           (c >= 0x1dc0 && c <= 0x1dff) || (c >= 0xfe20 && c <= 0xfe2f);
}

// The platform backend writes directly into either result storage or path scratch.
template<class String>
void fold_non_ascii(std::string_view in, String& out);

extern template void fold_non_ascii(std::string_view, std::string&);
extern template void fold_non_ascii(std::string_view, std::pmr::string&);

} // namespace opens::detail
