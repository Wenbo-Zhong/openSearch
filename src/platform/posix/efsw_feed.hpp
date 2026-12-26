// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "events.hpp"
#include <efsw/efsw.hpp>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace opens {
// A single recursive watch. Never enter the indexer or block on filesystem
// I/O inside the dispatch callback. Hints are checked on the consumer thread.
class AppleFeed final : public EventFeed {
    using Clock = std::chrono::steady_clock;
    using Changes = std::vector<Change>;
    struct Inbox final : efsw::FileWatchListener {
        const std::string prefix;
        std::mutex mutex;
        std::condition_variable_any ready;
        Changes pending;
        bool lost = false;

        explicit Inbox(const std::string& root) : prefix(root == "/" ? root : root + "/") {}
        void handleMissedFileActions(efsw::WatchID, const std::string&) override {
            std::lock_guard lock(mutex);
            lost = true;
            pending.clear();
            ready.notify_one();
        }
        void handleFileAction(efsw::WatchID id, const std::string& dir, const std::string& name,
                              efsw::Action action, const std::string& old) override {
            // Both halves of a local rename are checked by scanning the same
            // parent. Cross-directory moves and deletions lack enough evidence
            // to resolve all aliases safely.
            if (dir.empty() || name.empty() || name.find('/') != name.npos ||
                (action != efsw::Actions::Add && action != efsw::Actions::Modified &&
                 !(action == efsw::Actions::Moved && !old.empty() && old.find('/') == old.npos)))
                return handleMissedFileActions(id,dir);
            try {
                auto path = dir + (dir.back() == '/' ? "" : "/") + name;
                if (!path.starts_with(prefix) || path.size() > 4096 || path.find('\0') != path.npos)
                    return handleMissedFileActions(id,dir);
                path.erase(0,prefix.size());
                std::lock_guard lock(mutex);
                if (lost || (!pending.empty() && pending.back().relative == path)) return;
                if (pending.size() >= 512) {
                    pending.clear();
                    lost = true;
                } else {
                    // A directory can already contain descendants at delivery.
                    pending.emplace_back(std::move(path),EventKind::created);
                }
                ready.notify_one();
            } catch (...) {
                handleMissedFileActions(id,dir);
            }
        }
    };

    const std::string root;
    struct stat identity{};
    Clock::time_point audit = Clock::now() + std::chrono::seconds(30);
    Inbox inbox;
    // Destruction order matters: efsw stops the stream and joins outstanding
    // callbacks before the listener, mutex and condition variable go away.
    efsw::FileWatcher stream;

    bool current() const {
        struct stat now{};
        return ::lstat(root.c_str(),&now) == 0 && S_ISDIR(now.st_mode) &&
               now.st_dev == identity.st_dev && now.st_ino == identity.st_ino;
    }
    bool unambiguous(std::string_view hint) const {
        constexpr int flags = O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC;
        struct Folder {
            int fd;
            ~Folder() { if (fd >= 0) ::close(fd); }
        } parent{::open(root.c_str(),flags)};
        if (parent.fd < 0) return false;
        for (;;) {
            auto slash = hint.find('/');
            std::string part(hint.substr(0,slash));
            if (part.empty() || part == "." || part == "..") return false;
            // FSEvents delivers precomposed names. Parent hints must match
            // the byte spelling used by readdir and the existing branch map.
            bool ascii = std::all_of(part.begin(),part.end(),[](unsigned char c){return c < 128;});
            if (slash == hint.npos) {
                struct stat info{};
                if (::fstatat(parent.fd,part.c_str(),&info,AT_SYMLINK_NOFOLLOW)) return false;
                return S_ISDIR(info.st_mode) ? ascii :
                       S_ISREG(info.st_mode) && info.st_nlink == 1;
            }
            if (!ascii) return false;
            Folder next{::openat(parent.fd,part.c_str(),flags)};
            if (next.fd < 0) return false;
            std::swap(parent.fd,next.fd);
            hint.remove_prefix(slash+1);
        }
    }
public:
    explicit AppleFeed(const std::string& path) : root(path), inbox(root) {
        if (::lstat(root.c_str(),&identity) || !S_ISDIR(identity.st_mode))
            throw std::runtime_error("Invalid directory watch root");
        stream.followSymlinks(false);
        // Start first so addWatch returns a negative ID on stream failure.
        stream.watch();
        if (stream.addWatch(root,&inbox,true) < 0 || !current())
            throw std::runtime_error("Cannot arm macOS directory watch");
    }
    Changes wait(std::stop_token stop) override {
        Changes changes;
        bool lost;
        {
            std::unique_lock lock(inbox.mutex);
            inbox.ready.wait_for(lock,stop,std::chrono::seconds(1),[&] {
                return inbox.lost || !inbox.pending.empty();
            });
            if (stop.stop_requested()) return {};
            lost = std::exchange(inbox.lost,false);
            changes.swap(inbox.pending);
        }
        if (!current()) throw std::runtime_error("macOS watch root changed");
        if (lost) return {{"",EventKind::overflow}};
        if (Clock::now() >= audit) {
            audit = Clock::now() + std::chrono::seconds(30);
            return {{"",EventKind::rescan}};
        }
        for (const auto& hint : changes) {
            if (stop.stop_requested()) return {};
            if (!unambiguous(hint.relative)) return {{"",EventKind::rescan}};
        }
        return changes;
    }
};
} // namespace opens
