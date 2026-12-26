// SPDX-License-Identifier: GPL-3.0-or-later
#include "../unicode.hpp"

#include <unicode/unorm2.h>
#include <unicode/ustring.h>

#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace opens::detail {
namespace {
using Buffer = std::pmr::basic_string<UChar>;

void check(UErrorCode status) {
    if (U_FAILURE(status)) throw std::runtime_error(u_errorName(status));
}

// ICU reports the required length on overflow. A full, unterminated result
// is fine because every conversion below takes an explicit string length.
template<class String, class Writer>
void convert(String& dest, int32_t capacity, Writer write) {
    for (;;) {
        dest.resize(capacity);
        UErrorCode status = U_ZERO_ERROR;
        const int32_t n = write(dest.data(), capacity, &status);
        if (status == U_BUFFER_OVERFLOW_ERROR && n > capacity) {
            capacity = n;
            continue;
        }
        check(status);
        dest.resize(n);
        return;
    }
}

void normalize(const UNormalizer2* form, const Buffer& in, Buffer& out) {
    const auto count = static_cast<int32_t>(in.size());
    convert(out, count, [&](UChar* dest, int32_t capacity, UErrorCode* status) {
        return unorm2_normalize(form, in.data(), count, dest, capacity, status);
    });
}
} // namespace

template<class String>
void fold_non_ascii(std::string_view in, String& out) {
    char scratch[4096];
    std::pmr::monotonic_buffer_resource arena(scratch, sizeof scratch);
    Buffer a(&arena), b(&arena);
    const auto bytes = static_cast<int32_t>(in.size());
    convert(a, bytes, [&](UChar* dest, int32_t capacity, UErrorCode* status) {
        int32_t n = 0;
        u_strFromUTF8WithSub(dest, capacity, &n, in.data(), bytes, 0xfffd, nullptr, status);
        return n;
    });

    UErrorCode status = U_ZERO_ERROR;
    const UNormalizer2* nfd = unorm2_getNFDInstance(&status);
    const UNormalizer2* nfc = unorm2_getNFCInstance(&status);
    check(status);
    normalize(nfd, a, b);
    b.erase(std::remove_if(b.begin(), b.end(), diacritic), b.end());
    if (b.empty()) {
        out.clear();
        return;
    }
    normalize(nfc, b, a);
    const auto count = static_cast<int32_t>(a.size());
    convert(b, count, [&](UChar* dest, int32_t capacity, UErrorCode* err) {
        // An empty locale selects the invariant root locale, even on Turkish hosts.
        return u_strToLower(dest, capacity, a.data(), count, "", err);
    });
    for (UChar& c : b) {
        if (c == 0x03c2) c = 0x03c3; // Greek final sigma
    }
    convert(out, bytes, [&](char* dest, int32_t capacity, UErrorCode* err) {
        int32_t n = 0;
        u_strToUTF8(dest, capacity, &n, b.data(), static_cast<int32_t>(b.size()), err);
        return n;
    });
}

template void fold_non_ascii(std::string_view, std::string&);
template void fold_non_ascii(std::string_view, std::pmr::string&);

} // namespace opens::detail
