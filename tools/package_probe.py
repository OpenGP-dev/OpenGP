#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that an installer package can build a game, without any game.

Compiles the test suite's recompiled fixture (tests/fixture, from a build
tree) and a small launcher the way the installer compiles a game (the flags,
libraries and compiler from the package's sdk/package.toml), links it, and
runs it with --version. CI uses it for the packages it cannot play.

    python tools/package_probe.py PACKAGE_DIR BUILD_DIR [--cxx COMPILER]
    python tools/package_probe.py PACKAGE_DIR BUILD_DIR --toolchain DIR

--toolchain builds with the package's [toolchain], unpacked in DIR (the folder
its archive makes), and its link flags, as the installer does with the
compiler it downloads. Where a fallback toolchain names the glibc its programs
need, the probe checks that they need no newer one, and runs the probe only on
a system that has it.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

PROBE_MAIN = r"""
#include "app/launcher.h"
#include "ppc_recomp_shared.h"

int main(int argc, char** argv) {
  app::Game game;
  game.id = "GTST01";
  game.title = "Package probe";
  game.module = &guest::g_module;
  return app::run(game, argc, argv);
}
"""


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("package", type=Path)
    parser.add_argument("build", type=Path)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--cxx")
    group.add_argument("--toolchain", type=Path)
    args = parser.parse_args()

    sdk = args.package / "sdk"
    config = tomllib.loads((sdk / "package.toml").read_text())
    build = config["build"]
    # The games' hand-written sources the installer compiles must all be there.
    missing = [str(p) for game in config["games"]
               for p in [sdk / "games" / "common" / s for s in build["common_sources"]] +
                        [sdk / "games" / game / s for s in build["game_sources"]]
               if not p.is_file()]
    if missing:
        print("the package lacks game sources it lists:", *missing, sep="\n  ")
        return 1
    cxx = args.cxx
    toolchain = config.get("toolchain")
    extra_link_flags = []
    if args.toolchain:
        if not toolchain:
            print("the package has no [toolchain]")
            return 1
        cxx = str(args.toolchain / toolchain["cxx"])
        extra_link_flags = toolchain.get("link_flags", [])
    elif not cxx:
        if toolchain and not toolchain.get("fallback", False):
            cxx = str(args.package / "toolchain" / toolchain["dir"] / toolchain["cxx"])
        else:
            cxx = build["cxx"][0]
    generated = args.build / "tests" / "fixture" / "generated"
    sources = sorted(generated.glob("*.cpp"))
    if not sources:
        print(f"no generated fixture sources in {generated}")
        return 1

    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        main_cpp = work / "probe_main.cpp"
        # The fixture's mid-function hooks are defined by the test suite; here they do nothing.
        header = (generated / "ppc_recomp_shared.h").read_text()
        hooks = "".join(f"PPC_HOOK({h}) {{}}\n" for h in re.findall(r"^PPC_HOOK\((\w+)\);", header, re.M))
        main_cpp.write_text(PROBE_MAIN + "namespace guest {\n" + hooks + "}\n")
        flags = build["cxx_flags"] + [f"-I{sdk / 'include'}", f"-I{generated}"]
        objects = []
        for i, src in enumerate([main_cpp] + sources):
            obj = work / f"{i}.o"
            subprocess.run([cxx, *flags, "-c", str(src), "-o", str(obj)], check=True)
            objects.append(str(obj))
        exe = work / ("probe" + build["executable_suffix"])
        libs = [str(sdk / lib) for lib in build["libs"]]
        if build.get("link_group", True):
            libs = ["-Wl,--start-group", *libs, "-Wl,--end-group"]
        subprocess.run([cxx, *objects, *build["link_flags"], *extra_link_flags, *libs, *build["system_libs"],
                        "-o", str(exe)], check=True)
        glibc = toolchain.get("glibc") if args.toolchain else None
        if glibc:
            needed = glibc_needed(exe)
            print(f"the probe needs glibc {fmt(needed)}; the package says {glibc}")
            if needed > version(glibc):
                print("the toolchain's programs need a newer glibc than package.toml's [toolchain] glibc says")
                return 1
            have = os.confstr("CS_GNU_LIBC_VERSION").split()[-1]
            if version(have) < version(glibc):
                print(f"not run: this system has glibc {have}")
                print("package probe: OK")
                return 0
        out = subprocess.run([str(exe), "--version"], capture_output=True, text=True, check=True).stdout
        print(out.strip())
        if not out.startswith(f"OpenGP {config['version']}: Package probe"):
            print("unexpected --version output")
            return 1
    print("package probe: OK")
    return 0


def version(text: str) -> tuple[int, ...]:
    return tuple(int(n) for n in text.split("."))


def fmt(v: tuple[int, ...]) -> str:
    return ".".join(map(str, v))


def glibc_needed(exe: Path) -> tuple[int, ...]:
    """The newest GLIBC_ symbol version the program asks for."""
    out = subprocess.run(["readelf", "-V", "-W", str(exe)], capture_output=True, text=True, check=True).stdout
    return max(version(v) for v in re.findall(r"Name: GLIBC_([0-9.]+)", out))


if __name__ == "__main__":
    sys.exit(main())
