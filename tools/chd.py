#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reading disc images in MAME's CHD format (version 5), for tools/setup.py.

The runtime reads CHDs with libchdr (runtime/disc/chd.h); this is the same
format in Python, for source builds, which extract main.dol before anything
is compiled. A CHD made with `chdman createdvd` holds the image's bytes in
hunks (4 KiB by default), each compressed on its own with one of up to four
codecs: LZMA, Deflate, Huffman or FLAC by default, or Zstandard. The map that
says where each hunk is, and how it is compressed, is itself Huffman-coded.
This follows libchdr (BSD-3-Clause, Copyright Romain Tisserand) and MAME's
chd.cpp; only what reading a DVD's CHD needs is here.

    python3 tools/chd.py IMAGE.chd [OFFSET SIZE]

prints the CHD's header, or writes SIZE bytes of the disc at OFFSET to stdout.
"""

from __future__ import annotations

import binascii
import lzma
import struct
import sys
import zlib
from pathlib import Path

MAGIC = b"MComprHD"

# The map's compression types (MAME's chd.h).
TYPE_0, TYPE_1, TYPE_2, TYPE_3 = 0, 1, 2, 3
NONE, SELF, PARENT = 4, 5, 6
RLE_SMALL, RLE_LARGE = 7, 8
SELF_0, SELF_1, PARENT_SELF, PARENT_0, PARENT_1 = 9, 10, 11, 12, 13

# Metadata tags: a DVD's, and those of CDs and GD-ROMs, which aren't read.
CD_TAGS = (b"CHT2", b"CHTR", b"CHGD", b"CHGT")


class ChdError(Exception):
    """A CHD that can't be read: damaged, of a kind not read here, or one
    that needs its parent."""


def is_chd(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            return f.read(8) == MAGIC
    except OSError:
        return False


class BitReader:
    """Bits from the most significant first; past the end they read as 0."""

    def __init__(self, data: bytes) -> None:
        self.data = data + bytes(8)  # room to peek past the end
        self.bits = len(data) * 8
        self.pos = 0

    def peek(self, n: int) -> int:
        if n == 0:
            return 0
        byte, skip = divmod(self.pos, 8)
        if byte >= len(self.data) - 8:
            return 0
        width = (skip + n + 7) // 8
        chunk = int.from_bytes(self.data[byte:byte + width], "big")
        return (chunk >> (width * 8 - skip - n)) & ((1 << n) - 1)

    def read(self, n: int) -> int:
        v = self.peek(n)
        self.pos += n
        return v

    def overflowed(self) -> bool:
        return self.pos > self.bits


class Huffman:
    """MAME's Huffman decoder: canonical codes of up to `maxbits` bits, with
    the code lengths read from the stream (an RLE- or Huffman-coded tree)."""

    def __init__(self, numcodes: int, maxbits: int) -> None:
        self.numcodes = numcodes
        self.maxbits = maxbits
        self.lengths = [0] * numcodes
        self.lookup: list[int] = []

    def import_tree_rle(self, bits: BitReader) -> None:
        numbits = 5 if self.maxbits >= 16 else 4 if self.maxbits >= 8 else 3
        node = 0
        while node < self.numcodes:
            nodebits = bits.read(numbits)
            if nodebits != 1:
                self.lengths[node] = nodebits
                node += 1
                continue
            nodebits = bits.read(numbits)
            if nodebits == 1:
                self.lengths[node] = nodebits
                node += 1
                continue
            repcount = bits.read(numbits) + 3
            if node + repcount > self.numcodes:
                raise ChdError("a damaged CHD (a Huffman tree)")
            self.lengths[node:node + repcount] = [nodebits] * repcount
            node += repcount
        self._build()

    def import_tree_huffman(self, bits: BitReader) -> None:
        # A small tree first, for the code lengths of the big one.
        small = Huffman(24, 6)
        small.lengths[0] = bits.read(3)
        start = bits.read(3) + 1
        count = 0
        for index in range(1, 24):
            if index < start or count == 7:
                small.lengths[index] = 0
            else:
                count = bits.read(3)
                small.lengths[index] = 0 if count == 7 else count
        small._build()
        rlefullbits = (self.numcodes - 9).bit_length()
        code, last = 0, 0
        while code < self.numcodes:
            value = small.decode(bits)
            if value != 0:
                last = value - 1
                self.lengths[code] = last
                code += 1
            else:
                count = bits.read(3) + 2
                if count == 7 + 2:
                    count += bits.read(rlefullbits)
                while count and code < self.numcodes:
                    self.lengths[code] = last
                    code += 1
                    count -= 1
        self._build()

    def _build(self) -> None:
        histogram = [0] * 33
        for length in self.lengths:
            if length > self.maxbits:
                raise ChdError("a damaged CHD (a Huffman tree)")
            histogram[length] += 1
        start = 0
        for length in range(32, 0, -1):
            nextstart = (start + histogram[length]) >> 1
            if length != 1 and nextstart * 2 != start + histogram[length]:
                raise ChdError("a damaged CHD (a Huffman tree)")
            histogram[length] = start
            start = nextstart
        lookup = [0] * (1 << self.maxbits)
        for code, length in enumerate(self.lengths):
            if length == 0:
                continue
            bits = histogram[length]
            histogram[length] += 1
            shift = self.maxbits - length
            first = bits << shift
            lookup[first:first + (1 << shift)] = [(code << 5) | length] * (1 << shift)
        self.lookup = lookup

    def decode(self, bits: BitReader) -> int:
        entry = self.lookup[bits.peek(self.maxbits)]
        bits.pos += entry & 0x1F
        return entry >> 5


def crc16(data: bytes) -> int:
    """CRC-16/CCITT-FALSE, which the map's check uses."""
    return binascii.crc_hqx(data, 0xFFFF)


