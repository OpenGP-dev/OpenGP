#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Replace every symbolic link in a Linux package with the file it names.

Qt's deployment puts its libraries in qt/lib under their full version
(libQt6Core.so.6.10.3), with a link named for what the loader looks for
(libQt6Core.so.6). A drive that cannot hold links, such as an exFAT or FAT
microSD card or USB stick, gets none of them when the package is unpacked
there (tar: "Cannot create symlink ... Operation not permitted"), and the
launcher then finds none of its libraries. Neither does a package unpacked on
Windows and copied over.

Each link becomes a copy of its file. Then a shared library that is only there
for its links goes: one whose file name is not its own SONAME, now that a copy
carries that name. The loader looks libraries up by SONAME, so the package is
no bigger than before.

    python tools/flatten_symlinks.py PACKAGE_DIR
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path


def soname(path: Path) -> str | None:
    """The SONAME of a shared library, or None for any other file."""
    with open(path, "rb") as f:
        if f.read(4) != b"\x7fELF":
            return None
    out = subprocess.run(["readelf", "-d", "-W", str(path)], capture_output=True, text=True).stdout
    m = re.search(r"\(SONAME\)\s+Library soname: \[([^\]]+)\]", out)
    return m.group(1) if m else None


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__.strip().splitlines()[-1].strip())
        return 2
    root = Path(sys.argv[1]).resolve()
    links = sorted(Path(d) / name for d, dirs, files in os.walk(root) for name in dirs + files
                   if (Path(d) / name).is_symlink())
    targets: dict[Path, list[Path]] = {}
    for link in links:
        target = link.resolve()
        if not target.is_relative_to(root):
            print(f"{link.relative_to(root)} links outside the package, to {target}")
            return 1
        if not target.is_file():
            print(f"{link.relative_to(root)} links to {target.relative_to(root)}, which is not a file")
            return 1
        targets.setdefault(target, []).append(link)
    for target, names in targets.items():
        for link in names:
            link.unlink()
            shutil.copy2(target, link)
    removed = 0
    for target, names in targets.items():
        name = soname(target)
        if name and name != target.name and any(link.name == name and link.parent == target.parent for link in names):
            target.unlink()
            removed += 1
    left = [p for d, dirs, files in os.walk(root) for p in (Path(d) / n for n in dirs + files) if p.is_symlink()]
    if left:
        print("links left:", *left, sep="\n  ")
        return 1
    print(f"{len(links)} links replaced by their files, {removed} files now only under their SONAME")
    return 0


if __name__ == "__main__":
    sys.exit(main())
