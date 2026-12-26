// SPDX-License-Identifier: GPL-3.0-or-later
// refresh_probe NEW_REPORT.csv NEW_TEMP_FOLDER
// Visible wxWidgets window, a real directory watcher and an OSB outside the
// watched tree. Both arguments must be new siblings or have existing parents.
#include "desktop/frame.hpp"
#include <wx/file.h>
#include <wx/wx.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <stdexcept>

namespace {
using namespace opens::desktop;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;
constexpr int rounds = 21;
constexpr const char* events[] = {"create_before", "delete_before", "rename_selected", "delete_selected"};
int exit_code = 1;

void check(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}
wxString display(const fs::path& path) {
    const auto u8 = path.u8string();
    return text(std::string(u8.begin(), u8.end()));
}
std::string numbered(int n) {
    return std::to_string(10000 + n).substr(1);
}
void create_file(const fs::path& path) {
    wxFile file;
    check(file.Create(display(path), false) && file.Close(), "file create failed");
}

// Owned by wxApp, outliving the frame, controller and open OSB handles.
struct Fixture {
    fs::path folder, root, db;
    std::vector<std::string> names;
    wxFile report;
    bool own_folder = false, own_root = false;

    bool write(const std::string& line) {
        return report.Write(line.data(), line.size()) == line.size();
    }
    void setup(const fs::path& csv, const fs::path& temp) {
        check(report.Create(display(csv), false), "report already exists or cannot be created");
        folder = fs::canonical(temp.parent_path()) / temp.filename();
        root = folder / "files";
        db = folder / "live.osb";
        check(fs::create_directory(folder), "expected a new temporary directory");
        own_folder = true;
        check(fs::create_directory(root), "cannot create watched directory");
        own_root = true;
        for (int i = 0; i < 512; ++i) {
            auto name = "m" + numbered(i) + ".txt";
            create_file(root / name);
            names.push_back(std::move(name));
        }
        check(write("event,round,elapsed_us,verify_us,generation,total,expected_row,selected_row,"
                    "selection_ok,paths_ok,visible_ok,anchor_visible,cached_pages,cells,top,focused_row\n"),
              "cannot write CSV");
    }
    // Never recurse, remove foreign entries, or clean up a pre-existing tree.
    bool cleanup() {
        if (!own_folder) return true;
        std::error_code ec;
        if (!fs::is_directory(fs::symlink_status(folder, ec))) return false;
        if (own_root) {
            if (!fs::is_directory(fs::symlink_status(root, ec))) return false;
            for (const auto& name : names) fs::remove(root / name, ec);
            fs::remove(root, ec);
            fs::remove(db, ec);
            fs::remove(folder / "live.osb.lock", ec);
        }
        return fs::remove(folder, ec);
    }
};

class Probe final : public Frame {
    enum Stage { opening, armed, waiting, painting, checking, stopped } stage = opening;
    Fixture& data;
    wxTimer next{this}, deadline{this}, retry{this};
    wxString prefix;
    int step = -1, lost = 0;
    opens::Id generation = 0;
    Clock::time_point start{};
    long expected = -1, anchor = -1, top = -1, last = -1;
    long long elapsed = 0;
    std::size_t baseline = 0, cells = 0;
    bool visible_ok = false;

    void finish(const std::string& why) {
        if (stage == stopped) return;
        stage = stopped;
        next.Stop();
        deadline.Stop();
        retry.Stop();
        const auto line = "# " + why + " step=" + std::to_string(step)
                        + " selection_failures=" + std::to_string(lost) + "\n";
        if (data.write(line) && why == "passed") exit_code = 0;
        Close();
    }
    long long micros() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    }
    wxString path(long row) const { return prefix + text(data.names.at(row)); }

    void mutate() {
        auto& names = data.names;
        const int round = step / 4;
        const auto front = "a" + numbered(round) + ".txt";
        // The renamed item is immediately before m0384.txt (then m0385,
        // etc.). Its subsequent deletion leaves a different item at row 383.
        const auto renamed = "m" + numbered(384 + round) + "-renamed.txt";
        const long before = step % 4 == 1 ? 256 : step % 4 == 3 ? 383 : 255;
        expected = step % 4 == 0 ? 256 : step % 4 == 1 ? 255 : -1;
        anchor = expected < 0 ? before : expected;
        const auto selected = names.at(before);
        // Position the anchor away from the edge of the viewport, but right
        // on a 128-row cache boundary. Re-arm even if the old GUI lost it.
        results->SetFocus();
        results->EnsureVisible(before - 5);
        results->EnsureVisible(before + 5);
        results->EnsureVisible(before);
        results->Select(before);
        results->Focus(before);
        results->Update();
        check(results->GetFirstSelected() == before && results->path(before) == path(before),
              "cannot prepare selection");
        stage = waiting;
        baseline = results->cellsSupplied();
        cells = 0;
        elapsed = 0;
        visible_ok = false;
        top = last = -1;
        deadline.StartOnce(6000);
        switch (step % 4) {
            case 0:
                create_file(data.root / front);
                start = Clock::now();
                names.insert(names.begin(), front);
                break;
            case 1:
                check(names.front() == front && fs::remove(data.root / front), "front deletion failed");
                start = Clock::now();
                names.erase(names.begin());
                break;
            case 2:
                fs::rename(data.root / selected, data.root / renamed);
                start = Clock::now();
                names.erase(names.begin() + before);
                names.insert(std::lower_bound(names.begin(), names.end(), renamed), renamed);
                break;
            case 3:
                check(selected == renamed && fs::remove(data.root / selected), "selected deletion failed");
                start = Clock::now();
                names.erase(names.begin() + before);
                break;
        }
        check(expected < 0 || names.at(expected) == selected, "incorrect anchor model");
    }

