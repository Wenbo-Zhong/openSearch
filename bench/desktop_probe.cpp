// SPDX-License-Identifier: GPL-3.0-or-later
// Drive the production wxWidgets frame in a visible window. Requires the
// deterministic million-row OSB from desktop_fixture, and a NEW report path.
#include "desktop/frame.hpp"
#include <wx/wx.h>
#include <chrono>
#include <fstream>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

namespace {
using namespace opens::desktop;
using Clock = std::chrono::steady_clock;
struct Trial {
    const char* label;
    const wchar_t* query;
    long total;
};
constexpr Trial trials[] = {
    {"unique", L"id0999999", 1}, {"extension", L"ext:txt", 250000},
    {"unicode", L"资料", 333334}, {"folder", L"folder:", 1110},
    {"missing", L"no_such_match", 0}, {"all_files", L"file:", 1000000},
    {"rapid", L"id0000001", 1}
};
constexpr int rounds = 21, jumps = 61;
int exit_code = 1;

class Probe final : public Frame {
    std::ofstream out;
    wxTimer next{this}, timeout{this};
    int step = -1;
    long target = -1;
    Clock::time_point start;
    std::size_t baseline = 0;
    bool done = false;
    void finish(const char* reason) {
        if (done) return;
        done = true;
        next.Stop();
        timeout.Stop();
        out << "# " << reason << " step=" << step << std::endl;
        if (std::string_view(reason) == "passed" && out) exit_code = 0;
        Close();
    }
    void record(const char* name, const Reply& r, long row) {
        const auto now = Clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - start).count();
        unsigned long long working = 0, bytes = 0, peak = 0;
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX info{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&info),
                                 sizeof(info))) {
            working = info.WorkingSetSize;
            bytes = info.PrivateUsage;
            peak = info.PeakWorkingSetSize;
        }
#endif
        out << name << ',' << elapsed << ',' << r.micros << ',' << r.result.total << ',' << row
            << ',' << results->cached() << ',' << results->cellsSupplied() - baseline << ','
            << working << ',' << bytes << ',' << peak << std::endl;
    }
    void advance() {
        if (++step == jumps + rounds * int(std::size(trials))) return finish("passed");
        baseline = results->cellsSupplied();
        start = Clock::now();
        if (step < jumps) {
            // Non-adjacent deep pages. The last row also tests a short final page.
            target = step == 0 ? 1001109 : (4000 + (step * 1777) % 3700) * 128 + 63;
            if (!results->EnsureVisible(target)) return finish("cannot scroll");
            results->Update();
            return;
        }
        const auto& trial = trials[(step - jumps) % std::size(trials)];
        if (std::string_view(trial.label) == "rapid") {
            entry->SetValue(L"path:p0999");
            entry->SetValue(L"path:p099");
            entry->SetValue(L"path:p09");
            entry->SetValue(L"path:p0");
        }
        entry->SetValue(trial.query);
    }
    void applied(const Reply& r) override {
        if (done) return;
        if (r.kind == Reply::error) {
            out << "# " << r.text << std::endl;
            return finish("error");
        }
        if (r.kind == Reply::opened) {
            record("open", r, -1);
            return;
        }
        if (step < 0) {
            if (r.kind != Reply::first || results->GetItemCount() != 1001110)
                return finish("initial count mismatch");
        } else if (step < jumps) {
            if (r.kind != Reply::page || target < static_cast<long>(r.offset) ||
                target >= static_cast<long>(r.offset + r.result.paths.size())) return;
        } else if (r.kind != Reply::first) return;
        results->Update();
        Update();
        if (results->cached() > 12) return finish("cache overflow");
        if (results->GetItemCount() && results->cellsSupplied() == baseline)
            return finish("no virtual cell callbacks");
        if (step < 0) record("first_screen", r, 0);
        else if (step < jumps) {
            if (results->path(target).empty() || results->GetTopItem() > target ||
                results->GetTopItem() + results->GetCountPerPage() < target)
                return finish("row not visible");
            record("deep_jump", r, target);
        } else {
            const auto& trial = trials[(step - jumps) % std::size(trials)];
            if (results->GetItemCount() != trial.total ||
                (trial.total == 1 && !results->path(0).Contains(trial.query)))
                return finish("wrong result");
            record(trial.label, r, 0);
        }
        next.StartOnce(12);
    }
public:
    explicit Probe(const std::filesystem::path& path) : out(path) {
        Bind(wxEVT_TIMER, [this](wxTimerEvent& e) {
            if (e.GetId() == timeout.GetId()) finish("timeout");
            else advance();
        });
        out << "event,elapsed_us,worker_us,total,row,cached_pages,cells,working_bytes,private_bytes,peak_working_bytes"
            << std::endl;
    }
    void begin(Source source) {
        Update();
        start = Clock::now();
        record("baseline", {Reply::opened, 0}, -1);
        timeout.StartOnce(60000);
        start = Clock::now();
        open(std::move(source));
    }
};

class ProbeApp final : public wxApp {
    bool OnInit() override {
        if (argc != 3 || std::filesystem::exists(native(argv[2]))) return false;
        auto* win = new Probe(native(argv[2]));
        win->Show();
        win->CallAfter([this, win]{ win->begin({native(argv[1]), {}}); });
        return true;
    }
    int OnRun() override { wxApp::OnRun(); return exit_code; }
};
}
wxIMPLEMENT_APP(ProbeApp);
