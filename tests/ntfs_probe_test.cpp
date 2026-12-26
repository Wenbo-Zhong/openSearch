// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/windows/ntfs_io.hpp"
#include "platform/windows/win.hpp"

#include <windows.h>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace opens;
namespace fs = std::filesystem;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Fixture {
    fs::path root = fs::current_path() / ("probe-" + std::to_string(GetCurrentProcessId()) +
                                         "-" + std::to_string(GetTickCount64()));
    Fixture() { check(fs::create_directory(root),"Cannot create isolated fixture"); }
    ~Fixture() { std::error_code ec; fs::remove_all(root,ec); }
};

Entry stat(const fs::path& path) {
    auto raw = CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    if (raw == INVALID_HANDLE_VALUE) win_error("Open probe fixture",GetLastError());
    std::unique_ptr<void,decltype(&CloseHandle)> file(raw,CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    check(GetFileInformationByHandle(raw,&info),"Cannot stat fixture");
    const auto& m = info.ftLastWriteTime;
    return {utf8(path.filename().native()),(Id(info.nFileSizeHigh) << 32) | info.nFileSizeLow,
            (Id(m.dwHighDateTime) << 32) | m.dwLowDateTime,
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
            (Id(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
}
} // namespace

int main() try {
    const Fixture fixture;
    const auto base = utf8(fixture.root.native());
    const auto dir = fixture.root / L"\u76ee\u5f55";
    const auto file = dir / L"Mixed-\U0001F600-name.txt";
    check(fs::create_directory(dir),"Cannot create subdirectory");
    const auto parent = stat(dir);
    const auto root = stat(fixture.root);
    const auto folder = ntfs_probe(base,"",root.ref,parent.name);
    check(folder.state == ProbeState::present && folder.entry.directory &&
          folder.entry.ref == parent.ref && folder.entry.size == 0 &&
          folder.parent_mtime == root.mtime,"Ordinary directory lookup failed");
    const auto probe = [&](std::string_view name) {
        return ntfs_probe(base,parent.name,parent.ref,name);
    };
    const auto name = utf8(file.filename().native());
    check(probe(name).state == ProbeState::missing,"Empty directory should give definite absence");
    std::ofstream(file,std::ios::binary) << "12345";
    const auto actual = stat(file);
    const auto present = probe(name);
    check(present.state == ProbeState::present && present.entry.name == name &&
          !present.entry.directory && present.entry.ref == actual.ref &&
          present.entry.size == 5 && present.entry.mtime == actual.mtime &&
          present.parent_mtime == stat(dir).mtime,"Single-file metadata mismatch");

    check(probe("m"+name.substr(1)).state != ProbeState::present,"Case alias accepted");
    wchar_t short_path[32768];
    const auto n = GetShortPathNameW(file.c_str(),short_path,32768);
    if (n && n < 32768) {
        const auto alias = utf8(fs::path(short_path).filename().native());
        if (alias != name) check(probe(alias).state != ProbeState::present,"DOS alias accepted");
    }
    for (const auto* invalid : {"", ".", "..", "a/b", "a\\b", ":stream", "*", "?", "<", ">", "\""}) {
        check(probe(invalid).state == ProbeState::uncertain,"Ambiguous component accepted");
    }
    check(probe(std::string_view("a\0b",3)).state == ProbeState::uncertain &&
          probe(std::string(256,'a')).state == ProbeState::uncertain &&
          ntfs_probe(base,parent.name,0,name).state == ProbeState::uncertain &&
          ntfs_probe(base,parent.name,root.ref,name).state == ProbeState::uncertain &&
          ntfs_probe(base,"..",parent.ref,name).state == ProbeState::uncertain &&
          ntfs_probe(base,"absent",parent.ref,name).state == ProbeState::uncertain,
          "Invalid path or parent identity accepted");

    const auto alias = dir / "alias";
    fs::create_hard_link(file,alias);
    check(probe(name).state == ProbeState::multiple_links &&
          probe("alias").state == ProbeState::multiple_links,"Hard link accepted");
    fs::remove(alias);
    // Developer Mode may allow an unprivileged symlink. Never request elevation.
    if (CreateSymbolicLinkW(alias.c_str(),file.c_str(),SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        check(probe("alias").state == ProbeState::uncertain,"Reparse point accepted");
        fs::remove(alias);
    }
    const auto moved = dir / "moved.txt";
    fs::rename(file,moved);
    const auto renamed = probe("moved.txt");
    check(probe(name).state == ProbeState::missing && renamed.state == ProbeState::present &&
          renamed.entry.ref == actual.ref,"Rename identity mismatch");
    fs::remove(moved);
    const auto gone = probe("moved.txt");
    check(gone.state == ProbeState::missing && gone.parent_mtime == stat(dir).mtime,
          "Delete or parent timestamp mismatch");
    std::cout << "NTFS named probes passed\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
