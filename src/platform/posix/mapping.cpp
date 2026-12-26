// SPDX-License-Identifier: GPL-3.0-or-later
#include "mapping.hpp"
#include "store_validation.hpp"

#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace opens::bio {
namespace {
[[noreturn]] void fail(const char* operation) {
    const int code=errno;
    throw std::system_error(code,std::generic_category(),operation);
}
} // namespace

struct Mapping::Impl {
    int fd=-1;
    void* data=MAP_FAILED;
    std::size_t size=0;

    ~Impl() {
        if (data!=MAP_FAILED) ::munmap(data,size);
        if (fd!=-1) ::close(fd);
    }
};

Mapping::Mapping(const std::string& path) : impl_(std::make_unique<Impl>()) {
    validation::validate_utf8(path);
    auto& m=*impl_;
    // O_NONBLOCK also makes a substituted FIFO rejectable without waiting
    // for an unrelated writer. Check the opened inode, not a second lookup.
    m.fd=::open(path.c_str(),O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (m.fd<0) fail("Open mapped database");
    struct stat info{};
    if (::fstat(m.fd,&info)!=0) fail("Inspect mapped database");
    if (!S_ISREG(info.st_mode) || info.st_nlink!=1 || info.st_size<0)
        throw std::runtime_error("Expected regular single-link binary database");
    if (static_cast<std::uintmax_t>(info.st_size)>PTRDIFF_MAX)
        throw std::length_error("Binary database too large to map");
    if (!info.st_size) return;
    m.size=static_cast<std::size_t>(info.st_size);
    m.data=::mmap(nullptr,m.size,PROT_READ,MAP_PRIVATE,m.fd,0);
    if (m.data==MAP_FAILED) fail("Map binary database");
#ifdef MADV_SEQUENTIAL
    // This is only a read-ahead hint. Failure does not invalidate the view.
    (void)::madvise(m.data,m.size,MADV_SEQUENTIAL);
#endif
}

Mapping::~Mapping()=default;

std::span<const std::uint8_t> Mapping::view() const noexcept {
    if (!impl_->size) return {};
    return {static_cast<const std::uint8_t*>(impl_->data),impl_->size};
}
} // namespace opens::bio
