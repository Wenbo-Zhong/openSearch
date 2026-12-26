// SPDX-License-Identifier: GPL-3.0-or-later
#include "binary_io.hpp"
#include "mapping.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <type_traits>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace fs=std::filesystem;
namespace bio=opens::bio;

namespace {
void check(bool condition) {
    if (!condition) throw std::runtime_error("Mapping test failed");
}
template<class F> void rejected(F f) {
    try { f(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error("Expected rejection");
}
std::string utf8(const fs::path& path) {
    const auto u=path.u8string();
    return {u.begin(),u.end()};
}
} // namespace

int main() try {
    static_assert(!std::is_copy_constructible_v<bio::Mapping>);
    static_assert(!std::is_copy_assignable_v<bio::Mapping>);
    const auto t=std::chrono::steady_clock::now().time_since_epoch().count();
    const auto dir=fs::temp_directory_path()/("opens-map-"+std::to_string(t));
    check(fs::create_directory(dir));
    const auto path=dir/u8"索引-😀.osb";
    const auto name=utf8(path);
    rejected([&]{bio::Mapping missing(name);});
    rejected([&]{bio::Mapping directory(utf8(dir));});
    check(fs::is_empty(dir));
    bio::replace(name,{});
    check(bio::Mapping(name).view().empty());
    std::vector<std::uint8_t> data((1u<<20)+17);
    for (std::size_t i=0;i<data.size();++i) data[i]=static_cast<std::uint8_t>(i*31);
    bio::append(name,0,data);
    rejected([&]{bio::Mapping bad(name+'\0'+"ignored");});
    const auto alias=dir/"alias";
    fs::create_hard_link(path,alias);
    rejected([&]{bio::Mapping bad(name);});
    rejected([&]{bio::Mapping bad(utf8(alias));});
    check(fs::remove(alias));
    std::error_code ec;
    fs::create_symlink(path,alias,ec);
    if (!ec) {
        rejected([&]{bio::Mapping bad(utf8(alias));});
        check(fs::remove(alias));
    }
#ifdef _WIN32
    rejected([&]{bio::Mapping stream(name+"::$DATA");});
#else
    check(!ec);
    check(::mkfifo(alias.c_str(),0600)==0);
    rejected([&]{bio::Mapping fifo(utf8(alias));});
    check(fs::remove(alias));
#endif
    {
        const bio::Mapping first(name),second(name);
        check(std::ranges::equal(first.view(),data));
        check(std::ranges::equal(second.view(),first.view()));
#ifdef _WIN32
        rejected([&]{bio::append(name,0,{});});
#endif
    }
    const std::vector<std::uint8_t> suffix{0,128,255};
    bio::append(name,data.size(),suffix);
    data.insert(data.end(),suffix.begin(),suffix.end());
    check(std::ranges::equal(bio::Mapping(name).view(),data));
    bio::replace(name,suffix);
    check(std::ranges::equal(bio::Mapping(name).view(),suffix));
    check(fs::remove(path) && fs::is_empty(dir) && fs::remove(dir));
    return 0;
} catch (const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
