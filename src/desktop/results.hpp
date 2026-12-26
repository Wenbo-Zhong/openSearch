// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "controller.hpp"
#include <wx/listctrl.h>
#include <list>

namespace opens::desktop {
inline wxString text(const std::string& value) {
    return wxString::FromUTF8(value.data(), value.size());
}
enum class Symbol { logo, search, folder, file, document, code };
wxBitmapBundle icon(Symbol symbol, int size);

class Results final : public wxListView {
    struct Row {
        wxString path, name, folder, size, type;
        int icon;
    };
    struct Page {
        std::size_t start;
        std::vector<Row> rows;
    };
    mutable std::list<Page> cache;
    std::function<void(std::size_t)> fetch;
    Id generation = 0;
    wxString prefix;
    mutable std::size_t supplied = 0;
    mutable bool viewportPending = false;
    const Row* lookup(long index, bool direct = false) const;
    void requestViewport();
    wxString OnGetItemText(long item, long column) const override;
    int OnGetItemImage(long item) const override;
public:
    Results(wxWindow* parent, std::function<void(std::size_t)> on_miss);
    void reset();
    void setRoot(wxString root);
    void accept(const Reply& reply);
    wxString path(long index) const;
    std::size_t cached() const { return cache.size(); }
    std::size_t cellsSupplied() const { return supplied; }
};
} // namespace opens::desktop
