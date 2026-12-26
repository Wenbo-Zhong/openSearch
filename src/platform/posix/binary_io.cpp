// SPDX-License-Identifier: GPL-3.0-or-later
#include "binary_io.hpp"
#include "store_os.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace opens::bio {
namespace {
constexpr std::size_t chunk = 8u << 20;
constexpr int flags = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
using Bytes = std::span<const std::uint8_t>;

[[noreturn]] void fail(const char* op) {
    throw std::system_error(errno,std::generic_category(),op);
}

const char* native(const std::string& path) {
    if (path.empty() || path.find('\0') != std::string::npos)
        throw std::runtime_error("Invalid binary database path");
    return path.c_str();
}

void regular(const struct stat& info) {
    if (!S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_size < 0)
        throw std::runtime_error("Expected regular single-link binary database");
}

struct File {
    int fd;
    explicit File(int f) : fd(f) {
        if (fd == -1) fail("Open binary database or directory");
    }
    File(const File&) = delete;
    ~File() { ::close(fd); }

    std::uint64_t length() const {
        struct stat i{};
        if (::fstat(fd,&i)) fail("Inspect binary database");
        regular(i);
        return static_cast<std::uint64_t>(i.st_size);
    }
    void flush() const {
        while (::fsync(fd)) {
            if (errno != EINTR) fail("Flush binary database or directory");
        }
    }
    void write(Bytes data, std::uint64_t* written=nullptr) const {
        while (!data.empty()) {
            auto n = ::write(fd,data.data(),std::min(chunk,data.size()));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) fail("Write binary database");
            if (!n) throw std::runtime_error("Short binary database write");
            data = data.subspan(static_cast<std::size_t>(n));
        }
        if (written) *written=store_os::tick_us();
        flush();
    }
};
} // namespace

std::vector<std::uint8_t> read(const std::string& path) {
    File file(::open(native(path),flags | O_RDONLY));
    auto size = file.length();
    if (size > SIZE_MAX) throw std::runtime_error("Binary database too large");
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < data.size();) {
        auto n = ::read(file.fd,data.data()+i,std::min(chunk,data.size()-i));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("Read binary database");
        if (!n) throw std::runtime_error("Short binary database read");
        i += static_cast<std::size_t>(n);
    }
    return data;
}

void replace(const std::string& path, Bytes data) {
    const std::filesystem::path p(native(path));
    const auto dest = p.filename().string();
    if (dest.empty()) throw std::runtime_error("Expected binary database filename");
    File dir(::open(p.has_parent_path() ? p.parent_path().c_str() : ".",
                    O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    struct stat info{};
    if (::fstatat(dir.fd,dest.c_str(),&info,AT_SYMLINK_NOFOLLOW) == 0) regular(info);
    else if (errno != ENOENT) fail("Inspect binary destination");

    static std::atomic<unsigned> seq{};
    const auto prefix = ".opens-" + std::to_string(::getpid()) + "-";
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        const auto tmp = prefix + std::to_string(seq++) + ".tmp";
        if (tmp == dest) continue;
        int fd = ::openat(dir.fd,tmp.c_str(),flags | O_CREAT | O_EXCL | O_WRONLY,0600);
        if (fd == -1 && errno == EEXIST) continue;
        File file(fd);
        try {
            file.write(data);
            if (::renameat(dir.fd,tmp.c_str(),dir.fd,dest.c_str()))
                fail("Publish binary database");
        } catch (...) {
            ::unlinkat(dir.fd,tmp.c_str(),0);
            throw;
        }
        dir.flush();
        return;
    }
    throw std::runtime_error("Cannot reserve temporary database name");
}

// POSIX permits renaming a file with an open descriptor. Keep resolving the
// pathname under the lease at each append rather than pinning an old inode.
struct Appender::Impl { std::string path; };
Appender::Appender(const std::string& path) : impl_(std::make_unique<Impl>(Impl{path})) {}
Appender::~Appender()=default;
AppendTiming Appender::append(std::uint64_t valid_length, Bytes data) {
    const auto start=store_os::tick_us();
    File file(::open(native(impl_->path),flags | O_WRONLY));
    auto length = file.length();
    if (length < valid_length) throw std::runtime_error("Truncated binary database");
    auto end = static_cast<off_t>(valid_length);
    if (::lseek(file.fd,end,SEEK_SET) != end) fail("Seek to last binary commit");
    if (length != valid_length && ::ftruncate(file.fd,end)) fail("Trim incomplete binary commit");
    try {
        const auto ready=store_os::tick_us();
        std::uint64_t written;
        file.write(data,&written);
        return {ready-start,written-ready,store_os::tick_us()-written,false};
    } catch (...) {
        if (::ftruncate(file.fd,end) == 0) ::fsync(file.fd);
        throw;
    }
}
void append(const std::string& path, std::uint64_t valid_length, Bytes data) {
    Appender(path).append(valid_length,data);
}
} // namespace opens::bio
