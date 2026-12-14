#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Pair the functions of two games by where they are, between the ones they share.

crossmatch.py pairs functions whose code is the same, one to one. Many more
are the same function rebuilt from changed source, or code that is in the
game more than once (getters), which it can't pair. Both games keep most of
their code in the same order, so this pairs those by place:

  * functions with the same name in both games are anchors (the longest run
    of them that is in the same order in both);
  * between two anchors, a function whose code is the same as one function's
    on the other side, and no other's there, is an anchor too;
  * where both sides have as many functions between two anchors, they are
    paired in order; where they have not, they are aligned in order by their
    evidence, and only the strongest pairs are kept;
  * a pair is kept only if its evidence agrees: the same code (with the
    fields the linker fills in left out: branch targets, and the immediates
    that make addresses; a field's offset from a register stays), or a size
    near the other's with calls, callers and named data that agree. A call
    or caller agrees when it is to or from a function already paired with
    the other's, and disagrees when the other's is paired with another;
  * a function of four instructions or fewer is a getter or a setter that its
    callers call along with its siblings, so only its named data, or being
    alone between two anchors, can pair it.

It repeats until nothing changes, each pair an anchor for the next pass.

    python tools/alignmatch.py A.dol A_symbols.txt B.dol B_symbols.txt [--apply] [--verbose]

Prints how many of B's functions with generated names (fn_XXXXXXXX,
dtor_XXXXXXXX) it pairs, and why. With --apply, gives them A's names, when B
has no symbol of that name yet. A name that ends in its A function's address
(Stub_NoOp_800304D4) gets B's; a name with another address in it is skipped.
Names hand-written code uses are kept (naming.py).

    python tools/alignmatch.py A.dol A_symbols.txt B.dol B_symbols.txt --check [SEEDS]

Measures it on the names B shares with A: hides 20% of them, and 10% more
whose A functions it takes away too (anything paired with those is wrong),
three ways: as they are, with their code disguised (so only place, size,
calls and data can pair them), and with their sizes changed as well. Counts
what comes back right and wrong, over SEEDS samples (3).

    python tools/alignmatch.py orig/GGPE02/sys/main.dol games/mkgp2/config/symbols.txt \\
                               orig/GGPE01/sys/main.dol games/mkgp1/config/symbols.txt --apply
