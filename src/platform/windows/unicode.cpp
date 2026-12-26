// SPDX-License-Identifier: GPL-3.0-or-later
#include "../unicode.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <climits>
#include <system_error>

namespace opens::detail {
namespace {

[[noreturn]] void nls_error(const char* op) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), op);
}

// NormalizeString can return an estimate which is too small. A negative
// return value together with ERROR_INSUFFICIENT_BUFFER gives the new size.
void normalize(NORM_FORM form, const std::pmr::wstring& in, std::pmr::wstring& out) {
    int length = static_cast<int>(in.size());
    int space = length;
    for (;;) {
        out.resize(space);
        const int n = NormalizeString(form, in.data(), length, out.data(), space);
        if (n > 0) {
            out.resize(n);
            return;
        }
        if (n >= 0 || n == INT_MIN || -n <= space || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
            nls_error("NormalizeString");
        space = -n;
    }
}

} // namespace

template<class String>
void fold_non_ascii(std::string_view in, String& out) {
    // Ordinary filenames fit on the stack. PMR falls back to the heap for long paths.
    char scratch[4096];
    std::pmr::monotonic_buffer_resource arena(scratch, sizeof scratch);
    std::pmr::wstring a(&arena), b(&arena);
    const int bytes = static_cast<int>(in.size());
    a.resize(bytes);
    int n = MultiByteToWideChar(CP_UTF8, 0, in.data(), bytes, a.data(), bytes);
    if (!n) nls_error("MultiByteToWideChar");
    a.resize(n);
    normalize(NormalizationD, a, b);
    b.erase(std::remove_if(b.begin(), b.end(), diacritic), b.end());
    if (b.empty()) {
        out.clear();
        return;
    }
    // Recompose Hangul, kana, etc. so '?' works on their normal scalar form.
    normalize(NormalizationC, b, a);
    const int count = static_cast<int>(a.size());
    b.resize(count);
    n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, a.data(), count,
                      b.data(), count, nullptr, nullptr, 0);
    if (!n) nls_error("LCMapStringEx");
    b.resize(n);
    for (wchar_t& c : b) {
        if (c == 0x03c2) c = 0x03c3; // Greek final sigma
    }
    const auto encoded = WideCharToMultiByte(CP_UTF8, 0, b.data(), n, nullptr, 0, nullptr, nullptr);
    if (!encoded) nls_error("WideCharToMultiByte");
    out.resize(encoded);
    if (!WideCharToMultiByte(CP_UTF8, 0, b.data(), n, out.data(), encoded, nullptr, nullptr))
        nls_error("WideCharToMultiByte");
}

template void fold_non_ascii(std::string_view, std::string&);
template void fold_non_ascii(std::string_view, std::pmr::string&);

} // namespace opens::detail
