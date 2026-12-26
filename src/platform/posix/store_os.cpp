// SPDX-License-Identifier: GPL-3.0-or-later
#include "store_os.hpp"

#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace opens::store_os {
std::uint64_t tick_us() noexcept {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

struct Lease::Handle {
    int fd = -1;
    ~Handle() {
        if (fd != -1) ::close(fd);
    }
};

Lease::~Lease() = default;

Lease::Lease(const std::filesystem::path& path, bool read_header) : handle_(std::make_unique<Handle>()) {
    constexpr int flags = O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    int fd = ::open(path.c_str(), flags | O_CREAT | O_EXCL, 0600);
    created = fd != -1;
    if (!created && errno == EEXIST) fd = ::open(path.c_str(), flags);
    if (fd == -1) throw std::system_error(errno, std::generic_category(), "Open database file");
    handle_->fd = fd;
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1)
        throw std::runtime_error("Database must be a regular file with a single link");
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0)
        throw std::system_error(errno, std::generic_category(), "Lock OpenSearch database");
    if (created || !read_header) return;

    std::size_t used = 0;
    while (used < header.size()) {
        auto n = ::pread(fd, header.data()+used, header.size()-used, static_cast<off_t>(used));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("Cannot read database header");
        used += static_cast<std::size_t>(n);
    }
}

bool valid_component(std::string_view) {
    // POSIX reserves '/' and NUL, already checked in the common layer.
    return true;
}

} // namespace opens::store_os
