// SPDX-License-Identifier: GPL-3.0-or-later
// scroll_probe INDEX NEW_REPORT.csv, using desktop_fixture's million-file OSB.
// Drive the real list, not a synthetic model. Reopen the index for comparison
// only after the final GUI memory sample and destruction of the GUI controller.
#include "desktop/frame.hpp"
#include <wx/wx.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

namespace {
using namespace opens;
using namespace opens::desktop;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
constexpr long rows = 1'001'110, stride = static_cast<long>(page_size);
constexpr int pairs = 23, lines = 180, changes = 42, burst = 12;
constexpr int line_start = 2 * pairs, change_start = line_start + lines;
constexpr int steps = change_start + changes;

struct View {
    std::string expression;
    Id generation, total;
    long top;
    std::vector<std::string> paths;
};

struct Report {
    std::ofstream out;
    std::vector<View> views;
    bool complete = false;
    int verify(const std::filesystem::path& path) {
        if (!complete || !out) return 1;
        try {
            Engine engine(path);
            std::map<std::string, SearchSession> sessions;
            std::size_t checked = 0;
            for (const auto& view : views) {
                auto it = sessions.find(view.expression);
                if (it == sessions.end())
                    it = sessions.emplace(view.expression, engine.search(view.expression)).first;
                const auto expected = engine.page(it->second, view.top, view.paths.size());
                if (expected.total != view.total || expected.generation != view.generation ||
                    expected.paths != view.paths) {
                    out << "# mismatch query=" << view.expression << " top=" << view.top
                        << " after_rows=" << checked << std::endl;
                    return 1;
                }
                checked += view.paths.size();
            }
            if (views.size() != steps + 1 || !checked) return 1;
            out << "# passed views=" << views.size() << " checked_rows=" << checked << std::endl;
            return out ? 0 : 1;
        } catch (const std::exception& ex) {
            out << "# verification failed " << ex.what() << std::endl;
            return 1;
        }
    }
};

class ScrollProbe final : public Frame {
    Report& report;
    wxTimer next{this}, timeout{this};
    int step = -1, requests = 0, pages = 0;
    const char* event = "first_screen";
    Time start, last;
    std::size_t cells = 0;
    long target = 0, expected_count = rows;
    Id ticket = 0, generation = 0, worker = 0;
    bool waiting_first = true, active = true, done = false;
    std::string expression;

    void finish(const char* error = nullptr) {
        if (done) return;
        done = true;
        next.Stop();
        timeout.Stop();
        if (error) report.out << "# " << error << " step=" << step << std::endl;
        else report.complete = true;
        Close();
    }
    void record(Time painted, long top, long count, bool crossing) {
        unsigned long long working = 0, bytes = 0, peak = 0;
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX info{};
        if (!GetProcessMemoryInfo(GetCurrentProcess(),
                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&info), sizeof(info)))
            return finish("working set unavailable");
        working = info.WorkingSetSize;
        bytes = info.PrivateUsage;
        peak = info.PeakWorkingSetSize;
#endif
        auto us = [painted](Time t) {
            return std::chrono::duration_cast<std::chrono::microseconds>(painted - t).count();
        };
        report.out << event << ',' << us(start) << ',' << worker << ',' << results->GetItemCount()
                   << ',' << target << ',' << results->cached() << ',' << results->cellsSupplied() - cells
                   << ',' << working << ',' << bytes << ',' << peak << ',' << top << ',' << count
                   << ',' << requests << ',' << us(last) << ',' << crossing << ',' << ticket
                   << ',' << expression << ',' << pages << std::endl;
        if (!report.out) finish("report write failed");
    }

    // Called synchronously for a cache hit, otherwise on delivery of a page.
    // A boundary jump isn't complete until BOTH halves of the viewport exist.
    void inspect() {
        if (!active || waiting_first || done) return;
        results->Update();
        Update();
        const auto painted = Clock::now();
        const long top = results->GetTopItem(), full = results->GetCountPerPage();
        if (top < 0 || full <= 0 || results->GetItemCount() != expected_count)
            return finish("unexpected list extent");
        long end = std::min(expected_count, top + full);
        wxRect rect;
        if (end < expected_count && results->GetItemRect(end, rect) &&
            rect.y < results->GetClientSize().y) ++end; // partially visible bottom row
        if (target < top || target >= end) return finish("target is not visible");
        const bool crossing = top / stride != (end - 1) / stride;
        if (step >= 0 && step < line_start && step % 2 && !crossing)
            return finish("boundary was not crossed");
        View view{expression, generation, static_cast<Id>(expected_count), top, {}};
        view.paths.reserve(end - top);
        for (long i = top; i < end; ++i) {
            // Do not let the explicit path accessor request missing data.
            // Rendering must be sufficient to populate the viewport.
            if (results->GetItemText(i).empty()) return;
            auto path = results->path(i);
            if (path.empty()) return; // wait for the missing page via wx events
            view.paths.push_back(path.utf8_string());
        }
        if (step < line_start || step >= change_start) {
            if (cells == results->cellsSupplied()) return finish("no virtual paint callbacks");
        }
        active = false;
        report.views.push_back(std::move(view));
        record(painted, top, end - top, crossing);
        if (!done) next.StartOnce(8);
    }

