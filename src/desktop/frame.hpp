// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "results.hpp"
#include <wx/frame.h>
#include <deque>

class wxButton;
class wxPanel;
class wxStaticText;
class wxTextCtrl;
class wxChoice;
namespace opens::desktop {
class Frame : public wxFrame {
    wxPanel* pane;
    wxPanel* blank;
    wxStaticText *heading, *message, *location, *status, *hint;
    wxButton *create, *browse, *clear;
    wxButton* disks = nullptr;
    std::unique_ptr<Controller> jobs;
    Id ticket = 0;
    bool loaded = false;
    bool live = false;
    bool all_disks = false;
    bool searching = false;
    long selectedRow = -1;
    wxString selectedPath;
    Viewport resume;
    std::deque<std::size_t> pending;
    wxString root;
    wxString watch_error;
    void choose(bool folder);
    void submit(bool refresh = false);
    void receive(Reply& reply);
    void missing(std::size_t offset);
    void showMessage(const wxString& title, const wxString& detail);
    void updateControls(bool loading);
    void updateLocation(const std::string& description);
    void updateHint();
    void key(wxKeyEvent& e);
    void copy(long index);
    void reveal(long index);
protected:
    wxTextCtrl* entry;
    wxChoice* scope;
    Results* results;
    virtual void applied(const Reply&) {} // Also used by the visible-window probe.
public:
    Frame();
    ~Frame() override;
    void open(Source source);
};

std::filesystem::path native(const wxString& s);
} // namespace opens::desktop
