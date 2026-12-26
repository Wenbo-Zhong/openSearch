// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>
#include <string_view>

namespace opens {
std::string utf8(std::wstring_view s);
std::wstring wide(std::string_view s);
std::wstring long_path(std::string_view path);
[[noreturn]] void win_error(const char* api, unsigned long code);
}
