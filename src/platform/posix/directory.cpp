// SPDX-License-Identifier: GPL-3.0-or-later
#include "backend.hpp"
#include "events.hpp"

#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace opens {
namespace fs = std::filesystem;
namespace {
[[noreturn]] void fail(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

struct CloseDir {
    void operator()(DIR* dir) const noexcept { ::closedir(dir); }
};
using Stream = std::unique_ptr<DIR, CloseDir>;

// Open one component at a time. A symlink substituted for a previously
// enumerated child must not let a scan continue outside the root.
class DirectoryFd {
    int fd = -1;
public:
    DirectoryFd(int parent, const char* name) { open(parent, name); }
    DirectoryFd(const DirectoryFd&) = delete;
    DirectoryFd& operator=(const DirectoryFd&) = delete;
    ~DirectoryFd() { if (fd != -1) ::close(fd); }
    int get() const noexcept { return fd; }
    void open(int parent, const char* name) {
        int next = ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next == -1) fail("Open directory");
        if (fd != -1) ::close(fd);
        fd = next;
    }
    Stream stream() {
        Stream dir(::fdopendir(fd));
        if (!dir) fail("Read directory");
        fd = -1; // Owned by the stream.
        return dir;
    }
};

Id modification_time(const struct stat& st) noexcept {
#ifdef __APPLE__
    const auto& time = st.st_mtimespec;
#else
    const auto& time = st.st_mtim;
#endif
    // Use unsigned arithmetic to preserve pre-epoch times modulo 2^64.
    return static_cast<Id>(time.tv_sec) * 1'000'000'000 + static_cast<Id>(time.tv_nsec);
}

class PosixDirectory final : public FileSystemBackend {
    std::string path;
    DirectoryFd base;
public:
    explicit PosixDirectory(std::string root)
        : path(std::move(root)), base(AT_FDCWD, path.c_str()) {}

    const std::string& root() const noexcept override { return path; }
    std::string_view name() const noexcept override { return "directory"; }
    char separator() const noexcept override { return '/'; }
    std::unique_ptr<EventFeed> arm() const override {
        return directory_events(path);
    }
    Batch begin(Checkpoint, const Lookup&, bool) override {
        // A new directory may have replaced an unavailable root since the last scan.
        struct stat before{}, after{};
        if (::fstat(base.get(), &before)) fail("Read held directory");
        base.open(AT_FDCWD, path.c_str());
        if (::fstat(base.get(), &after)) fail("Read current directory");
        // A root replacement can race the interval between receiving a
        // branch hint and opening its target. Never apply a partial scan
        // from the old inode to the replacement tree.
        if (before.st_dev != after.st_dev || before.st_ino != after.st_ino) {
            Batch batch;
            batch.mode = SyncMode::rebuild;
            batch.reason = "root_replaced";
            return batch;
        }
        return {};
    }
    void verify(Checkpoint) override {
        struct stat held{}, current{};
        if (::fstat(base.get(), &held) || ::lstat(path.c_str(), &current))
            fail("Verify index root");
        if (held.st_dev != current.st_dev || held.st_ino != current.st_ino)
            throw std::runtime_error("Root changed during scan");
    }
    void list(std::string_view relative, const EntrySink& emit) override {
        // dup would share the stream offset with base. Use a fresh open description.
        DirectoryFd folder(base.get(), ".");
        while (!relative.empty()) {
            auto slash = relative.find('/');
            auto part = relative.substr(0, slash);
            if (part.empty() || part == "." || part == ".." || part.find('\0') != part.npos)
                throw std::runtime_error("Invalid relative directory");
            folder.open(folder.get(), std::string(part).c_str());
            if (slash == relative.npos) break;
            relative.remove_prefix(slash + 1);
        }
        auto dir = folder.stream();
        for (;;) {
            errno = 0;
            auto* item = ::readdir(dir.get());
            if (!item) {
                if (errno) fail("Enumerate directory");
                break;
            }
            std::string_view name(item->d_name);
            if (name == "." || name == "..") continue;
            struct stat st{};
            if (::fstatat(dirfd(dir.get()), item->d_name, &st, AT_SYMLINK_NOFOLLOW))
                fail("Read directory entry");
            const bool directory = S_ISDIR(st.st_mode);
            if (!directory && !S_ISREG(st.st_mode)) continue;
            const Id size = directory ? 0 : static_cast<Id>(st.st_size);
            emit({std::string(name), size, modification_time(st), directory});
        }
    }
};
} // namespace

std::string database_path(const fs::path& db, const std::string& root) {
    if (!db.has_filename() || db.filename() == "." || db.filename() == "..")
        throw std::runtime_error("Expected database filename");
    // Resolve the existing parent before comparing identities, including aliases
    // and case variants on case-insensitive filesystems. Never dereference the file.
    auto parent = fs::canonical(fs::absolute(db).parent_path());
    if (!root.empty()) {
        for (auto p = parent; ; p = p.parent_path()) {
            if (fs::equivalent(p, root))
                throw std::runtime_error("Keep the database outside the indexed directory");
            if (p == p.root_path()) break;
        }
    }
    auto path = parent / db.filename();
    const auto status = fs::symlink_status(path);
    if (!fs::exists(status)) {
        if (root.empty()) throw std::runtime_error("Database does not exist");
    } else if (!fs::is_regular_file(status)) {
        throw std::runtime_error("Expected a regular database file");
    }
    return path.native();
}

std::unique_ptr<FileSystemBackend> open_backend(const fs::path& root, BackendKind kind) {
    if (kind == BackendKind::ntfs)
        throw std::runtime_error("NTFS journal indexing requires Windows");
    if (root.empty()) throw std::runtime_error("Missing index root");
    auto path = fs::absolute(root);
    while (path != path.root_path() && (!path.has_filename() || path.filename() == "."))
        path = path.parent_path();
    // Leave the final component for the atomic O_DIRECTORY | O_NOFOLLOW open.
    // A separate symlink_status followed by canonical(path) would race a rename.
    if (path == path.root_path() || path.filename() == "..")
        path = fs::canonical(path);
    else
        path = fs::canonical(path.parent_path()) / path.filename();
    return std::make_unique<PosixDirectory>(path.native());
}
} // namespace opens
