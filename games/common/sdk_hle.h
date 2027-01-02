// SPDX-License-Identifier: GPL-3.0-or-later
//
// Native versions of GameCube SDK functions that need each game's addresses
// (games/common/sdk_hle.cpp has the ones that don't).
#pragma once

#include "ppc/context.h"

namespace sdk_hle {

using GuestFunc = void (*)(ppc::Context& ctx, ppc::u8* base);

// Where the SDK's file system keeps its state: offsets from the small data
// area (r13) of currentDirectory, FstStart, FstStringStart and
// __DVDLongFileNameFlag, and the address of the 256-byte table tolower()
// reads.
struct DvdFs {
  ppc::s32 current_directory, fst_start, fst_string_start, long_file_names;
  ppc::u32 tolower_table;
};

// DVDConvertPathToEntrynum(path), natively with an O(1) cached FST index:
// the same lookup as the SDK's (relative paths, "." and "..", names compared
// through the game's tolower()), for a call of the recompiled function.
// `original` handles what this doesn't (8.3 name checks, paths outside RAM).
void convert_path_to_entrynum(ppc::Context& ctx, ppc::u8* base, const DvdFs& fs, GuestFunc original);

// Linear-scan reference implementation of DVDConvertPathToEntrynum (used as
// the safe fallback for unindexable FSTs, and exposed for parity tests and
// benchmarks).
void convert_path_to_entrynum_linear(ppc::Context& ctx, ppc::u8* base, const DvdFs& fs, GuestFunc original);

// Drops the calling thread's cached FST index (for tests and benchmarks).
void invalidate_fst_cache();

// ZlibInflate_BufferToBuffer(src, dst, src_size) / MKGP1 fn_802087E8, natively:
// skips the 8-byte header (whose first 4 bytes are the little-endian
// uncompressed size) and inflates the zlib stream directly into dst using
// os::zlib_inflate. Falls back to `original` on any guard failure, error, or
// when OPENGP_NO_ZLIB_HLE is set. Returns true if handled natively, false if
// delegated to `original`.
bool zlib_inflate_buffer_to_buffer(ppc::Context& ctx, ppc::u8* base, GuestFunc original);

}  // namespace sdk_hle
