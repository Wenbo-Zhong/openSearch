// SPDX-License-Identifier: GPL-3.0-or-later
#include "binary_io.hpp"

#ifdef _WIN32
#include <windows.h>
#endif
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
namespace bio = opens::bio;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("Binary file check failed");
}
template<class F> void rejected(F attempt) {
    try { attempt(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error("Expected operation to fail");
}
std::string utf8(const fs::path& p) {
    const auto s = p.u8string();
    return {s.begin(),s.end()};
}
}

int main() try {
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto dir = fs::temp_directory_path() / ("opens-bio-" + std::to_string(stamp));
    check(fs::create_directory(dir));
    auto p = dir / u8"索引-å.bin";
    auto name = utf8(p);
    const std::vector<std::uint8_t> a{0,1,2,3,4}, b{0xfe,0xff};
    rejected([&] { bio::read(name); });
    rejected([&] { bio::append(name,0,a); });
    rejected([&] { bio::replace(name + '\0' + "extra",b); });
    check(fs::is_empty(dir));

    bio::replace(name,{});
    check(bio::read(name).empty());
    bio::append(name,0,a);
    rejected([&] { bio::append(name,6,b); });
    check(bio::read(name) == a);
    bio::append(name,2,b);
    check(bio::read(name) == std::vector<std::uint8_t>({0,1,0xfe,0xff}));
    bio::append(name,3,{});
    check(fs::file_size(p) == 3);
    bio::replace(name,b);
    check(bio::read(name) == b);

    auto link = dir / "alias";
    auto verify_link_rejected = [&] {
        auto key = utf8(link);
        rejected([&] { bio::read(key); });
        rejected([&] { bio::append(key,0,a); });
        rejected([&] { bio::replace(key,a); });
        check(fs::remove(link) && bio::read(name) == b);
    };
    fs::create_hard_link(p,link);
    verify_link_rejected();
    std::error_code error;
    fs::create_symlink(p,link,error);
    if (!error) verify_link_rejected(); // Windows may require Developer Mode.
#ifdef _WIN32
    // Block the final rename and ensure the old commit survives and no temp remains.
    auto pin = CreateFileW(p.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    check(pin != INVALID_HANDLE_VALUE);
    rejected([&] { bio::replace(name,a); });
    CloseHandle(pin);
    check(bio::read(name) == b);
#endif
    std::vector<std::uint8_t> large((8u << 20) + 37);
    for (std::size_t i = 0; i < large.size(); ++i) large[i] = std::uint8_t(i);
    bio::replace(name,large);
    check(bio::read(name) == large);
    bio::append(name,1,large);
    large.insert(large.begin(),0);
    check(bio::read(name) == large);
    check(fs::remove(p) && fs::is_empty(dir) && fs::remove(dir));
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
