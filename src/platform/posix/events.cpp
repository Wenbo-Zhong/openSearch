// SPDX-License-Identifier: GPL-3.0-or-later
#include "events.hpp"

#if defined(__APPLE__) && OPENSEARCH_HAS_EFSW
#include "efsw_feed.hpp"
#endif

#ifdef __linux__
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#endif

namespace opens {
#ifdef __linux__
namespace {
using Clock = std::chrono::steady_clock;
using Changes = std::vector<Change>;

[[noreturn]] void fail(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

struct Descriptor {
    int fd;
    explicit Descriptor(int value) : fd(value) {
        if (fd < 0) fail("Open watch descriptor");
    }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    ~Descriptor() { if (fd >= 0) ::close(fd); }
};
struct CloseDir {
    void operator()(DIR* dir) const noexcept { ::closedir(dir); }
};
using Stream = std::unique_ptr<DIR, CloseDir>;

std::string join(const std::string& parent, const char* leaf) {
    return parent.empty() ? leaf : parent + "/" + leaf;
}

// A watch is attached to the open directory, never to an unchecked
// concatenation of names. Match the indexer's no-follow descent policy.
class Tree {
    static constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    static constexpr unsigned mask = IN_ONLYDIR | IN_CREATE | IN_DELETE |
        IN_MOVED_FROM | IN_MOVED_TO | IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB |
        IN_MOVE_SELF | IN_DELETE_SELF;
    Descriptor base;
    struct stat identity{};
    std::unordered_map<int,std::string> paths;

    Stream folder(std::string_view relative) const {
        Descriptor dir(::openat(base.fd, ".", flags));
        while (!relative.empty()) {
            auto slash = relative.find('/');
            std::string part(relative.substr(0, slash));
            Descriptor child(::openat(dir.fd,part.c_str(),flags));
            std::swap(dir.fd, child.fd);
            if (slash == relative.npos) break;
            relative.remove_prefix(slash+1);
        }
        Stream stream(::fdopendir(dir.fd));
        if (!stream) fail("Open watched directory");
        dir.fd = -1;
        return stream;
    }

    void cover(std::string path, std::stop_token stop) {
        std::vector<std::string> todo;
        todo.push_back(std::move(path));
        while (!todo.empty() && !stop.stop_requested()) {
            auto relative = std::move(todo.back());
            todo.pop_back();
            auto dir = folder(relative);
            int fd = ::dirfd(dir.get());
            // inotify_add_watch has no *at variant. The procfs descriptor
            // link targets this already-open inode, even during a rename.
            auto link = "/proc/self/fd/" + std::to_string(fd);
            int wd = ::inotify_add_watch(events.fd,link.c_str(),mask);
            if (wd < 0) fail("Install directory watch");
            auto [slot, inserted] = paths.emplace(wd,relative);
            if (!inserted) {
                if (slot->second != relative) throw std::runtime_error("Ambiguous directory watch");
                continue;
            }
            // Watch first, enumerate second. Changes in the gap before
            // arming a child are covered by the following index scan.
            while (!stop.stop_requested()) {
                errno = 0;
                auto* e = ::readdir(dir.get());
                if (!e) {
                    if (errno) fail("Enumerate watched directory");
                    break;
                }
                std::string_view name(e->d_name);
                if (name == "." || name == "..") continue;
                if (e->d_type == DT_UNKNOWN) {
                    struct stat info{};
                    if (::fstatat(fd,e->d_name,&info,AT_SYMLINK_NOFOLLOW)) {
                        if (errno == ENOENT) continue;
                        fail("Inspect watched entry");
                    }
                    if (!S_ISDIR(info.st_mode)) continue;
                } else if (e->d_type != DT_DIR) continue;
                todo.push_back(join(relative,e->d_name));
            }
        }
    }

    bool aliases(const std::string& parent, const char* leaf) const {
        auto dir = folder(parent);
        struct stat info{};
        if (::fstatat(::dirfd(dir.get()),leaf,&info,AT_SYMLINK_NOFOLLOW)) {
            if (errno == ENOENT) return true; // vanished before we could disambiguate
            fail("Inspect changed file");
        }
        return S_ISREG(info.st_mode) && info.st_nlink > 1;
    }
public:
    Descriptor events{::inotify_init1(IN_NONBLOCK | IN_CLOEXEC)};
    explicit Tree(const std::string& root, std::stop_token stop)
        : base(::open(root.c_str(), flags)) {
        if (::fstat(base.fd,&identity)) fail("Inspect watch root");
        cover("",stop);
    }
    bool current(const std::string& root) const {
        struct stat now{};
        return ::lstat(root.c_str(),&now) == 0 && S_ISDIR(now.st_mode) &&
               now.st_dev == identity.st_dev && now.st_ino == identity.st_ino;
    }
    // False invalidates the entire descriptor-to-path map. Do not publish
    // prefix hints if a later event in the same read requires a rescan.
    bool collect(Changes& result, std::stop_token stop) {
        alignas(inotify_event) std::array<char,65536> bytes;
        auto n = ::read(events.fd,bytes.data(),bytes.size());
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return true;
        if (n <= 0) return false;
        std::size_t left = static_cast<std::size_t>(n);
        const char* p = bytes.data();
        bool full = false;
        while (left && !stop.stop_requested()) {
            inotify_event event{};
            if (left < sizeof(event)) return false;
            std::memcpy(&event,p,sizeof(event));
            p += sizeof(event);
            left -= sizeof(event);
            if (event.len > left || event.mask & (IN_Q_OVERFLOW | IN_IGNORED |
                    IN_UNMOUNT | IN_MOVE_SELF | IN_DELETE_SELF)) return false;
            auto parent = paths.find(event.wd);
            if (parent == paths.end()) return false;
            auto bits = event.mask;
            if (!event.len) {
                result.emplace_back(parent->second, EventKind::modified);
                continue;
            }
            const char* leaf = p;
            if (!*leaf || !std::memchr(leaf,0,event.len) || std::strchr(leaf,'/') ||
                !std::strcmp(leaf,".") || !std::strcmp(leaf,"..")) return false;
            p += event.len;
            left -= event.len;
            auto relative = join(parent->second,leaf);
            if (bits & IN_ISDIR) {
                if (bits & (IN_MOVED_FROM | IN_DELETE)) return false;
                if (bits & (IN_CREATE | IN_MOVED_TO)) cover(relative,stop);
            } else if (!full && (bits & (IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE))) {
                full = aliases(parent->second,leaf);
            }
            auto kind = (bits & IN_MOVED_FROM) ? EventKind::rename_old :
                        (bits & IN_MOVED_TO) ? EventKind::rename_new :
                        (bits & IN_DELETE) ? EventKind::removed :
                        (bits & IN_CREATE) ? EventKind::created : EventKind::modified;
            result.emplace_back(std::move(relative),kind);
        }
        if (full) result = {{"",EventKind::rescan}};
        return true;
    }
};

class NativeFeed final : public EventFeed {
    const std::string root;
    Descriptor wake{::eventfd(0,EFD_CLOEXEC | EFD_NONBLOCK)};
    std::unique_ptr<Tree> tree;
    Clock::time_point audit;
    std::unique_ptr<EventFeed> fallback;

    void arm(std::stop_token stop) {
        tree.reset();
        tree = std::make_unique<Tree>(root,stop);
        // Recover changes invisible to inotify, including writes through
        // external aliases and filesystem mounts over an existing folder.
        audit = Clock::now() + std::chrono::seconds(30);
    }
    Changes next(std::stop_token stop) {
        std::stop_callback cancel(stop,[this]{
            const std::uint64_t one = 1;
            while (::write(wake.fd,&one,sizeof(one)) < 0 && errno == EINTR) {}
        });
        while (!stop.stop_requested()) {
            pollfd fds[] = {{tree->events.fd,POLLIN,0},{wake.fd,POLLIN,0}};
            int ready = ::poll(fds,2,1000);
            if (stop.stop_requested()) return {};
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) fail("Wait for directory changes");
            if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
                throw std::runtime_error("Directory watch failed");
            const bool due = Clock::now() >= audit;
            if (!due && tree->current(root)) {
                if (!ready) continue;
                Changes changes;
                try {
                    if (tree->collect(changes,stop)) return changes;
                } catch (const std::system_error& e) {
                    // A just-created directory can already have been moved,
                    // deleted or replaced by a symlink. Re-arm before giving
                    // up native notifications for the rest of the session.
                    int code = e.code().value();
                    if (code != ENOENT && code != ENOTDIR && code != ELOOP) throw;
                }
            }
            arm(stop);
            return {{"",due ? EventKind::rescan : EventKind::overflow}};
        }
        return {};
    }
public:
    explicit NativeFeed(const std::string& path) : root(path) { arm({}); }
    Changes wait(std::stop_token stop) override {
        if (fallback) return fallback->wait(stop);
        try {
            return next(stop);
        } catch (const std::runtime_error&) {
            // A watch quota or access error must never leave a partially
            // monitored tree. Repair immediately, then poll the entire root.
            tree.reset();
            fallback = polling_feed(EventKind::rescan,1000);
            return {{"",EventKind::overflow}};
        }
    }
};
} // namespace
#endif

std::unique_ptr<EventFeed> directory_events(const std::string& root) {
#ifdef __linux__
    try {
        return std::make_unique<NativeFeed>(root);
    } catch (const std::runtime_error&) {
        // No inotify/procfs, unreachable subtree or resource limit.
    }
#elif defined(__APPLE__) && OPENSEARCH_HAS_EFSW
    try {
        return std::make_unique<AppleFeed>(root);
    } catch (const std::runtime_error&) {
        // The native registration failed, e.g. on a remote filesystem.
    }
#else
    (void)root;
#endif
    return polling_feed(EventKind::rescan,1000);
}
} // namespace opens
