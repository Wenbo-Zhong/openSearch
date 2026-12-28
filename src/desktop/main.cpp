// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame.hpp"
#ifdef _WIN32
#include "service_client.hpp"
#endif
#include <wx/app.h>
#include <wx/msgdlg.h>

class OpenSearchApp final : public wxApp {
public:
    bool OnInit() override {
        using namespace opens::desktop;
        SetAppName("openSearch");
#ifdef _WIN32
        const bool all = argc == 1 ? opens::service_available() : wxString(argv[1]) == "--all";
        const auto usage = L"opensearch-gui [--all | INDEX [ROOT [--ntfs]]]";
#else
        constexpr bool all = false;
        const auto usage = L"opensearch-gui [INDEX [ROOT [--ntfs]]]";
#endif
        if (argc > 4 || (argc == 4 && wxString(argv[3]) != "--ntfs") ||
            (all && argc > 2)) {
            wxMessageBox(usage, "openSearch");
            return false;
        }
        auto* frame = new Frame();
        if (all) {
            Source source;
            source.all_disks = true;
            frame->open(std::move(source));
        } else if (argc >= 2) {
            Source source{native(argv[1]), {}};
            if (argc >= 3) source.root = native(argv[2]);
            if (argc == 4) source.backend = opens::BackendKind::ntfs;
            frame->open(std::move(source));
        }
        // Let the worker read the index while the native window is shown.
        frame->Show();
        return true;
    }
};
wxIMPLEMENT_APP(OpenSearchApp);
