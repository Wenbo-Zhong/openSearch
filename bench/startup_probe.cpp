// SPDX-License-Identifier: GPL-3.0-or-later
// Windows visible startup measurement. The launcher supplies a cross-process
// QPC timestamp. A paint with real list data must finish before verification.
#include "desktop/frame.hpp"
#include <wx/wx.h>
#include <wx/file.h>
#include <windows.h>
#include <commctrl.h>
#include <psapi.h>
#include <algorithm>
#include <sstream>

namespace {
using namespace opens::desktop;
using Tick = long long;
Tick now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
Tick elapsed(Tick a, Tick b) {
    static const auto hz = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    return (b - a) * 1000000 / hz;
}
int exit_code = 1;

struct Timing {
    Tick launch, init, frame, shown, begin, prepared;
    Tick open_event, open_done, query_event, query_done, painted, settled;
    Tick restore, query, paint;
    std::size_t cells = 0;
};

class Probe final : public Frame {
    Timing& t;
    wxString filename, root;
    Tick message = 0;
    wxTimer timeout{this};
    bool done = false;
    HWND list() const { return reinterpret_cast<HWND>(results->GetHandle()); }

    static LRESULT CALLBACK observe(HWND window, UINT msg, WPARAM w, LPARAM l,
                                    UINT_PTR, DWORD_PTR data) {
        auto& self = *reinterpret_cast<Probe*>(data);
        if (msg != WM_PAINT || self.t.painted) return DefSubclassProc(window, msg, w, l);
        const auto before = self.results->cellsSupplied();
        const Tick start = now();
        const auto result = DefSubclassProc(window, msg, w, l);
        const Tick end = now();
        const auto cells = self.results->cellsSupplied() - before;
        if (cells && IsWindowVisible(window) && self.results->GetItemCount() == 1001110) {
            self.t.cells = cells;
            self.t.paint = elapsed(start, end);
            self.t.painted = end;
        }
        return result;
    }
    bool TryBefore(wxEvent& e) override {
        if (dynamic_cast<wxThreadEvent*>(&e)) message = now();
        return Frame::TryBefore(e);
    }
    void finish(bool success) {
        if (done) return;
        done = true;
        timeout.Stop();
        RemoveWindowSubclass(list(), observe, 1);
        exit_code = success ? 0 : 1;
        Close();
    }
    bool verify(const Reply& reply) {
        // Check only after recording paint counters and all timestamps.
        // Explicit GetItemText calls would otherwise count as paint requests.
        if (!t.painted || !IsShownOnScreen() || IsIconized() || !results->IsShownOnScreen() ||
            results->GetTopItem() != 0 || results->GetItemCount() != 1001110 ||
            reply.result.total != 1001110 || reply.offset != 0 || !reply.result.generation ||
            reply.result.paths.size() != page_size || entry->GetValue() != "") return false;
        long n = results->GetCountPerPage();
        wxRect bounds;
        if (results->GetItemRect(n, bounds) && bounds.y < results->GetClientSize().y) ++n;
        if (n <= 0 || n > 100 || t.cells < static_cast<std::size_t>(n) * 4) return false;
        for (long row = 0; row < n; ++row) {
            auto name = wxString::Format("batch%04ld", row);
            auto folder = wxString::Format("group%04ld", row / 10);
            auto path = root + "\\" + folder + "\\" + name;
            if (results->path(row) != path || text(reply.result.paths.at(row)) != path ||
                results->GetItemText(row, 0) != name || results->GetItemText(row, 1) != folder ||
                results->GetItemText(row, 2) != L"文件夹" || results->GetItemText(row, 3) != L"—")
                return false;
        }
        const bool early = t.begin < t.shown;
        if (t.launch > t.init || t.init > t.frame || t.frame > std::min(t.begin,t.shown) ||
            (early && t.prepared > t.shown) ||
            t.begin > t.prepared || t.prepared > t.open_event || t.open_event > t.open_done ||
            t.open_done > t.query_event || t.query_event > t.query_done ||
            t.painted < t.query_event || t.painted > t.settled) return false;
        PROCESS_MEMORY_COUNTERS info{};
        if (!GetProcessMemoryInfo(GetCurrentProcess(), &info, sizeof(info))) return false;
        std::ostringstream csv;
        csv << "total_us,open_us,restore_us,query_us,paint_us,launch_init_us,frame_us,show_us,"
               "ready_us,open_setup_us,open_dispatch_us,open_handler_us,first_dispatch_us,"
               "first_handler_us,flush_us,first_paint_us,checked_rows,records,generation,cells,peak_bytes\n"
            << elapsed(t.launch, t.settled) << ',' << elapsed(t.begin, t.settled) << ','
            << t.restore << ',' << t.query << ',' << t.paint << ','
            << elapsed(t.launch, t.init) << ',' << elapsed(t.init, t.frame) << ','
            << elapsed(early ? t.prepared : t.frame, t.shown) << ','
            << (early ? 0 : elapsed(t.shown, t.begin)) << ','
            << elapsed(t.begin, t.prepared) << ',' << elapsed(t.begin, t.open_event) << ','
            << elapsed(t.open_event, t.open_done) << ',' << elapsed(t.open_done, t.query_event) << ','
            << elapsed(t.query_event, t.query_done) << ',' << elapsed(t.query_done, t.settled) << ','
            << elapsed(t.begin, t.painted) << ',' << n << ',' << reply.result.total << ','
            << reply.result.generation << ',' << t.cells << ',' << info.PeakWorkingSetSize << '\n';
        const auto data = csv.str();
        wxFile file;
        return file.Create(filename, false) && file.Write(data.data(), data.size()) == data.size() &&
               file.Close();
    }
    void applied(const Reply& r) override {
        if (done) return;
        if (r.kind == Reply::opened) {
            t.open_done = now();
            t.open_event = message;
            t.restore = r.micros;
            root = text(r.text);
        } else if (r.kind == Reply::first) {
            t.query_done = now();
            t.query_event = message;
            t.query = r.micros;
            results->Update();
            Update();
            t.settled = now();
            finish(verify(r));
        } else finish(false);
    }
public:
    Probe(Timing& times, wxString output) : t(times), filename(std::move(output)) {
        Bind(wxEVT_TIMER, [this](wxTimerEvent&){ finish(false); }, timeout.GetId());
    }
    bool arm() {
        timeout.StartOnce(15000);
        return SetWindowSubclass(list(), observe, 1, reinterpret_cast<DWORD_PTR>(this));
    }
    void begin(Source source, bool ready) {
        if (ready) Update();
        t.begin = now();
        open(std::move(source));
        t.prepared = now();
    }
};

class StartupApp final : public wxApp {
    Timing times{};
    bool OnInit() override {
        times.init = now();
        SetAppName("openSearch");
        if (argc != 5 || !wxString(argv[4]).ToLongLong(&times.launch) || times.launch <= 0 ||
            wxFileExists(argv[2]) || !wxFileExists(argv[1])) return false;
        const bool ready = wxString(argv[3]) == "ready";
        if (!ready && wxString(argv[3]) != "launch") return false;
        auto* win = new Probe(times, argv[2]);
        if (!win->arm()) { win->Destroy(); return false; }
        times.frame = now();
        // In launch mode follow the order in the corresponding main.cpp.
        // The v0.6.0 and v0.6.1 baselines show the window before opening.
#ifdef OPEN_BEFORE_SHOW
        if (!ready) win->begin({native(argv[1]), {}}, false);
#endif
        win->Show();
        times.shown = now();
        if (ready) win->CallAfter([this, win]{ win->begin({native(argv[1]), {}}, true); });
#ifndef OPEN_BEFORE_SHOW
        else win->begin({native(argv[1]), {}}, false);
#endif
        return true;
    }
    int OnRun() override { wxApp::OnRun(); return exit_code; }
};
}
wxIMPLEMENT_APP(StartupApp);