def _signed(v: int, bits: int) -> int:
    return v - (1 << bits) if bits and v >> (bits - 1) else v


def _flac_frames(data: bytes, samples: int) -> list[list[int]]:
    """FLAC frames of 16-bit stereo, as CHD's FLAC codec stores a hunk (the
    stream without its header): the two channels' samples."""
    bits = BitReader(data)
    out: list[list[int]] = [[], []]
    while len(out[0]) < samples:
        if bits.read(15) != 0x7FFC:
            raise ChdError("a damaged CHD (a FLAC frame)")
        bits.read(1)  # blocking strategy
        size_code, rate_code = bits.read(4), bits.read(4)
        channels, depth_code = bits.read(4), bits.read(3)
        bits.read(1)
        # The frame's number, UTF-8 style.
        first = bits.read(8)
        extra = 0
        while first & (0x80 >> extra) and extra < 7:
            extra += 1
        for _ in range(max(extra - 1, 0)):
            bits.read(8)
        if size_code == 1:
            blocksize = 192
        elif 2 <= size_code <= 5:
            blocksize = 576 << (size_code - 2)
        elif size_code == 6:
            blocksize = bits.read(8) + 1
        elif size_code == 7:
            blocksize = bits.read(16) + 1
        elif size_code >= 8:
            blocksize = 256 << (size_code - 8)
        else:
            raise ChdError("a damaged CHD (a FLAC frame)")
        if rate_code == 12:
            bits.read(8)
        elif rate_code in (13, 14):
            bits.read(16)
        depth = {0: 16, 1: 8, 2: 12, 4: 16, 5: 20, 6: 24, 7: 32}.get(depth_code)
        if depth is None or channels > 10:
            raise ChdError("a damaged CHD (a FLAC frame)")
        bits.read(8)  # CRC-8
        count = 2 if channels >= 8 else channels + 1
        decoded = []
        for ch in range(count):
            # The side channel has a bit more.
            sub_depth = depth + (1 if (channels == 8 and ch == 1) or (channels == 9 and ch == 0)
                                 or (channels == 10 and ch == 1) else 0)
            decoded.append(_flac_subframe(bits, blocksize, sub_depth))
        if channels == 8:  # left, side
            decoded[1] = [l - s for l, s in zip(decoded[0], decoded[1])]
        elif channels == 9:  # side, right
            decoded[0] = [s + r for s, r in zip(decoded[0], decoded[1])]
        elif channels == 10:  # mid, side
            left, right = [], []
            for m, s in zip(decoded[0], decoded[1]):
                m = (m << 1) | (s & 1)
                left.append((m + s) >> 1)
                right.append((m - s) >> 1)
            decoded = [left, right]
        if count != 2:
            raise ChdError("a damaged CHD (a FLAC frame that isn't stereo)")
        bits.pos = (bits.pos + 7) // 8 * 8 + 16  # to the byte, then the CRC-16
        if bits.overflowed():
            raise ChdError("a damaged CHD (a FLAC frame cut short)")
        out[0] += decoded[0]
        out[1] += decoded[1]
    return out


