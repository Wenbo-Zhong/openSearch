// SPDX-License-Identifier: GPL-3.0-or-later
#include "results.hpp"
#include <wx/dcmemory.h>
#include <wx/graphics.h>
#include <wx/image.h>
#include <algorithm>
#include <limits>

namespace opens::desktop {
namespace {
wxBitmap draw(Symbol symbol, int size) {
    wxImage image(size, size);
    image.InitAlpha();
    std::fill_n(image.GetAlpha(), size * size, 0);
    wxBitmap result(image, 32);
    wxMemoryDC dc(result);
    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
    if (!gc) return result;
    gc->Scale(size / 32., size / 32.);
    auto fill = [&](const char* colour) {
        gc->SetBrush(wxBrush(wxColour(colour)));
        gc->SetPen(*wxTRANSPARENT_PEN);
    };
    if (symbol == Symbol::search || symbol == Symbol::logo) {
        bool logo = symbol == Symbol::logo;
        if (logo) {
            fill("#007F79");
            gc->DrawRoundedRectangle(0, 0, 32, 32, 8);
        }
        gc->SetBrush(*wxTRANSPARENT_BRUSH);
        gc->SetPen(wxPen(wxColour(logo ? "#FFFFFF" : "#007F79"), 3));
        gc->DrawEllipse(6, 6, 15, 15);
        gc->StrokeLine(19, 19, 26, 26);
        if (logo) {
            gc->SetPen(wxPen(wxColour("#77E3CE"), 2));
            gc->StrokeLine(12, 14, 16, 14);
        }
    } else if (symbol == Symbol::folder) {
        fill("#D69224");
        gc->DrawRoundedRectangle(4, 6, 11, 7, 2);
        gc->DrawRoundedRectangle(4, 9, 24, 16, 2);
        fill("#F3BA51");
        gc->DrawRoundedRectangle(4, 12, 24, 13, 2);
    } else {
        fill(symbol == Symbol::document ? "#447ECB" :
             symbol == Symbol::code ? "#168A7B" : "#8495AD");
        gc->DrawRoundedRectangle(7, 4, 18, 24, 2.5);
        gc->SetPen(wxPen(*wxWHITE, 2));
        gc->StrokeLine(12, 12, 20, 12);
        gc->StrokeLine(12, 16, 20, 16);
        gc->StrokeLine(12, 20, 17, 20);
    }
    return result;
}

wxString format_size(Id value) {
    if (value < 1024) return wxString::Format("%llu B", static_cast<unsigned long long>(value));
    static const char* units[]{"KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    double x = value / 1024.;
    unsigned unit = 0;
    while (x >= 1024 && unit < 5) { x /= 1024; ++unit; }
    return wxString::Format("%.1f ", x) + units[unit];
}
} // namespace

wxBitmapBundle icon(Symbol symbol, int size) {
    return wxBitmapBundle::FromBitmaps(draw(symbol, size), draw(symbol, 2 * size));
}

Results::Results(wxWindow* parent, std::function<void(std::size_t)> on_miss)
    : wxListView(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
          wxLC_REPORT | wxLC_VIRTUAL | wxLC_SINGLE_SEL | wxLC_NO_SORT_HEADER | wxBORDER_NONE),
      fetch(std::move(on_miss)) {
    SetName(L"搜索结果");
    SetBackgroundColour(*wxWHITE);
    SetForegroundColour(wxColour("#1B3045"));
    SetFont(GetFont().Scaled(1.07));
    SetAlternateRowColour(wxColour("#F5F8FB"));
    wxVector<wxBitmapBundle> images;
    for (auto kind : {Symbol::folder, Symbol::file, Symbol::document, Symbol::code})
        images.push_back(icon(kind, 25));
    SetSmallImages(images);
    AppendColumn(L"名称", wxLIST_FORMAT_LEFT, FromDIP(354));
    AppendColumn(L"所在文件夹（相对路径）", wxLIST_FORMAT_LEFT, FromDIP(400));
    AppendColumn(L"类型", wxLIST_FORMAT_LEFT, FromDIP(95));
    AppendColumn(L"大小", wxLIST_FORMAT_RIGHT, FromDIP(104));
    Bind(wxEVT_SIZE, [this](wxSizeEvent& e) {
        const int width = GetClientSize().x - FromDIP(20);
        int first = std::max(FromDIP(210), width * 39 / 100);
        int second = std::max(FromDIP(160), width - first - GetColumnWidth(2) - GetColumnWidth(3));
        if (first != GetColumnWidth(0)) SetColumnWidth(0, first);
        if (second != GetColumnWidth(1)) SetColumnWidth(1, second);
        e.Skip();
    });
    Bind(wxEVT_LIST_CACHE_HINT, [this](wxListEvent& e) {
        // A native hint may span the whole index after Ctrl+End.
        // Request at most the two boundary pages, never iterate the range.
        lookup(e.GetCacheFrom());
        lookup(e.GetCacheTo());
    });
}

void Results::reset() {
    if (GetItemCount()) SetItemCount(0);
    cache.clear();
    generation = 0;
    Refresh();
}

void Results::setRoot(wxString root) {
    prefix = root;
    wxListItem heading;
    heading.SetText(prefix.empty() ? L"所在文件夹（完整路径）" : L"所在文件夹（相对路径）");
    SetColumn(1, heading);
    const wxChar sep = root.StartsWith("/") ? '/' : '\\';
    if (!prefix.empty() && prefix.Last() != sep) prefix += sep;
}

void Results::accept(const Reply& reply) {
    const auto& result = reply.result;
    if (reply.kind == Reply::first) {
        cache.clear();
        generation = result.generation;
    } else if (result.generation != generation) return;
    if (result.paths.empty()) return;
    for (std::size_t i = 0; i < result.paths.size(); ++i) {
        if (i % page_size == 0) {
            const auto start = reply.offset + i;
            cache.remove_if([&](const Page& old){ return old.start == start; });
            cache.push_front({start, {}});
            cache.front().rows.reserve(std::min(page_size, result.paths.size() - i));
            if (cache.size() > 12) cache.pop_back();
        }
        const auto info = result.info.at(i);
        const auto& raw = result.paths[i];
        const auto sep = raw.front() == '/' ? '/' : '\\';
        auto path = text(raw);
        auto name = path.AfterLast(sep);
        auto folder = path.Left(path.length() - name.length());
        if (prefix.empty()) {
            // Preserve the trailing separator for a drive root (C:\).
            if (folder.length() > 3) folder.RemoveLast();
        } else if (folder.StartsWith(prefix)) {
            folder = folder.Mid(prefix.length());
            if (folder.empty()) folder = ".";
            else folder.RemoveLast();
        }
        auto ext = name.AfterLast('.');
        int image = 1;
        wxString type = L"文件";
        if (info.directory) {
            type = L"文件夹";
            image = 0;
        } else if (!ext.empty() && ext.size() + 1 < name.size() && ext.size() <= 12) {
            type = ext.Upper();
            if (type == "PDF" || type == "DOCX" || type == "TXT" || type == "MD") image = 2;
            if (type == "CPP" || type == "PY" || type == "JSON" || type == "HPP") image = 3;
        }
        cache.front().rows.push_back({path, name, folder, info.directory ? wxString(L"—") : format_size(info.size),
                             type, image});
    }
    if (reply.kind == Reply::first) {
        SetItemCount(static_cast<long>(std::min<Id>(result.total, std::numeric_limits<long>::max())));
        Refresh(false);
    } else {
        RefreshItems(static_cast<long>(reply.offset), static_cast<long>(reply.offset + result.paths.size() - 1));
    }
}

void Results::requestViewport() {
    viewportPending = false;
    const long count = GetItemCount();
    if (!count) return;
    const auto first = std::max(0L, static_cast<long>(GetTopItem()));
    const auto end = std::min(count, first + GetCountPerPage() + 1);
    for (auto row = first - first % static_cast<long>(page_size); row < end; row += page_size)
        lookup(row, true);
}

const Results::Row* Results::lookup(long index, bool direct) const {
    if (index < 0 || index >= GetItemCount()) return nullptr;
    const auto pos = static_cast<std::size_t>(index);
    const auto start = pos - pos % page_size;
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        if (it->start != start) continue;
        cache.splice(cache.begin(), cache, it);
        const auto& rows = cache.front().rows;
        return pos - start < rows.size() ? &rows[pos - start] : nullptr;
    }
    if (direct) fetch(start);
    else if (!viewportPending) {
        // Multiple native paints/hints can occur within one drag. Resolve
        // the visible range once after those events, ignoring old viewports.
        viewportPending = true;
        const_cast<Results*>(this)->CallAfter(&Results::requestViewport);
    }
    return nullptr;
}

wxString Results::OnGetItemText(long index, long column) const {
    const auto* row = lookup(index);
    if (!row) return {};
    ++supplied;
    switch (column) {
        case 0: return row->name;
        case 1: return row->folder;
        case 2: return row->type;
        case 3: return row->size;
        default: return {};
    }
}
int Results::OnGetItemImage(long item) const {
    const auto* row = lookup(item);
    return row ? row->icon : -1;
}
wxString Results::path(long index) const {
    const auto* row = lookup(index, true);
    return row ? row->path : wxString{};
}
} // namespace opens::desktop
