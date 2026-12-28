// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame.hpp"
#include <wx/wx.h>
#include <wx/clipbrd.h>
#include <wx/dcbuffer.h>
#include <wx/filename.h>
#include <wx/statline.h>
#include <algorithm>

namespace opens::desktop {
namespace {
wxDEFINE_EVENT(SEARCH_REPLY, wxThreadEvent);
const wxColour ink("#152C40"), muted("#50687D"), teal("#007E77"), mist("#F1F6F9");

wxString number(Id n) {
    auto value = std::to_string(n);
    for (auto i = value.size(); i > 3; i -= 3) value.insert(i - 3, ",");
    return text(value);
}

wxString toWx(const std::string& value) {
    auto result = text(value);
    return !value.empty() && result.empty() ? wxString(value.c_str(), wxConvLocal) : result;
}

wxStaticText* label(wxWindow* parent, const wxString& title, const wxColour& colour,
                    long style = 0) {
    auto* item = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, style);
    item->SetForegroundColour(colour);
    if (style & wxST_ELLIPSIZE_MASK) item->SetMinSize(wxSize(1, -1));
    return item;
}

class SearchBox final : public wxPanel {
public:
    explicit SearchBox(wxWindow* parent) : wxPanel(parent) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(this);
            dc.SetBackground(wxBrush(mist));
            dc.Clear();
            dc.SetPen(wxPen(IsEnabled() ? teal : wxColour("#C4D1DB"), FromDIP(1)));
            dc.SetBrush(*wxWHITE_BRUSH);
            dc.DrawRoundedRectangle(GetClientRect(), FromDIP(7));
        });
    }
};
} // namespace

std::filesystem::path native(const wxString& s) {
    auto value = s.utf8_string();
    return std::filesystem::path(std::u8string(value.begin(), value.end()));
}

Frame::Frame() : wxFrame(nullptr, wxID_ANY, "openSearch") {
    SetMinSize(FromDIP(wxSize(760, 460)));
    SetClientSize(FromDIP(wxSize(1090, 680)));
    Centre();
    SetIcon(icon(Symbol::logo, 32).GetIcon(FromDIP(wxSize(32, 32))));
    pane = new wxPanel(this);
    pane->SetBackgroundColour(*wxWHITE);
    auto* column = new wxBoxSizer(wxVERTICAL);
    auto* top = new wxBoxSizer(wxHORIZONTAL);
    const int gap = FromDIP(16);
    const int small = FromDIP(8);
    top->Add(new wxStaticBitmap(pane, wxID_ANY, icon(Symbol::logo, 31)), 0, wxALIGN_CENTER_VERTICAL);
    auto* brand = label(pane, "openSearch", ink);
    brand->SetFont(GetFont().Scaled(1.45).Bold());
    top->Add(brand, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, small);
    location = label(pane, L"本地文件搜索", muted, wxST_ELLIPSIZE_MIDDLE | wxST_NO_AUTORESIZE);
    top->Add(location, 1, wxLEFT | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    auto button = [&](const wxString& title) {
        auto* b = new wxButton(pane, wxID_ANY, title, wxDefaultPosition, FromDIP(wxSize(107, 32)));
        top->Add(b, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, small);
        return b;
    };
#ifdef _WIN32
    disks = button(L"全部磁盘");
    disks->SetToolTip(L"连接后台索引服务，同时搜索所有已就绪的本地磁盘");
    disks->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        Source source;
        source.all_disks = true;
        open(std::move(source));
    });