    void advance() {
        if (done) return;
        if (++step == steps) return finish();
        active = true;
        worker = 0;
        pages = 0;
        cells = results->cellsSupplied();
        start = last = Clock::now();
        if (step >= line_start && step < change_start) {
            event = "adjacent";
            requests = 1;
            const long before = results->GetTopItem();
            wxRect row;
            if (!results->GetItemRect(before, row) || row.height <= 0 ||
                !results->ScrollList(0, row.height) || results->GetTopItem() != before + 1)
                return finish("single-row scroll failed");
            target = before + 1;
            return inspect();
        }

        // Outrun both 8-entry request queues. Do not pump queued worker
        // replies between jumps, but force native paint for each viewport.
        const bool change = step >= change_start;
        const long range = change ? 1700 : 3400;
        requests = burst;
        for (int j = 0; j < burst; ++j) {
            target = (50 + (step * 211 + j * 107) % range) * stride + 64;
            if (!change && j == burst - 1) {
                // The previous row is always lower, so this lands at the bottom.
                target = (4200 + (step * 347) % 3100) * stride + (step % 2 ? 2 : 64);
                last = Clock::now();
            }
            if (!results->EnsureVisible(target)) return finish("jump failed");
            results->Update();
        }
        if (!change) {
            event = step % 2 ? "boundary_jump" : "burst_jump";
            return inspect();
        }
        // Alternate two equal-sized, disjoint result sets. An old list with
        // the right count must still fail the final path-by-path comparison.
        event = "replace";
        waiting_first = true;
        requests += 4;
        target = 0;
        expected_count = 250'000;
        expression = step % 2 ? "ext:txt" : "ext:bin";
        entry->SetValue(L"path:p0999");
        entry->SetValue(L"path:p099");
        entry->SetValue(L"path:p0");
        last = Clock::now();
        entry->SetValue(text(expression));
        if (results->GetItemCount() || results->cached()) finish("old query still visible");
    }

    void applied(const Reply& r) override {
        if (done || r.kind == Reply::opened) return;
        if (r.kind == Reply::error) return finish(r.text.c_str());
        if (results->cached() > 12) return finish("cache overflow");
        if (r.kind == Reply::first) {
            if (!waiting_first || (ticket && r.ticket < ticket + 4) ||
                r.result.total != static_cast<Id>(expected_count) ||
                entry->GetValue() != text(expression)) return finish("stale or incorrect query");
            waiting_first = false;
            ticket = r.ticket;
            generation = r.result.generation;
        } else if (r.kind != Reply::page || waiting_first || r.ticket != ticket ||
                   r.result.generation != generation || r.result.total != static_cast<Id>(expected_count)) {
            return finish("stale or unexpected reply");
        }
        if (active) {
            if (r.kind == Reply::page) ++pages;
            worker += r.micros;
            inspect();
        }
    }
public:
    explicit ScrollProbe(Report& state) : report(state) {
        Bind(wxEVT_TIMER, [this](wxTimerEvent& e) {
            if (e.GetId() == timeout.GetId()) finish("timeout");
            else if (e.GetId() == next.GetId()) advance();
            else e.Skip();
        });
    }
    void begin(const std::filesystem::path& db) {
        report.out << "event,elapsed_us,worker_us,total,row,cached_pages,cells,working_bytes,"
            "private_bytes,peak_working_bytes,first_row,visible_rows,requests,last_us,cross_page,"
            "ticket,query,page_replies" << std::endl;
        Update();
        event = "baseline";
        start = last = Clock::now();
        record(start, 0, 0, false);
        if (done) return;
        timeout.StartOnce(60000);
        event = "first_screen";
        requests = 1;
        start = last = Clock::now();
        open({db, {}});
    }
};

class ScrollApp final : public wxApp {
    Report report;
    std::filesystem::path index;
    bool OnInit() override {
        if (argc != 3) return false;
        index = native(argv[1]);
        const auto output = native(argv[2]);
        if (!std::filesystem::is_regular_file(index) ||
            std::filesystem::exists(std::filesystem::symlink_status(output))) return false;
        report.out.open(output);
        if (!report.out) return false;
        auto* win = new ScrollProbe(report);
        win->Show();
        win->CallAfter([this, win]{ win->begin(index); });
        return true;
    }
    int OnRun() override {
        wxApp::OnRun();
        return report.verify(index);
    }
};
} // namespace
wxIMPLEMENT_APP(ScrollApp);
