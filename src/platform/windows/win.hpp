// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace opens {
std::string utf8(std::wstring_view s);
std::wstring wide(std::string_view s);
std::wstring long_path(std::string_view path);
std::string resolve_root(const std::filesystem::path& root);
std::string volume_store_path(const std::filesystem::path& db, const std::string& excluded_parent);
[[noreturn]] void win_error(const char* api, unsigned long code);
}