def _flac_subframe(bits: BitReader, blocksize: int, depth: int) -> list[int]:
    if bits.read(1):
        raise ChdError("a damaged CHD (a FLAC subframe)")
    kind = bits.read(6)
    wasted = 0
    if bits.read(1):
        wasted = 1
        while not bits.read(1):
            wasted += 1
    depth -= wasted
    if kind == 0:  # constant
        samples = [_signed(bits.read(depth), depth)] * blocksize
    elif kind == 1:  # verbatim
        samples = [_signed(bits.read(depth), depth) for _ in range(blocksize)]
    elif 8 <= kind <= 12:  # fixed predictors
        order = kind - 8
        samples = [_signed(bits.read(depth), depth) for _ in range(order)]
        samples += _flac_residual(bits, blocksize, order)
        fixed = [[], [1], [2, -1], [3, -3, 1], [4, -6, 4, -1]][order]
        for i in range(order, blocksize):
            samples[i] += sum(c * samples[i - 1 - j] for j, c in enumerate(fixed))
    elif kind >= 32:  # linear prediction
        order = kind - 31
        samples = [_signed(bits.read(depth), depth) for _ in range(order)]
        precision = bits.read(4) + 1
        if precision == 16:
            raise ChdError("a damaged CHD (a FLAC subframe)")
        shift = _signed(bits.read(5), 5)
        coefs = [_signed(bits.read(precision), precision) for _ in range(order)]
        samples += _flac_residual(bits, blocksize, order)
        for i in range(order, blocksize):
            prediction = sum(c * samples[i - 1 - j] for j, c in enumerate(coefs))
            samples[i] += prediction >> shift if shift >= 0 else prediction << -shift
    else:
        raise ChdError("a damaged CHD (a FLAC subframe)")
    return [s << wasted for s in samples] if wasted else samples


def _flac_residual(bits: BitReader, blocksize: int, order: int) -> list[int]:
    method = bits.read(2)
    if method > 1:
        raise ChdError("a damaged CHD (a FLAC residual)")
    param_bits, escape = (4, 15) if method == 0 else (5, 31)
    partition_order = bits.read(4)
    out: list[int] = []
    for partition in range(1 << partition_order):
        n = (blocksize >> partition_order) - (order if partition == 0 else 0)
        param = bits.read(param_bits)
        if param == escape:
            raw = bits.read(5)
            out += [_signed(bits.read(raw), raw) for _ in range(n)]
            continue
        for _ in range(n):
            q = 0
            while not bits.read(1):
                q += 1
                if q > 1 << 16:
                    raise ChdError("a damaged CHD (a FLAC residual)")
            v = (q << param) | bits.read(param)
            out.append((v >> 1) ^ -(v & 1))
    return out


