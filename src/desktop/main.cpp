// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame.hpp"
#include <wx/app.h>
#include <wx/msgdlg.h>

class OpenSearchApp final : public wxApp {
public:
    bool OnInit() override {
        using namespace opens::desktop;
        SetAppName("openSearch");
        if (argc > 4 || (argc == 4 && wxString(argv[3]) != "--ntfs")) {
            wxMessageBox(L"opensearch-gui [INDEX [ROOT [--ntfs]]]", "openSearch");
            return false;
        }
        auto* frame = new Frame();
        if (argc >= 2) {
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
