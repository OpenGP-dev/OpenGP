// SPDX-License-Identifier: GPL-3.0-or-later
//
// Single-shot RFC 1950 zlib stream decompression into a caller-provided buffer,
// backed by libchdr's bundled miniz (zero heap allocations).
#pragma once

#include <cstddef>

#include "gekko/types.h"

namespace os {

// Decompresses a complete zlib stream from [src, src + src_size) directly into
// [dst, dst + dst_capacity), verifying both the zlib header and the trailing
// Adler-32 checksum. Trailing bytes after the stream (such as DVD 32-byte
// alignment padding) are ignored, matching zlib's inflate() returning Z_STREAM_END.
//
// Returns true on full decompression and writes the decompressed byte count to
// *out_size (when non-null). Returns false on malformed header/stream, checksum
// mismatch, truncated input, or insufficient dst_capacity.
bool zlib_inflate(const gekko::u8* src, std::size_t src_size, gekko::u8* dst, std::size_t dst_capacity,
                  std::size_t* out_size = nullptr);

}  // namespace os
