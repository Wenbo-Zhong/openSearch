// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <stdexcept>

namespace opens {

// Wire-level failures are distinct from access errors and sink exceptions.
struct InvalidUsnBatch : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Journal {
    std::uint64_t volume, root_ref, journal, first, lowest, next;
};

struct UsnEntry {
    std::uint64_t ref, parent, usn;
    std::uint32_t reason, attributes;
    std::string name;
};

// The eight-byte prefix is a file ordinal for the MFT and a USN for the journal.
// mft_edges reports every record for accounting but decodes only directory names.
enum class UsnStream { mft, journal, mft_edges };

// Validate the entire batch before calling accept. Entry references are borrowed.
// Publish the cursor only after this returns and all corresponding changes commit.
std::uint64_t parse_usn_batch(std::span<const std::byte> bytes, UsnStream stream,
                              std::uint64_t cursor,
                              const std::function<void(const UsnEntry&)>& accept);

} // namespace opens