"""

from __future__ import annotations

import bisect
import random
import re
import struct
import sys
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from crossmatch import Dol, data_references, small_data_bases  # noqa: E402
from naming import handwritten_names  # noqa: E402

FUNCTION = re.compile(r"^(\S+) = \.text:0x([0-9A-F]+); // type:function size:0x([0-9A-F]+)")
OBJECT = re.compile(r"^(\S+) = \.[\w.]+:0x([0-9A-F]+); // type:object size:0x([0-9A-F]+)")
GENERATED = re.compile(r"^(fn|dtor)_[0-9A-F]{8}$")
HAS_ADDRESS = re.compile(r"[0-9A-Fa-f]{8}")
IDENTIFIER = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
TINY = 0x10  # four instructions


def code_key(code: bytes) -> tuple[int, ...]:
    """The instructions without what the linker fills in: branch targets, and
    the immediates that make addresses (lis, and addi, ori, loads and stores
    through r2, r13 or a register lis set)."""
    words, high = [], set()
    for (w,) in struct.iter_unpack(">I", code):
        op, rd, ra = w >> 26, (w >> 21) & 31, (w >> 16) & 31
        if op == 18:  # b, bl
            w &= 0xFC000003
        elif op == 15 and ra == 0:  # lis rD
            words.append(w & 0xFFFF0000)
            high.add(rd)
            continue
        elif op == 24:  # ori rA, rS
            if rd in high:
                w &= 0xFFFF0000
                high.add(ra)
            else:
                high.discard(ra)
            words.append(w)
            continue
        elif (op == 14 or 32 <= op <= 55) and (ra in (2, 13) or ra in high):  # addi, loads, stores
            w &= 0xFFFF0000
        if op == 14 or op <= 35 or 40 <= op <= 43 or 48 <= op <= 51 or op == 31:  # writes rD
            high.discard(rd)
        words.append(w)
    return tuple(words)


class Game:
    def __init__(self, dol_path: str, symbols_path: str):
        dol = Dol(dol_path)
        self.functions: list[tuple[int, int, str]] = []
        objects: list[tuple[int, int, str]] = []
        with open(symbols_path) as f:
            for line in f:
                if m := FUNCTION.match(line):
                    self.functions.append((int(m[2], 16), int(m[3], 16), m[1]))
                elif m := OBJECT.match(line):
                    objects.append((int(m[2], 16), int(m[3], 16), m[1]))
        self.functions.sort()
        objects.sort()
        self.names = [name for _, _, name in self.functions]
        self.sizes = [size for _, size, _ in self.functions]
        self.object_names = {name for _, _, name in objects}
        index = {address: i for i, (address, _, _) in enumerate(self.functions)}
        object_starts = [address for address, _, _ in objects]
        bases = small_data_bases(dol, self.functions)
        n = len(self.functions)
        self.key: list[tuple] = [()] * n
        self.calls: list[set[int]] = [set() for _ in range(n)]
        self.callers: list[set[int]] = [set() for _ in range(n)]
        self.data: list[set[str]] = [set() for _ in range(n)]
        for i, (address, size, _) in enumerate(self.functions):
            code = dol.read(address, size) or b""
            self.key[i] = code_key(code) + (size,)
            for k, (w,) in enumerate(struct.iter_unpack(">I", code)):
                if w >> 26 != 18:
                    continue
                offset = w & 0x03FFFFFC
                if offset & 0x02000000:
                    offset -= 0x04000000
                target = (offset if w & 2 else address + 4 * k + offset) & 0xFFFFFFFF
                j = index.get(target)
                if j is not None and j != i and (w & 1 or not address <= target < address + size):
                    self.calls[i].add(j)
                    self.callers[j].add(i)
            # The named data it reaches (names made of an address are this game's alone).
            for target in data_references(dol, address, size, bases).values():
                o = bisect.bisect_right(object_starts, target) - 1
                if o >= 0 and objects[o][0] <= target < objects[o][0] + max(objects[o][1], 1):
                    name = objects[o][2]
                    if not name.startswith(("lbl_", "@", "jumptable_")) and not HAS_ADDRESS.search(name):
                        self.data[i].add(name)


def longest_chain(pairs: list[tuple[int, int]]) -> list[tuple[int, int]]:
    """The longest run of pairs that goes up on both sides."""
    pairs = sorted(pairs)
    tails: list[int] = []
    previous: list[int | None] = [None] * len(pairs)
    for k, (_, j) in enumerate(pairs):
        p = bisect.bisect_left([pairs[t][1] for t in tails], j)
        if p:
            previous[k] = tails[p - 1]
        if p == len(tails):
            tails.append(k)
        else:
            tails[p] = k
    chain, k = [], tails[-1] if tails else None
    while k is not None:
        chain.append(pairs[k])
        k = previous[k]
    return chain[::-1]


class Aligner:
    def __init__(self, a: Game, b: Game, hidden=frozenset(), withheld=frozenset(), sizes=None):
        self.a, self.b = a, b
        self.sizes = sizes or {}  # --check: B's sizes, changed
        self.named = [None if GENERATED.match(n) or i in hidden else n for i, n in enumerate(b.names)]
        self.withheld = withheld
        self.taken = {n for n in self.named if n}
        where: dict[str, list[int]] = defaultdict(list)
        for i, name in enumerate(a.names):
            where[name].append(i)
        anchors = [(i, where[n][0]) for n, i in ((n, i) for i, n in enumerate(self.named))
                   if n and not HAS_ADDRESS.search(n) and len(where.get(n, ())) == 1]
        self.ba = dict((i, j) for j, i in ((j, i) for i, j in longest_chain(anchors)))
        self.ab = {j: i for i, j in self.ba.items()}
        self.found: dict[int, tuple[int, str]] = {}

    def free_b(self, i: int) -> bool:
        return self.named[i] is None and i not in self.ba

    def free_a(self, j: int) -> bool:
        name = self.a.names[j]
        return j not in self.ab and j not in self.withheld and not GENERATED.match(name) and name not in self.taken

    def evidence(self, i: int, j: int) -> tuple[int, int]:
        a, b = self.a, self.b
        agree = disagree = 0
        if b.sizes[i] > TINY:  # a getter's callers call its siblings too
            for mine, theirs in ((b.calls[i], a.calls[j]), (b.callers[i], a.callers[j])):
                for c in mine:
                    if c in self.ba:
                        if self.ba[c] in theirs:
                            agree += 1
                        else:
                            disagree += 1
                disagree += sum(1 for t in theirs if t in self.ab and self.ab[t] not in mine)
        else:
            for mine, theirs in ((b.calls[i], a.calls[j]), (b.callers[i], a.callers[j])):
                disagree += sum(1 for c in mine if c in self.ba and self.ba[c] not in theirs)
                disagree += sum(1 for t in theirs if t in self.ab and self.ab[t] not in mine)
        agree += len(b.data[i] & a.data[j])
        disagree += sum(1 for n in b.data[i] - a.data[j] if n in a.object_names)
        disagree += sum(1 for n in a.data[j] - b.data[i] if n in b.object_names)
        return agree, disagree

    def same_code(self, i: int, j: int, alone: bool) -> bool:
        if self.b.key[i] != self.a.key[j]:
            return False
        agree, disagree = self.evidence(i, j)
        return disagree == 0 and (self.b.sizes[i] > TINY or agree >= 1 or alone)

    def in_order(self, i: int, j: int, alone: bool) -> str | None:
        """For two gaps of the same length, paired in order."""
        if self.b.key[i] == self.a.key[j]:
            return "same code" if self.same_code(i, j, alone) else None
        mine, theirs = self.sizes.get(i, self.b.sizes[i]), self.a.sizes[j]
        agree, disagree = self.evidence(i, j)
        r = mine / theirs
        if mine == theirs and agree >= 1 and disagree == 0:
            return "same size"
        if 0.67 <= r <= 1.5 and agree >= 2 and disagree * 4 <= agree:
            return "calls and data"
        if 0.8 <= r <= 1.25 and agree >= 1 and disagree == 0:
            return "calls and data"
        return None

    def aligned(self, i: int, j: int) -> tuple[int, str | None]:
        """For two gaps of different lengths, where place says less."""
        if self.b.key[i] == self.a.key[j]:
            return (100, "same code, aligned") if self.same_code(i, j, False) else (0, None)
        mine, theirs = self.sizes.get(i, self.b.sizes[i]), self.a.sizes[j]
        agree, disagree = self.evidence(i, j)
        r = mine / theirs
        if mine == theirs and agree >= 2 and disagree == 0:
            return 10 + agree, "same size, aligned"
        if 0.67 <= r <= 1.5 and ((agree >= 3 and disagree == 0) or (agree >= 10 and disagree * 10 <= agree)):
            return agree - disagree, "calls and data, aligned"
        return 0, None

    def align(self, gap_b: list[int], gap_a: list[int]) -> list[tuple[int, int, str]]:
        """The pairs aligned() takes, in order, with the most evidence in all."""
        n, m = len(gap_b), len(gap_a)
        score = [[self.aligned(i, j) for j in gap_a] for i in gap_b]
        best = [[0] * (m + 1) for _ in range(n + 1)]
        for x in range(n - 1, -1, -1):
            for y in range(m - 1, -1, -1):
                both = best[x + 1][y + 1] + score[x][y][0] if score[x][y][1] else -1
                best[x][y] = max(best[x + 1][y], best[x][y + 1], both)
        out, x, y = [], 0, 0
        while x < n and y < m:
            if score[x][y][1] and best[x][y] == best[x + 1][y + 1] + score[x][y][0]:
                out.append((gap_b[x], gap_a[y], score[x][y][1]))
                x, y = x + 1, y + 1
            elif best[x][y] == best[x + 1][y]:
                x += 1
            else:
                y += 1
        return out

    def pair(self, i: int, j: int, why: str) -> None:
        self.ba[i], self.ab[j] = j, i
        self.found[i] = (j, why)

    def run(self) -> dict[int, tuple[int, str]]:
        changed = True
        while changed:
            changed = False
            chain = sorted(self.ba.items())
            bounds = [(-1, -1)] + chain + [(len(self.b.names), len(self.a.names))]
            for (b0, a0), (b1, a1) in zip(bounds, bounds[1:]):
                gap_b, gap_a = list(range(b0 + 1, b1)), list(range(a0 + 1, a1))
                if not gap_b or not gap_a:
                    continue
                keys_b, keys_a = defaultdict(list), defaultdict(list)
                for i in gap_b:
                    keys_b[self.b.key[i]].append(i)
                for j in gap_a:
                    keys_a[self.a.key[j]].append(j)
                alone = len(gap_b) == 1 and len(gap_a) == 1
                for key, (i, *more) in keys_b.items():
                    if not more and len(keys_a.get(key, ())) == 1:
                        j = keys_a[key][0]
                        if self.free_b(i) and self.free_a(j) and self.same_code(i, j, alone):
                            self.pair(i, j, "same code")
                            changed = True
                if changed:
                    continue  # the gap is split: start again
                if len(gap_b) == len(gap_a):
                    for i, j in zip(gap_b, gap_a):
                        if self.free_b(i) and self.free_a(j) and (why := self.in_order(i, j, len(gap_b) == 1)):
                            self.pair(i, j, why)
                            changed = True
                elif len(gap_b) * len(gap_a) <= 40000:
                    free_b = [i for i in gap_b if self.free_b(i)]
                    free_a = [j for j in gap_a if self.free_a(j)]
                    if free_b and free_a:
                        for i, j, why in self.align(free_b, free_a):
                            self.pair(i, j, why)
                            changed = True
        return self.found


def check(a: Game, b: Game, seeds: int) -> None:
    where = {n: j for j, n in enumerate(a.names)}
    known = [i for i, n in enumerate(b.names) if not GENERATED.match(n) and n in where and not HAS_ADDRESS.search(n)]
    for way in ("as they are", "code disguised", "code and size changed"):
        totals = Counter()
        for seed in range(1, seeds + 1):
            rng = random.Random(seed)
            sample = rng.sample(known, len(known) * 3 // 10)
            hidden, decoys = frozenset(sample), frozenset(sample[len(known) // 5:])
            withheld = frozenset(where[b.names[i]] for i in decoys)
            saved = list(b.key)
            sizes = {}
            if way != "as they are":
                for i in hidden:
                    b.key[i] = ("disguised", i)
            if way == "code and size changed":
                sizes = {i: b.sizes[i] * rng.choice((0.85, 0.9, 1.1, 1.2)) for i in hidden}
            found = Aligner(a, b, hidden, withheld, sizes).run()
            b.key[:] = saved
            for i, (j, why) in found.items():
                if i not in hidden:
                    continue
                if a.names[j] == b.names[i]:
                    totals["right"] += 1
                else:
                    totals["wrong"] += 1
                    print(f"  wrong (seed {seed}): {b.names[i]} paired with {a.names[j]} ({why})")
            totals["hidden"] += len(hidden) - len(decoys)
            totals["decoys"] += len(decoys)
        print(f"{way}: {totals['right']} of {totals['hidden']} hidden names back, {totals['wrong']} wrong "
              f"({totals['decoys']} decoys)")


def new_name(a: Game, b: Game, i: int, j: int) -> str | None:
    """A's name for B's function, with A's address in it made B's."""
    name, theirs, mine = a.names[j], a.functions[j][0], b.functions[i][0]
    if name.endswith(f"_{theirs:08X}"):
        name = f"{name[:-8]}{mine:08X}"
    if HAS_ADDRESS.search(name.removesuffix(f"_{mine:08X}")) or not IDENTIFIER.match(name):
        return None
    return name


def apply(path: str, a: Game, b: Game, found: dict[int, tuple[int, str]]) -> int:
    keep = handwritten_names()
    taken = set(b.names)
    renames: dict[str, str] = {}
    for i, (j, _) in sorted(found.items()):
        name = new_name(a, b, i, j)
        if name and name not in taken and b.names[i] not in keep:
            renames[b.names[i]] = name
            taken.add(name)
    lines = Path(path).read_text().split("\n")
    for k, line in enumerate(lines):
        m = FUNCTION.match(line)
        if m and m[1] in renames:
            lines[k] = renames[m[1]] + line[len(m[1]):]
    Path(path).write_text("\n".join(lines))
    return len(renames)


def main(argv: list[str]) -> int:
    args = [x for x in argv if not x.startswith("--")]
    if len(args) < 4:
        print(__doc__)
        return 2
    a, b = Game(args[0], args[1]), Game(args[2], args[3])
    if "--check" in argv:
        check(a, b, int(args[4]) if len(args) > 4 else 3)
        return 0
    found = Aligner(a, b).run()
    why = Counter(w for _, w in found.values())
    print(f"{len(found)} of {sum(1 for n in b.names if GENERATED.match(n))} generated names paired: "
          + ", ".join(f"{n} {w}" for w, n in why.most_common()))
    if "--verbose" in argv:
        for i, (j, w) in sorted(found.items()):
            print(f"  {b.functions[i][0]:08X} {b.names[i]} -> {a.names[j]} ({w}; {b.sizes[i]:#x} and {a.sizes[j]:#x})")
    if "--apply" in argv:
        print(f"renamed {apply(args[3], a, b, found)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
