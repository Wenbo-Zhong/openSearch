// SPDX-License-Identifier: GPL-3.0-or-later
#include "ntfs.hpp"
#include "ntfs_io.hpp"
#include <optional>

namespace opens {
namespace {
class NativeSource final : public NtfsSource {
    std::string root;
    std::optional<NtfsIo> volume;
public:
    explicit NativeSource(const std::string& path) : root(path) { query(); }
    std::unique_ptr<EventFeed> wakeups() const override {
        try { return ntfs_wakeups(root); }
        catch (const std::runtime_error&) { return NtfsSource::wakeups(); }
    }
    Journal query() override {
        if (!volume) volume.emplace(root);
        try { return volume->query(); }
        catch (...) { volume.reset(); throw; }
    }
    void enumerate(const Accept& emit) override { volume->enumerate(emit); }
    Id read(Id journal,Id cursor,const Accept& emit) override {
        return volume->read(journal,cursor,emit);
    }
    void list(std::string_view relative, Id expected, const EntrySink& emit) override {
        ntfs_list(root,relative,expected,emit);
    }
    Probe probe(std::string_view parent, Id expected, std::string_view leaf) override {
        return ntfs_probe(root,parent,expected,leaf);
    }
    bool parallel_probes() const noexcept override { return true; }
};
}
std::unique_ptr<FileSystemBackend> open_ntfs(const std::string& root) {
    return make_ntfs(root,std::make_unique<NativeSource>(root));
}
} // namespace opens
