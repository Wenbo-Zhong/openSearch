// SPDX-License-Identifier: GPL-3.0-or-later
#include "usn.hpp"

#include <limits>
#include <stdexcept>
#include <vector>

namespace opens {
namespace {

using Bytes = std::span<const std::byte>;
constexpr auto max_usn = std::uint64_t(std::numeric_limits<std::int64_t>::max());

// Only called on bounds-checked fields. No host packing, alignment or endian assumptions.
std::uint16_t u16(Bytes b, std::size_t pos) {
    return std::uint16_t(std::to_integer<unsigned>(b[pos]) |
                        (std::to_integer<unsigned>(b[pos + 1]) << 8));
}
std::uint32_t u32(Bytes b, std::size_t pos) {
    return u16(b, pos) | (std::uint32_t(u16(b, pos + 2)) << 16);
}
std::uint64_t u64(Bytes b, std::size_t pos) {
    return u32(b, pos) | (std::uint64_t(u32(b, pos + 4)) << 32);
}

std::string decode_name(Bytes bytes) {
    std::string out;
    out.reserve(bytes.size() / 2);
    auto tail = [&out](std::uint32_t v) { out += char(0x80 | (v & 63)); };
    for (std::size_t i = 0; i < bytes.size(); i += 2) {
        std::uint32_t c = u16(bytes, i);
        if (c == 0 || c == '/' || c == '\\')
            throw InvalidUsnBatch("Invalid USN filename component");
        if (c >= 0xd800 && c <= 0xdfff) {
            i += 2;
            if (c > 0xdbff || i == bytes.size())
                throw InvalidUsnBatch("Unpaired UTF-16 surrogate in USN name");
            const auto low = u16(bytes, i);
            if (low < 0xdc00 || low > 0xdfff)
                throw InvalidUsnBatch("Invalid UTF-16 pair in USN name");
            c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
        }

        if (c < 0x80) {
            out += char(c);
            continue;
        }
        if (c < 0x800) {
            out += char(0xc0 | (c >> 6));
        } else {
            if (c < 0x10000) out += char(0xe0 | (c >> 12));
            else {
                out += char(0xf0 | (c >> 18));
                tail(c >> 12);
            }
            tail(c >> 6);
        }
        tail(c);
    }
    return out;
}
} // namespace

std::uint64_t parse_usn_batch(Bytes bytes, UsnStream stream, std::uint64_t cursor,
                              const std::function<void(const UsnEntry&)>& accept) {
    if (bytes.size() < 8) throw InvalidUsnBatch("Truncated USN continuation");
    const auto next = u64(bytes, 0);
    bytes = bytes.subspan(8);
    if (stream == UsnStream::journal) {
        if (next > max_usn || next < cursor)
            throw InvalidUsnBatch("Invalid journal continuation");
    } else if (next <= cursor) {
        throw InvalidUsnBatch("MFT enumeration failed to advance");
    }

    std::vector<UsnEntry> pending;
    pending.reserve(bytes.size() / 64);
    while (!bytes.empty()) {
        if (bytes.size() < 8) throw InvalidUsnBatch("Truncated USN record header");
        const auto length = u32(bytes, 0);
        const auto version = u16(bytes, 4);
        if (version != 2)
            throw InvalidUsnBatch("Unsupported USN_RECORD_V" + std::to_string(version));
        if (length < 60 || length % 8 != 0 || length > bytes.size())
            throw InvalidUsnBatch("Invalid USN record length");
        const auto row = bytes.first(length);
        const auto size = u16(row, 56);
        const auto offset = u16(row, 58);
        // V2 minor revisions can append fields before the variable-length name.
        if (offset < 60 || offset % 2 || offset > length || !size || size % 2 ||
            size > length - offset)
            throw InvalidUsnBatch("Invalid USN filename offset or length");

        const auto usn = u64(row, 24);
        if (usn > max_usn) throw InvalidUsnBatch("Negative record USN");
        if (stream == UsnStream::journal) {
            if (usn < cursor || usn >= next)
                throw InvalidUsnBatch("USN outside batch range or out of order");
            cursor = usn + 1;
        }
        const auto attrs=u32(row,52);
        const bool skip_name=stream==UsnStream::mft_edges && !(attrs & 0x10u);
        pending.push_back({u64(row, 8), u64(row, 16), usn, u32(row, 40), attrs,
                           skip_name ? std::string{} : decode_name(row.subspan(offset, size))});
        bytes = bytes.subspan(length);
    }
    for (const auto& entry : pending) accept(entry);
    return next;
}

} // namespace opens