#endif
    browse = button(L"打开索引…");
    browse->SetToolTip(L"打开已有的 OSB 或 SQLite 索引快照");
    create = button(L"索引文件夹…");
    create->SetToolTip(L"选择文件夹和数据库，建库或同步已有索引，并监听变化");
    create->SetBackgroundColour(teal);
    create->SetForegroundColour(*wxWHITE);
    column->Add(top, 0, wxEXPAND | wxALL, gap);
    auto* bar = new wxPanel(pane);
    bar->SetBackgroundColour(mist);
    auto* controls = new wxBoxSizer(wxHORIZONTAL);
    auto* field = new SearchBox(bar);
    auto* inside = new wxBoxSizer(wxHORIZONTAL);
    auto* glass = new wxStaticBitmap(field, wxID_ANY, icon(Symbol::search, 24));
    glass->SetBackgroundColour(*wxWHITE);
    inside->Add(glass, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, small);
    entry = new wxTextCtrl(field, wxID_ANY, {}, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    entry->SetName(L"搜索");
    entry->SetHint(L"搜索文件名或路径     例如   报告 ext:pdf");
    entry->SetBackgroundColour(*wxWHITE);
    entry->SetForegroundColour(ink);
    entry->SetFont(GetFont().Scaled(1.28));
    inside->Add(entry, 1, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(10));
    clear = new wxButton(field, wxID_ANY, L"清空", wxDefaultPosition,
                         FromDIP(wxSize(52, 28)), wxBORDER_NONE | wxBU_EXACTFIT);
    clear->SetBackgroundColour(*wxWHITE);
    clear->SetForegroundColour(teal);
    inside->Add(clear, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, small);
    field->SetSizer(inside);
    controls->Add(field, 1, wxEXPAND | wxALL, gap);
    scope = new wxChoice(bar, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(120, -1)));
    scope->Append(L"全部类型");
    scope->Append(L"仅文件");
    scope->Append(L"仅文件夹");
    scope->SetSelection(0);
    controls->Add(scope, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    bar->SetSizer(controls);
    column->Add(bar, 0, wxEXPAND);

    results = new Results(pane, [this](std::size_t offset){ missing(offset); });
    column->Add(results, 1, wxEXPAND | wxLEFT | wxRIGHT, small);
    blank = new wxPanel(pane);
    blank->SetBackgroundColour(*wxWHITE);
    auto* center = new wxBoxSizer(wxVERTICAL);
    center->AddStretchSpacer();
    center->Add(new wxStaticBitmap(blank, wxID_ANY, icon(Symbol::search, 56)), 0, wxALIGN_CENTER);
    heading = label(blank, {}, ink);
    heading->SetFont(GetFont().Scaled(1.5).Bold());
    center->Add(heading, 0, wxALIGN_CENTER | wxTOP, gap);
    message = label(blank, {}, muted, wxALIGN_CENTER_HORIZONTAL);
    center->Add(message, 0, wxALIGN_CENTER | wxALL, gap);
    center->AddStretchSpacer();
    blank->SetSizer(center);
    column->Add(blank, 1, wxEXPAND);
    auto* bottom = new wxBoxSizer(wxHORIZONTAL);
    status = label(pane, L"未打开索引", teal, wxST_NO_AUTORESIZE);
    status->SetFont(GetFont().Bold());
    status->SetMinSize(FromDIP(wxSize(270, 20)));
    hint = label(pane, {}, muted, wxALIGN_RIGHT | wxST_ELLIPSIZE_MIDDLE | wxST_NO_AUTORESIZE);
    bottom->Add(status, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    bottom->Add(hint, 1, wxALIGN_CENTER_VERTICAL);
    column->Add(new wxStaticLine(pane), 0, wxEXPAND);
    column->Add(bottom, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, FromDIP(12));
    pane->SetSizer(column);
    updateControls(false);
    showMessage(L"开始搜索本地文件", disks
        ? L"选择“全部磁盘”连接后台服务，也可以索引单个文件夹或打开已有索引。"
        : L"选择“索引文件夹”建立实时索引，或打开已有索引。");

    browse->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { choose(false); });
    create->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { choose(true); });
    clear->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        entry->SetFocus();
        entry->Clear();
    });
    entry->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { submit(); });
    scope->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { submit(); });
    Bind(wxEVT_CHAR_HOOK, &Frame::key, this);
    results->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) {
        selectedRow = e.GetIndex();
        selectedPath = results->path(selectedRow);
        e.Skip();
    });
    results->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent& e) {
        if (selectedRow == e.GetIndex()) {
            selectedRow = -1;
            selectedPath.clear();
        }
        e.Skip();
    });
    // The generic GTK/Cocoa list otherwise does a linear prefix search,
    // requesting every virtual row for an unmatched key.
    results->Bind(wxEVT_CHAR, [this](wxKeyEvent& e) {
        auto code = e.GetUnicodeKey();
        if (code >= 32 && code != 127 && !e.CmdDown() && !e.AltDown()) {
            entry->SetFocus();
            entry->WriteText(wxString(wxUniChar(code)));
        } else e.Skip();
    });
    results->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e) { reveal(e.GetIndex()); });
    results->Bind(wxEVT_LIST_ITEM_RIGHT_CLICK, [this](wxListEvent& e) {
        results->Select(e.GetIndex());
        wxMenu menu;
        menu.Append(wxID_OPEN, L"打开所在文件夹");
        menu.Append(wxID_COPY, L"复制完整路径");
        const auto request = ticket;
        const auto target = results->path(e.GetIndex());
        auto choice = results->GetPopupMenuSelectionFromUser(menu);
        // A menu can run a nested event loop, even during a live refresh.
        if (request != ticket || target.empty() || results->path(e.GetIndex()) != target) return;
        if (choice == wxID_OPEN) reveal(e.GetIndex());
        if (choice == wxID_COPY) copy(e.GetIndex());
    });
    Bind(SEARCH_REPLY, [this](wxThreadEvent& e) {
        auto reply = e.GetPayload<std::shared_ptr<Reply>>();
        if (reply->ticket == ticket) {
            receive(*reply);
            applied(*reply);
        }
    });
    jobs = std::make_unique<Controller>([this](Reply r) {
        auto* event = new wxThreadEvent(SEARCH_REPLY);
        event->SetPayload(std::make_shared<Reply>(std::move(r)));
        wxQueueEvent(this, event);
    });
}