class Chd:
    """A CHD (version 5) of a DVD's image, read like the image."""

    def __init__(self, path: Path) -> None:
        self.file = path.open("rb")
        header = self.file.read(124)
        if header[:8] != MAGIC:
            raise ChdError("not a CHD")
        length, version = struct.unpack(">II", header[8:16])
        if version != 5 or length < 124:
            raise ChdError(f"a CHD of version {version}, which isn't read here; make one with chdman createdvd")
        self.codecs = [header[16 + 4 * i:20 + 4 * i] for i in range(4)]
        self.size, mapoffset, metaoffset = struct.unpack(">QQQ", header[32:56])
        self.hunk_bytes, self.unit_bytes = struct.unpack(">II", header[56:64])
        if any(header[104:124]):
            raise ChdError("a CHD that needs its parent CHD; make a whole one from the .iso with chdman createdvd")
        if not self.hunk_bytes or not self.unit_bytes or self.hunk_bytes > 1 << 20:
            raise ChdError("a damaged CHD (its header)")
        self._check_metadata(metaoffset)
        for codec in self.codecs:
            if codec != b"\0\0\0\0" and codec not in (b"lzma", b"zlib", b"huff", b"flac", b"zstd"):
                raise ChdError(f"a CHD compressed with {codec.decode('ascii', 'replace')}, which isn't read here; "
                               "make one from the .iso with chdman createdvd")
        self.hunks = (self.size + self.hunk_bytes - 1) // self.hunk_bytes
        self.compressed = self.codecs[0] != b"\0\0\0\0"
        self.map = self._read_map(mapoffset)
        self.cache: dict[int, bytes] = {}

    def close(self) -> None:
        self.file.close()

    def __enter__(self) -> "Chd":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def _check_metadata(self, offset: int) -> None:
        for _ in range(1000):
            if offset == 0:
                return
            self.file.seek(offset)
            entry = self.file.read(16)
            if len(entry) < 16:
                raise ChdError("a damaged CHD (its metadata)")
            if entry[:4] in CD_TAGS:
                raise ChdError("a CD's CHD (made with chdman createcd); OpenGP reads CHDs made from a GameCube or "
                               "Triforce .iso with chdman createdvd")
            offset = struct.unpack(">Q", entry[8:16])[0]
        raise ChdError("a damaged CHD (its metadata)")

    def _read_map(self, offset: int) -> list[tuple[int, int, int]]:
        """Each hunk's (type, length, offset)."""
        self.file.seek(offset)
        if not self.compressed:
            raw = self.file.read(self.hunks * 4)
            if len(raw) != self.hunks * 4:
                raise ChdError("a damaged CHD (its map)")
            return [(NONE, self.hunk_bytes, struct.unpack_from(">I", raw, 4 * h)[0] * self.hunk_bytes)
                    for h in range(self.hunks)]
        head = self.file.read(16)
        if len(head) != 16:
            raise ChdError("a damaged CHD (its map)")
        mapbytes = struct.unpack(">I", head[0:4])[0]
        firstoffs = int.from_bytes(head[4:10], "big")
        mapcrc = struct.unpack(">H", head[10:12])[0]
        lengthbits, selfbits, parentbits = head[12], head[13], head[14]
        if max(lengthbits, selfbits, parentbits) > 32:
            raise ChdError("a damaged CHD (its map)")
        bits = BitReader(self.file.read(mapbytes))
        types = Huffman(16, 8)
        types.import_tree_rle(bits)
        kinds = []
        repcount, last = 0, 0
        for _ in range(self.hunks):
            if repcount > 0:
                kinds.append(last)
                repcount -= 1
                continue
            if bits.overflowed():
                raise ChdError("a damaged CHD (its map)")
            value = types.decode(bits)
            if value == RLE_SMALL:
                repcount = 2 + types.decode(bits)
                kinds.append(last)
            elif value == RLE_LARGE:
                repcount = 2 + 16 + (types.decode(bits) << 4)
                repcount += types.decode(bits)
                kinds.append(last)
            else:
                kinds.append(value)
                last = value
        entries = []
        raw = bytearray()
        current, last_self, last_parent = firstoffs, 0, 0
        for hunk, kind in enumerate(kinds):
            offset, length, crc = current, 0, 0
            if kind <= TYPE_3:
                length = bits.read(lengthbits)
                current += length
                crc = bits.read(16)
            elif kind == NONE:
                length = self.hunk_bytes
                current += length
                crc = bits.read(16)
            elif kind == SELF:
                offset = last_self = bits.read(selfbits)
            elif kind == PARENT:
                offset = last_parent = bits.read(parentbits)
            elif kind in (SELF_0, SELF_1):
                if kind == SELF_1:
                    last_self += 1
                kind, offset = SELF, last_self
            elif kind == PARENT_SELF:
                kind = PARENT
                offset = last_parent = hunk * self.hunk_bytes // self.unit_bytes
            elif kind in (PARENT_0, PARENT_1):
                if kind == PARENT_1:
                    last_parent += self.hunk_bytes // self.unit_bytes
                kind, offset = PARENT, last_parent
            entries.append((kind, length, offset))
            raw += bytes([kind]) + length.to_bytes(3, "big") + offset.to_bytes(6, "big") + crc.to_bytes(2, "big")
        if crc16(bytes(raw)) != mapcrc:
            raise ChdError("a damaged CHD (its map's check)")
        return entries

    def _hunk(self, hunk: int, depth: int = 0) -> bytes:
        if hunk in self.cache:
            return self.cache[hunk]
        kind, length, offset = self.map[hunk]
        if kind == SELF:
            if offset >= self.hunks or depth > 16:
                raise ChdError("a damaged CHD (its map)")
            data = self._hunk(offset, depth + 1)
        elif kind == PARENT:
            raise ChdError("a CHD that needs its parent CHD")
        elif kind == NONE:
            if not self.compressed and offset == 0:
                data = bytes(self.hunk_bytes)
            else:
                self.file.seek(offset)
                data = self.file.read(self.hunk_bytes)
        else:
            self.file.seek(offset)
            data = self._decompress(self.codecs[kind], self.file.read(length))
        if len(data) != self.hunk_bytes:
            raise ChdError(f"a damaged CHD (hunk {hunk})")
        if len(self.cache) > 64:
            self.cache.clear()
        self.cache[hunk] = data
        return data

    def _decompress(self, codec: bytes, data: bytes) -> bytes:
        n = self.hunk_bytes
        try:
            if codec == b"zlib":
                return zlib.decompressobj(-15).decompress(data, n)
            if codec == b"lzma":
                # No header: the properties chdman's LZMA encoder uses (level 8,
                # lc 3, lp 0, pb 2), with a dictionary no smaller than a hunk.
                filters = [{"id": lzma.FILTER_LZMA1, "dict_size": max(n, 4096), "lc": 3, "lp": 0, "pb": 2}]
                return lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=filters).decompress(data, n)
            if codec == b"zstd":
                try:
                    from compression import zstd  # Python 3.14
                except ImportError:
                    raise ChdError("a CHD compressed with Zstandard, which needs Python 3.14 here; convert it "
                                   "with chdman extractdvd, or use OpenGP's launcher") from None
                return zstd.decompress(data)[:n]
            if codec == b"huff":
                bits = BitReader(data)
                tree = Huffman(256, 16)
                tree.import_tree_huffman(bits)
                out = bytes(tree.decode(bits) for _ in range(n))
                if bits.overflowed():
                    raise ChdError("a damaged CHD (a Huffman hunk)")
                return out
            if codec == b"flac":
                if not data or data[:1] not in (b"L", b"B"):
                    raise ChdError("a damaged CHD (a FLAC hunk)")
                left, right = _flac_frames(data[1:], n // 4)
                order = "<" if data[:1] == b"L" else ">"
                samples = [s for pair in zip(left[:n // 4], right[:n // 4]) for s in pair]
                return struct.pack(f"{order}{len(samples)}h", *samples)
        except (zlib.error, lzma.LZMAError, ValueError, IndexError, struct.error) as e:
            raise ChdError(f"a damaged CHD ({codec.decode('ascii', 'replace')}: {e})") from None
        raise ChdError(f"a CHD compressed with {codec!r}, which isn't read here")

    def read(self, offset: int, size: int) -> bytes:
        """`size` bytes of the disc at `offset`, cut short at its end."""
        size = max(0, min(size, self.size - offset))
        out = bytearray()
        while size > 0:
            hunk, at = divmod(offset, self.hunk_bytes)
            n = min(size, self.hunk_bytes - at)
            out += self._hunk(hunk)[at:at + n]
            offset += n
            size -= n
        return bytes(out)


def main(argv: list[str]) -> int:
    if len(argv) not in (1, 3):
        print(__doc__)
        return 2
    try:
        with Chd(Path(argv[0])) as chd:
            if len(argv) == 1:
                codecs = ", ".join(c.decode("ascii", "replace") for c in chd.codecs if c != b"\0\0\0\0") or "none"
                print(f"{argv[0]}: {chd.size} bytes in {chd.hunks} hunks of {chd.hunk_bytes}, compressed with {codecs}")
            else:
                sys.stdout.buffer.write(chd.read(int(argv[1], 0), int(argv[2], 0)))
    except (OSError, ChdError) as e:
        print(f"{argv[0]}: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
