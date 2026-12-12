# SPDX-License-Identifier: GPL-3.0-or-later
"""What the naming tools (sigmatch.py, decompnames.py, crossmatch.py) share.

Hand-written code refers to some guest functions by their symbols.txt names:
PPC_FUNC(AmCoin_Init) overrides a function, as does a macro that expands to
one (MENU_SCREEN_UPDATE(clFlowClass_Update) in games/mkgp2/patches.cpp),
AllocArray(ctx, base) calls one, recomp.toml hooks name the functions they
call, and addr::g_backupData uses a function's or a data object's address
(the generated ppc_addresses.h). Renaming such a symbol breaks the game's
build, so the tools neither rename one nor give its name to another symbol.
"""

from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

HANDWRITTEN = re.compile(r'PPC_(?:FUNC|HOOK|EXTERN_FUNC)\((\w+)\)|^\s*function\s*=\s*"(\w+)"', re.M)
# A call to a guest function: they all take (ctx, base).
CALL = re.compile(r"(?<![\w:.>])(\w+)\(\s*ctx\s*,\s*base\s*\)")
# An address from ppc_addresses.h.
ADDRESS = re.compile(r"\baddr::(\w+)")
# A function-like macro and its body, with its continued lines.
MACRO = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+)\((\w+)\)((?:.*\\\n)*.*)$", re.M)


def handwritten_names(root: Path = ROOT) -> set[str]:
    """The guest names that hand-written code in games/ and runtime/ uses."""
    names = set()
    for top in ("games", "runtime"):
        for path in (root / top).rglob("*"):
            if path.suffix in (".cpp", ".h", ".toml"):
                text = path.read_text(encoding="utf-8", errors="replace")
                for m in HANDWRITTEN.finditer(text):
                    names.add(m[1] or m[2])
                names.update(CALL.findall(text))
                names.update(ADDRESS.findall(text))
                # A macro that overrides the function it is given: the names
                # it is used with in the same file.
                for m in MACRO.finditer(text):
                    macro, param, body = m[1], m[2], m[3]
                    if re.search(rf"PPC_(?:FUNC|HOOK)\(\s*{param}\s*\)", body):
                        names.update(re.findall(rf"\b{macro}\((\w+)\)", text))
    return names