Frame::~Frame() {
    // Join while the wxEvtHandler still exists. Its base destructor discards
    // any posted replies that did not reach the event loop before Close().
    jobs.reset();
}

void Frame::choose(bool folder) {
    if (!browse->IsEnabled()) return;
    Source source;
    if (folder) {
        wxDirDialog root_dialog(this, L"选择要实时索引的文件夹", {}, wxDD_DIR_MUST_EXIST);
        if (root_dialog.ShowModal() != wxID_OK) return;
        source.root = native(root_dialog.GetPath());
    }
    wxFileDialog db(this, folder ? L"保存或复用索引（请放在所选文件夹之外）" : L"打开索引快照",
                    {}, folder ? L"files.osb" : L"",
                    folder ? L"openSearch 索引 (*.osb)|*.osb" :
                             L"文件索引 (*.osb;*.db;*.sqlite)|*.osb;*.db;*.sqlite|所有文件|*",
                    folder ? wxFD_SAVE : wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (db.ShowModal() != wxID_OK) return;
    wxString name = db.GetPath();
    if (folder && !name.Lower().EndsWith(".osb")) name += ".osb";
    source.database = native(name);
    open(std::move(source));
}

void Frame::updateControls(bool loading) {
    entry->Enable(loaded);
    scope->Enable(loaded);
    clear->Enable(loaded && !entry->IsEmpty());
    browse->Enable(!loading);
    create->Enable(!loading);
    if (disks) disks->Enable(!loading);
}

void Frame::updateLocation(const std::string& description) {
    root = toWx(description);
    if (all_disks)
        location->SetLabelText(root.empty() ? wxString(L"全部磁盘   正在等待索引") : L"全部磁盘   " + root);
    else
        location->SetLabelText((live ? L"实时   " : L"快照   ") + root);
    location->SetToolTip(location->GetLabelText());
}

void Frame::showMessage(const wxString& title, const wxString& detail) {
    heading->SetLabelText(title);
    message->SetLabelText(detail);
    message->Wrap(std::max(FromDIP(420), pane->GetClientSize().x - FromDIP(90)));
    results->Hide();
    blank->Show();
    pane->Layout();
    blank->Layout();
}

void Frame::open(Source source) {
    all_disks = source.all_disks;
    live = all_disks || !source.root.empty();
    const auto file = source.database.filename().u8string();
    // Start mapping/building before laying out the progress view. The worker
    // only posts events, so the switch is complete before it can update us.
    ticket = jobs->open(std::move(source));
    loaded = searching = false;
    watch_error.clear();
    root.clear();
    location->SetLabelText(L"本地文件搜索");
    location->UnsetToolTip();
    entry->ChangeValue({});
    scope->SetSelection(0);
    updateControls(true);
    pending.clear();
    results->reset();
    status->SetLabelText(L"正在准备索引…");
    hint->SetLabelText({});
    if (all_disks)
        showMessage(L"正在连接后台索引服务…", L"已就绪的磁盘会自动加入搜索范围。");
    else
        showMessage(live ? L"正在同步文件夹…" : L"正在打开索引…",
                    wxString::FromUTF8(reinterpret_cast<const char*>(file.c_str())));
}

void Frame::submit(bool refresh) {
    if (!loaded) return;
    resume = {};
    if (refresh && results->GetItemCount()) {
        resume.top = results->GetTopItem();
        resume.count = results->GetCountPerPage() + 1;
        resume.selected = selectedPath.utf8_string();
    }
    auto expression = entry->GetValue().utf8_string();
    if (scope->GetSelection() == 1) expression = "file: " + expression;
    if (scope->GetSelection() == 2) expression = "folder: " + expression;
    ticket = jobs->search(std::move(expression), resume);
    searching = true;
    clear->Enable(!entry->IsEmpty());
    pending.clear();
    // While a live refresh is running, keep the old view intact. Reject
    // its pending page replies by ticket, then swap generations at once.
    if (!resume.count) {
        selectedRow = -1;
        selectedPath.clear();
        results->reset();
        status->SetLabelText(L"正在搜索…");
    }
    if (blank->IsShown()) {
        blank->Hide();
        results->Show();
        pane->Layout();
    }
}

void Frame::missing(std::size_t offset) {
    if (!loaded || searching || !jobs) return;
    if (std::find(pending.begin(), pending.end(), offset) != pending.end()) return;
    if (pending.size() == 8) pending.pop_front();
    pending.push_back(offset);
    jobs->fetch(ticket, offset);
}

void Frame::updateHint() {
    if (!watch_error.empty()) hint->SetLabelText(L"监听重试中   " + watch_error);
    else hint->SetLabelText(
#ifdef __WXOSX__
        L"⌘F  搜索      ⌘C  复制路径      双击  打开所在文件夹"
#else
        L"Ctrl+F  搜索      Ctrl+C  复制路径      双击  打开所在文件夹"
#endif
    );
}

void Frame::receive(Reply& r) {
    switch (r.kind) {
        case Reply::opened:
            loaded = true;
            updateLocation(r.text);
            results->setRoot(all_disks ? wxString{} : root);
            updateControls(false);
            updateHint();
            entry->SetFocus();
            submit();
            break;
        case Reply::first: {
            if (resume.count && resume.selected != selectedPath.utf8_string()) {
                // Selection changed while searching. Don't restore the earlier one.
                submit(true);
                break;
            }
            const auto previous = selectedRow;
            const bool wasVisible = previous >= 0 && std::size_t(previous) >= resume.top &&
                std::size_t(previous) - resume.top < resume.count;
            if (previous >= 0 && previous < results->GetItemCount())
                results->SetItemState(previous, 0, wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED);
            selectedRow = -1;
            selectedPath.clear();
            searching = false;
            if (all_disks) {
                if (root != toWx(r.text)) updateLocation(r.text);
            } else watch_error = toWx(r.text);
            status->SetLabelText(number(r.result.total) + wxString::Format(L" 个结果     %.2f ms", r.micros / 1000.));
            updateHint();
            if (r.result.total) {
                results->accept(r);
                if (!resume.count) results->EnsureVisible(0);
                if (r.selected && *r.selected < std::size_t(results->GetItemCount())) {
                    auto row = static_cast<long>(*r.selected);
                    results->Select(row);
                    if (wasVisible) results->Focus(row);
                    selectedRow = row;
                    selectedPath = text(resume.selected);
                }
            } else {
                results->reset();
                if (all_disks && root.empty())
                    showMessage(L"尚无就绪的磁盘", L"请检查本地磁盘连接。后台服务建库完成后会自动刷新。");
                else
                    showMessage(L"没有匹配的文件或文件夹", L"尝试缩短关键词或切换到“全部类型”。");
            }
            resume = {};
            break;
        }
        case Reply::page:
            std::erase(pending, r.offset);
            results->accept(r);
            if (selectedRow >= 0 && selectedPath.empty() &&
                std::size_t(selectedRow) / page_size == r.offset / page_size)
                selectedPath = results->path(selectedRow);
            break;
        case Reply::changed:
            submit(true);
            break;
        case Reply::watcher:
            watch_error = toWx(r.text);
            updateHint();
            break;
        case Reply::error:
            searching = false;
            updateControls(false);
            status->SetLabelText(loaded ? L"查询失败" : L"打开失败");
            results->reset();
            if (all_disks && !loaded)
                showMessage(L"无法连接后台索引服务",
                    L"请确认已安装并启动 openSearch 服务，然后点击“全部磁盘”重试。也可以选择“索引文件夹”。\n" +
                    toWx(r.text));
            else
                showMessage(loaded ? L"无法完成查询" : L"无法打开索引",
                    toWx(r.text) + (all_disks ? L"\n可修改搜索条件或点击“全部磁盘”重新连接。" : L""));
            break;
    }
}

void Frame::key(wxKeyEvent& e) {
    auto code = e.GetKeyCode();
    if (e.CmdDown() && code == 'O') { choose(false); return; }
    if (e.CmdDown() && code == 'N') { choose(true); return; }
    if (!loaded) { e.Skip(); return; }
    if (e.CmdDown() && code == 'F') {
        entry->SetFocus();
        entry->SelectAll();
    } else if (e.CmdDown() && code == 'C' && results->HasFocus()) {
        copy(selectedRow);
    } else if (code == WXK_ESCAPE && searching) {
        ticket = jobs->cancel();
        searching = false;
        results->reset();
        status->SetLabelText(L"已取消");
        showMessage(L"已取消搜索", L"修改关键词或按 Enter 重新搜索。");
        entry->SetFocus();
    } else if (code == WXK_ESCAPE) {
        entry->Clear();
        entry->SetFocus();
    } else if (entry->HasFocus() && (code == WXK_DOWN || code == WXK_RETURN || code == WXK_NUMPAD_ENTER)) {
        if (results->GetItemCount()) {
            results->SetFocus();
            results->Select(0);
            results->Focus(0);
        } else submit();
    } else e.Skip();
}

void Frame::copy(long index) {
    const auto path = results->path(index);
    if (path.empty()) return;
    wxClipboardLocker locker;
    if (!locker) return;
    if (wxTheClipboard->SetData(new wxTextDataObject(path))) {
        wxTheClipboard->Flush();
        hint->SetLabelText(L"已复制   " + path);
    }
}

void Frame::reveal(long index) {
    const auto path = results->path(index);
    if (path.empty()) return;
    auto folder = wxFileName(path).GetPath(wxPATH_GET_VOLUME | wxPATH_GET_SEPARATOR);
    if (!wxDirExists(folder) || !wxLaunchDefaultApplication(folder))
        hint->SetLabelText(L"无法打开所在文件夹   " + folder);
}
} // namespace opens::desktop
