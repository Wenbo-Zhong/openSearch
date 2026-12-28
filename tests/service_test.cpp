// SPDX-License-Identifier: GPL-3.0-or-later
// Real named-pipe client/server integration, using only isolated test roots.
#include "service_client.hpp"
#include <windows.h>
#include <aclapi.h>
#include <shellapi.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>

namespace {
using namespace opens;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr std::size_t count = 300;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
template<class Error> void expect(auto run, const char* reason) {
    try { run(); } catch (const Error&) { return; }
    throw std::runtime_error(reason);
}
std::wstring unique_id() {
    std::random_device random;
    std::wstring result;
    for (unsigned i = 0; i < 32; ++i) result += L"0123456789abcdef"[random() % 16];
    return result;
}
void create(const fs::path& path) {
    std::ofstream file(path, std::ios::binary);
    file << "data";
    file.close();
    check(file.good(), "Fixture file creation failed");
}
std::string item(std::size_t i) { return "item-" + std::to_string(1000+i) + ".txt"; }

struct Temp {
    fs::path base, db, a, b, vault;
    explicit Temp(const std::wstring& id)
        : base(fs::current_path() / (L"service test " + id)), db(base / "db"),
          a(base / "drive-a"), b(base / "drive-b"), vault(b / "vault") {
        check(fs::create_directory(base), "Test directory exists");
    }
    void populate() const {
        for (const auto& path : {db, a, b, vault})
            check(fs::create_directory(path), "Fixture directory creation failed");
        for (std::size_t i = 0; i < count; ++i) {
            create(a / item(i));
            create(b / item(i));
        }
        create(vault / "private-marker.bin");
    }
    ~Temp() { std::error_code ec; fs::remove_all(base, ec); }
};

struct Pipe {
    Handle read{nullptr, CloseHandle}, write{nullptr, CloseHandle};
    explicit Pipe(bool parent_reads) {
        SECURITY_ATTRIBUTES attr{sizeof(attr), nullptr, TRUE};
        HANDLE r, w;
        check(CreatePipe(&r, &w, &attr, 0), "Cannot create service stdio");
        read.reset(r);
        write.reset(w);
        check(SetHandleInformation(parent_reads ? r : w, HANDLE_FLAG_INHERIT, 0),
              "Cannot isolate parent stdio");
    }
};

class Console {
    Pipe input{false}, output{true};
    Handle process{nullptr, CloseHandle};
public:
    Console(const fs::path& exe, const Temp& temp) {
        auto command = L"\"" + exe.wstring() + L"\" --console";
        for (auto& p : {temp.db, temp.a, temp.b}) command += L" \"" + p.wstring() + L"\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input.read.get();
        startup.hStdOutput = output.write.get();
        startup.hStdError = output.write.get();
        PROCESS_INFORMATION child{};
        check(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
              CREATE_NO_WINDOW, nullptr, temp.base.c_str(), &startup, &child), "Cannot start console");
        process.reset(child.hProcess);
        CloseHandle(child.hThread);
        input.read.reset();
        output.write.reset();
    }
    void ready() const {
        std::string line;
        auto deadline = Clock::now() + 20s;
        while (Clock::now() < deadline && line.size() < 32) {
            DWORD available = 0;
            check(PeekNamedPipe(output.read.get(), nullptr, 0, nullptr, &available, nullptr),
                  "Console exited before ready");
            if (!available) {
                std::this_thread::sleep_for(10ms);
                continue;
            }
            char c;
            DWORD n;
            check(ReadFile(output.read.get(), &c, 1, &n, nullptr) && n == 1, "Cannot read readiness");
            if (c == '\n') {
                check(line == "READY", "Unexpected console response");
                return;
            }
            if (c != '\r') line += c;
        }
        throw std::runtime_error("Service readiness timeout");
    }
    void stop() {
        DWORD n = 0;
        check(WriteFile(input.write.get(), "\n", 1, &n, nullptr) && n == 1, "Stop signal failed");
        input.write.reset();
        DWORD code = 1;
        check(WaitForSingleObject(process.get(), 10000) == WAIT_OBJECT_0 &&
              GetExitCodeProcess(process.get(), &code), "Console did not exit cleanly");
        if (code) {
            char buf[1024];
            if (ReadFile(output.read.get(),buf,sizeof(buf),&n,nullptr)) std::cerr.write(buf,n);
            throw std::runtime_error("Console exit " + std::to_string(code));
        }
        process.reset();
    }
    ~Console() {
        if (!process) return;
        input.write.reset();
        if (WaitForSingleObject(process.get(), 2000) == WAIT_TIMEOUT) {
            TerminateProcess(process.get(), 1);
            WaitForSingleObject(process.get(), 5000);
        }
        DWORD n;
        char buf[1024];
        if (ReadFile(output.read.get(),buf,sizeof(buf),&n,nullptr)) std::cerr.write(buf,n);
    }
};