    void record(bool paths_ok) {
        const auto verified = micros();
        const auto selected = results->GetFirstSelected();
        const bool selection_ok = selected == expected &&
            results->GetSelectedItemCount() == (expected < 0 ? 0 : 1) &&
            (expected < 0 || results->path(expected) == path(expected));
        lost += !selection_ok;
        std::ostringstream row;
        row << events[step % 4] << ',' << step / 4 + 1 << ',' << elapsed << ',' << verified << ','
            << generation << ',' << results->GetItemCount() << ',' << expected << ',' << selected
            << ',' << selection_ok << ',' << paths_ok << ',' << visible_ok << ','
            << (top <= anchor && anchor <= last) << ',' << results->cached() << ',' << cells
            << ',' << top << ',' << results->GetFocusedItem() << '\n';
        check(data.write(row.str()), "CSV write failed");
    }

    // path() requests missing pages asynchronously. Return to wx immediately;
    // the next page reply resumes validation. No sleeping or nested event loop.
    void inspect() {
        const long count = static_cast<long>(data.names.size());
        check(results->GetItemCount() == count, "wrong virtual count");
        if (stage == painting) {
            results->Update();
            Update();
            const auto painted = micros();
            top = results->GetTopItem();
            last = std::min(count - 1, top + results->GetCountPerPage() - 1);
            check(top >= 0 && last >= top, "no visible rows");
            for (long row = top; row <= last; ++row) {
                const auto actual = results->path(row);
                if (actual.empty()) return;
                if (actual != path(row)) {
                    record(false);
                    return finish("mixed viewport at row " + std::to_string(row));
                }
            }
            cells = results->cellsSupplied() - baseline;
            if (!cells) {
                retry.StartOnce(10);
                return;
            }
            elapsed = painted;
            visible_ok = true;
            stage = checking;
        }
        // Do not request any off-screen data before stopping the visible timer.
        for (long row = 0; row < count; ++row) {
            const auto actual = results->path(row);
            if (actual.empty()) return;
            if (actual != path(row)) {
                if (step >= 0) record(false);
                return finish("mixed page at row " + std::to_string(row));
            }
        }
        if (step >= 0) record(true);
        if (++step == 4 * rounds) return finish("passed");
        stage = armed;
        next.StartOnce(15 + (step * 17) % 39);
    }

    void applied(const Reply& r) override {
        if (stage == stopped) return;
        try {
            if (r.kind == Reply::error || (r.kind == Reply::watcher && !r.text.empty()))
                return finish("engine error " + r.text);
            if (r.kind == Reply::opened) {
                prefix = text(r.text);
                check(fs::equivalent(native(prefix), data.root), "unexpected root");
                prefix += prefix.StartsWith("/") ? '/' : '\\';
            } else if (r.kind == Reply::first) {
                check(stage == opening || stage == waiting, "unexpected additional refresh");
                check(r.result.generation > generation && r.result.total == data.names.size(),
                      "unexpected generation or total");
                generation = r.result.generation;
                stage = step < 0 ? checking : painting;
                inspect();
            } else if (r.kind == Reply::page && (stage == painting || stage == checking)) {
                check(r.result.generation == generation, "stale page reply");
                inspect();
            }
        } catch (const std::exception& e) { finish(e.what()); }
    }

public:
    explicit Probe(Fixture& fixture) : data(fixture) {
        Bind(wxEVT_TIMER, [this](wxTimerEvent& event) {
            if (stage == stopped) return;
            try {
                const int id = event.GetId();
                if (id == deadline.GetId()) finish("timeout");
                else if (id == next.GetId() && stage == armed) mutate();
                else if (id == retry.GetId() && stage == painting) inspect();
            } catch (const std::exception& e) { finish(e.what()); }
        });
    }
    void begin() {
        deadline.StartOnce(15000);
        open({data.db, data.root});
    }
};

class RefreshApp final : public wxApp {
    Fixture data;
    bool OnInit() override {
        if (argc != 3) return false;
        wxLogNull silent;
        try {
            data.setup(fs::absolute(native(argv[1])), fs::absolute(native(argv[2])));
            auto* window = new Probe(data);
            window->Show();
            window->CallAfter([window] { window->begin(); });
            return true;
        } catch (const std::exception& e) {
            if (data.report.IsOpened()) data.write(std::string("# setup failed: ") + e.what() + "\n");
            data.cleanup();
            return false;
        }
    }
    int OnRun() override {
        wxApp::OnRun();
        if (!data.cleanup()) {
            data.write("# temporary directory not empty or cleanup failed\n");
            exit_code = 1;
        }
        return data.report.Close() ? exit_code : 1;
    }
};
} // namespace
wxIMPLEMENT_APP(RefreshApp);