// Hold WRITE_DAC before denying listing. Only this temporary directory changes,
// its children inherit no denial, and restoration does not require reopening it.
class DenyList {
    Handle dir{nullptr, CloseHandle};
    PSECURITY_DESCRIPTOR original = nullptr;
    PACL saved = nullptr;
public:
    explicit DenyList(const fs::path& path) {
        auto h = CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                  FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        check(h != INVALID_HANDLE_VALUE, "Cannot edit test directory ACL");
        dir.reset(h);
        check(GetSecurityInfo(dir.get(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
              &saved, nullptr, &original) == ERROR_SUCCESS, "Cannot read test directory ACL");
    }
    void deny() const {
        HANDLE raw;
        check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw), "Cannot query test user");
        Handle token(raw, CloseHandle);
        DWORD size = 0;
        GetTokenInformation(raw, TokenUser, nullptr, 0, &size);
        std::vector<BYTE> user(size);
        check(GetTokenInformation(raw, TokenUser, user.data(), size, &size), "Missing test SID");
        EXPLICIT_ACCESSW rule{};
        rule.grfAccessPermissions = FILE_LIST_DIRECTORY;
        rule.grfAccessMode = DENY_ACCESS;
        rule.grfInheritance = NO_INHERITANCE;
        BuildTrusteeWithSidW(&rule.Trustee, reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid);
        PACL updated = nullptr;
        check(SetEntriesInAclW(1, &rule, saved, &updated) == ERROR_SUCCESS, "Cannot build test ACL");
        auto rc = SetSecurityInfo(dir.get(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                  nullptr, nullptr, updated, nullptr);
        LocalFree(updated);
        check(rc == ERROR_SUCCESS, "Cannot set test ACL");
    }
    ~DenyList() {
        SetSecurityInfo(dir.get(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                        nullptr, nullptr, saved, nullptr);
        LocalFree(original);
    }
};

Result search(ServiceClient& client, std::string_view query) {
    std::optional<std::size_t> selected;
    std::size_t offset = 0;
    auto result = client.search(query, 0, 0, "", selected, offset);
    check(!selected && !offset, "Unexpected selection");
    return result;
}

void check_acl(const Temp& temp) {
    ServiceClient before;
    check(search(before, "private-marker").total == 1, "Missing test marker before ACL change");
    {
        DenyList acl(temp.vault);
        acl.deny();
        auto denied = CreateFileW(temp.vault.c_str(), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (denied != INVALID_HANDLE_VALUE) {
            CloseHandle(denied);
            throw std::runtime_error("Directory denial was ineffective");
        }
        check(GetLastError() == ERROR_ACCESS_DENIED, "Unexpected directory error");
        expect<StaleSearch>([&]{ before.page(0, 1); }, "Denied page leaked from existing cursor");
        ServiceClient restricted;
        check(search(restricted, "private-marker").total == 0, "Restricted marker leaked");
        check(search(restricted, "file:").total == 2 * count + 1, "Restricted count leaked");
    }
    ServiceClient after;
    check(search(after, "private-marker").total == 1, "Original marker visibility not restored");
}

void measure(const char* label, auto call) {
    std::vector<double> us;
    for (int i = -3; i < 31; ++i) {
        auto start = Clock::now();
        auto result = call();
        auto elapsed = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
        check(result.total == count * 2 && result.paths.size() == 128, "Timed query incomplete");
        if (i >= 0) us.push_back(elapsed);
    }
    std::sort(us.begin(), us.end());
    std::cout << std::fixed << std::setprecision(3)
              << R"({"measure":")" << label << R"(","n":31,"p50_us":)" << us[15]
              << R"(,"p95_us":)" << us[29] << "}\n";
}

void exercise(const Temp& temp) {
    ServiceClient all, narrow;
    check(!all.status().empty(), "Missing service status");
    auto begin = search(all, "");
    check(begin.total == 2 * count + 2 && begin.paths.size() == 128, "Initial total mismatch");
    measure("ipc_search_and_first_128", [&]{ return search(all, "ext:txt"); });
    measure("ipc_boundary_128", [&]{ return all.page(count - 64, 128); });
    auto pair = search(narrow, "item-1000");
    check(pair.total == 2 && pair.paths.size() == 2, "Second cursor query failed");
    const auto selected = pair.paths.at(1);
    auto span = all.page(count - 5, 10);
    check(span.total == count*2 && span.paths.size() == 10 && span.info.size() == 10,
          "Incorrect boundary page size");
    for (std::size_t j = 0; j < 10; ++j) {
        auto suffix = std::string(j < 5 ? "drive-a\\" : "drive-b\\") + item((count - 5 + j) % count);
        check(span.paths[j].ends_with(suffix) && span.info[j].size == 4 && !span.info[j].directory,
              "Wrong boundary row or metadata");
    }
    check(all.page(count*2, 128).paths.empty(), "Expected empty tail");
    std::optional<std::size_t> row;
    std::size_t offset = 0;
    auto view = all.search("ext:txt", 252, 24, selected, row, offset);
    check(row == count && offset == 128 && view.paths.size() == 256 &&
          view.paths.at(*row-offset) == selected, "Incorrect selection or viewport");
    check(narrow.page(1, 1).paths.at(0) == selected, "Client state mixed");

    std::stop_source cancel;
    cancel.request_stop();
    expect<SearchCancelled>([&]{ all.page(0, 1, cancel.get_token()); }, "Cancellation ignored");
    check(search(all, "ext:txt").total == 2*count, "Reconnect after cancellation failed");
    check(!all.changed() && !narrow.changed(), "Unexpected change");
    create(temp.a / "a-added.txt");
    const auto deadline = Clock::now() + 10s;
    while (!all.changed()) {
        check(Clock::now() < deadline, "Missed update");
        std::this_thread::sleep_for(10ms);
    }
    expect<StaleSearch>([&]{ all.page(0, 1); }, "Stale page served");
    expect<StaleSearch>([&]{ narrow.page(0, 1); }, "Unrelated query retained stale cursor");
    view = all.search("ext:txt", 252, 24, selected, row, offset);
    check(view.total == 2*count + 1 && row == count + 1 && view.paths.at(*row-offset) == selected,
          "Cross-drive selection not relocated");
}
} // namespace

int main() try {
    int argc = 0;
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    auto release = [](LPWSTR* p) { LocalFree(reinterpret_cast<HLOCAL>(p)); };
    std::unique_ptr<LPWSTR, decltype(release)> cleanup(argv, release);
    check(argv && argc == 2, "Usage: service_test.exe <opensearch-service.exe>");
    const auto exe = fs::canonical(argv[1]);
    auto id = unique_id();
    check(SetEnvironmentVariableW(L"OPEN_SEARCH_TEST_PIPE", id.c_str()), "Cannot set test pipe");
    Temp temp(id);
    temp.populate();
    for (bool restart : {false, true}) {
        Console service(exe, temp);
        service.ready();
        if (restart) {
            ServiceClient client;
            check(search(client, "ext:txt").total == count*2 + 1, "Restart lost update");
        } else {
            exercise(temp);
            check_acl(temp);
        }
        service.stop();
    }
    std::cout << "Service sessions, ACL, cancellation, paging, updates and restart passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
