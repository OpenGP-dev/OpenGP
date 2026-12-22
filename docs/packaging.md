# The installer package

OpenGP releases are installer packages. A package has everything except the games. Its launcher,
`OpenGP`, builds each game on the player's computer from the player's own disc image, so no code
or data from the games is ever distributed. [game-files.md](game-files.md) explains why that
matters.

## Requirements

- **Windows**: Windows 10 version 1809 or later, 64-bit, with a graphics driver that supports
  Vulkan or Direct3D 12 (feature level 11_0). OpenGP uses Vulkan when it can and Direct3D 12
  otherwise, which lets it run on GPUs that have no Vulkan driver for Windows, such as Intel's
  Haswell and Broadwell graphics (HD 4400, HD 4600, HD 5500 and the like). Most GPUs have one or
  both; install your GPU maker's current driver if the game says it found neither. GPUs with
  neither, such as NVIDIA's GeForce 200 and 300 series and Intel's HD 2500 and HD 4000, are not
  supported.
- **Linux**: x86-64, a Vulkan driver (Mesa's, or the GPU maker's), and GCC 12 or later or Clang 16
  or later to build the games, or glibc 2.36 or later, where OpenGP downloads its own compiler.
  OpenGP runs on Ubuntu 22.04, Debian 12 or newer, and SteamOS, with an X11 desktop,
  or XWayland on a Wayland one.
- **macOS**: macOS 13 or later on Apple Silicon, with the Xcode Command Line Tools.

[The compiler](#the-compiler) says where the compiler that builds the games comes from.

The package's folder must be one you can write to: the games, their compiler and your saves all go
in it. Your Documents folder or your desktop is fine; Program Files is not. On Linux it may be on a
drive formatted exFAT or FAT, such as a Steam Deck's microSD card: the package has no symbolic
links, and the compiler, which has many, then goes in your home folder (see
[The compiler](#the-compiler)).

On Linux, OpenGP's window uses Qt's X11 support. The package carries the libraries for it that a
desktop may lack: `libxcb-cursor0`, which the Ubuntu and Xubuntu desktops of 22.04 and 24.04 leave
out, and the other xcb-util libraries. The rest come with an X11 desktop; Ubuntu's, Xubuntu's and
Kubuntu's have them all. If OpenGP doesn't open, run it in a terminal. If it says that it could not
load the Qt platform plugin "xcb", install them. On Debian and Ubuntu:

```sh
sudo apt install libxkbcommon-x11-0 libxcb-xkb1 libxcb-randr0 libxcb-render0 libxcb-shape0 \
  libxcb-shm0 libxcb-sync1 libxcb-xfixes0 libxcb-glx0 libx11-xcb1 libsm6 libice6 \
  libegl1 libgl1 libopengl0 libfontconfig1
```

## Using it

1. Unpack `OpenGP-<version>-windows-x64.zip`, `OpenGP-<version>-linux-x64.tar.gz` or
   `OpenGP-<version>-macos-arm64.tar.gz` into a folder you can write to. Unpack the whole archive:
   on Windows, right-click the zip and choose **Extract All**. OpenGP cannot run from inside the
   zip.
2. Open `OpenGP`, the launcher: `OpenGP.exe` on Windows, `OpenGP.app` on macOS. The first time,
   Windows and macOS may stop you; see [Windows](#opening-the-package-on-windows-the-first-time)
   and [macOS](#opening-the-package-on-macos-the-first-time) below.
3. Add your disc image of each game with **Add disc image**, or drop it on the window. Images in
   the package's `ISO` folder are found without that.
4. Choose **Install**. OpenGP builds the game from your image, once. Then **Play** starts it.

To build a game, OpenGP's installer does four things:

1. It checks the image's game ID, and the SHA-1 of its `main.dol` against the supported release.
2. It recompiles `main.dol` into C++ with the same recompiler the source build uses.
3. It compiles that C++ and the game's hand-written code, and links them with the prebuilt runtime
   into `opengp-mkgp2` or `opengp-mkgp1` in the package folder.
4. It records the image's path in `user/images.toml`, so the game finds the image later.

Building a game takes one to three minutes, once. You can install either game on its own. After
updating the package, OpenGP shows **Update** on each game that an earlier version built, and
builds it again. If you move an image, add it again in OpenGP, and the game uses it from then on.

OpenGP starts the games, which run like a source build's games, as [playing.md](playing.md)
describes. Their settings, saves and screenshots go in the package's `user/` folder.

### Updating

When a newer OpenGP is out, a notice at the top of the launcher says so. **Update** downloads it,
puts it in place of this version and opens OpenGP again. Your saves, Mario Cards and settings (in
`user/`), the images in `ISO/`, the compiler and the games' builds stay as they are. If a game or a
build is running, the update waits for it to end. After a new OpenGP version, choose **Update** on
each game, and OpenGP builds it again for that version. **What's new** opens the release page.

When OpenGP can't update itself, for example when the release has no package for your computer,
the notice shows **Download** instead, which opens the release page. To update by hand:

1. Unpack the new package over the old one, replacing its files. Or unpack it into a new folder and
   move `user/` into it from the old one. Move your images from the old `ISO/` folder into the new
   one too, and `private/` if you made one. Move `toolchain/` as well if there is one (Windows, and
   Linux systems such as SteamOS), so the compiler isn't downloaded again if the new version uses
   the same one. Images you keep elsewhere stay
   where they are.
2. Open `OpenGP` and choose **Update** on each game. OpenGP builds it again for the new version,
   from the image it recorded or one in `ISO/`. If you unpacked into a new folder, don't delete the
   old one until the games start from the new one.

Update every linked cabinet: cabinets on different versions of OpenGP may not link.

### On the command line

`opengp-cli` (`opengp-cli.exe`), next to OpenGP, is the same installer for the command
line. It builds each game from the images you give it, or without any, from the images the games
were built from before, then those in `ISO/`. On Windows you can also drop an image on
`opengp-cli.exe`. If it finds no image for a game, it skips that game and builds the other.

When you run it again, it rebuilds only the games that an earlier version of the package built.
`--force` rebuilds every game. If you move an image, give `opengp-cli` its new path (or drop it
on `opengp-cli.exe`), and the game uses it from then on.

```
opengp-cli [IMAGE...] [--force] [--jobs N] [--cxx COMPILER] [--keep-build]
```

- `--jobs N` compiles N files at a time. The default is one per CPU thread.
- `--cxx COMPILER` uses this C++ compiler instead of the package's.
- `--keep-build` keeps the generated C++ and the object files in `build/<game ID>/`. The installer
  deletes them once the game is built otherwise.
- `--only ID` builds only that game (`GGPE02` or `GGPE01`). An image of the other game is an error.
- `--prepare` is for other launchers: it prints its progress as `progress <0 to 1> <text>` lines
  and never waits for a key at the end.

### RecompLauncher

The package carries a `recomplauncher.json`, which tells [RecompLauncher](https://recomplauncher.com)
how to set OpenGP up: the player picks their GP 2 disc image, RecompLauncher runs
`opengp-cli --prepare --only GGPE02 <image>` to build the game, and Play starts `opengp-mkgp2`
with `--iso <image>`. OpenGP's settings show on the game's page there, and RecompLauncher edits
`user/settings.toml` before each start. Each new version of OpenGP builds the game again.

## The compiler

**Windows.** On first use the installer downloads [llvm-mingw](https://github.com/mstorsjo/llvm-mingw),
a build of Clang for Windows that anyone may redistribute. The download is about 190 MB. The
installer checks its SHA-256 and unpacks the x86-64 part, about 480 MB, into `toolchain/`. It uses
the `curl` and `tar` that come with Windows 10 and later.

**Linux.** The installer uses the system's C++ compiler: the first of `c++`, `g++`, `clang++` and
the versioned names (`g++-12` to `g++-20`, `clang++-16` to `clang++-25`) that is GCC 12 or later or
Clang 16 or later, and that can build a small program. It skips older ones, and ones that are
missing the system's headers or libraries. On Ubuntu 22.04, whose `g++` is GCC 11,
`sudo apt install g++-12` installs one; on newer Debian and Ubuntu, `sudo apt install g++` does.

When no compiler on the system can build, the installer downloads its own, once:
[Bootlin's](https://toolchains.bootlin.com) GCC 12 toolchain for x86-64 with glibc, which carries
its own C library headers and libraries. SteamOS needs it: it has a compiler, but leaves out the C
library's headers (`features.h: No such file or directory`), and its system folders are read-only.
The download is about 160 MB. The installer checks its SHA-256 and unpacks it, about 390 MB, into
`toolchain/`, with the system's `curl` and `tar`. It has symbolic links, which a drive formatted
exFAT or FAT can't hold: when the package is on one, the compiler goes in
`~/.local/share/OpenGP/toolchain/` (`$XDG_DATA_HOME/OpenGP/toolchain/`) instead, where every
OpenGP package finds it. The games it builds carry their own C++ runtime
and need glibc 2.36 or later, so on older systems the installer asks for a compiler instead.

**macOS.** The installer uses Apple's Clang from the Xcode Command Line Tools, which
`xcode-select --install` installs. The package needs Apple Silicon and macOS 13 or later.

CI builds the runtime in each package with the flags the installer uses. On Windows and macOS it
uses the same compiler too. On Linux it uses GCC 12, the oldest compiler the installer accepts, so
the runtime links with any compiler the installer finds.

### Opening the package on Windows the first time

The package isn't signed, because signing costs money every year. Windows may warn that it
"protected your PC" the first time you open `OpenGP.exe`. Choose **More info**, then **Run anyway**.
To avoid the warning, right-click the zip before unpacking it, choose **Properties**, tick
**Unblock** and press OK.

### Opening the package on macOS the first time

Apple has not signed the package, because signing needs a paid Apple developer account. macOS
refuses to open the downloaded `OpenGP.app` until you allow it once:

- **macOS 15 and later**: open OpenGP once and close the warning. Then, in **System Settings >
  Privacy & Security**, choose **Open Anyway** next to the message about OpenGP, and confirm.
- **macOS 13 and 14**: right-click OpenGP in Finder and choose **Open**.
- **Either**: run `xattr -dr com.apple.quarantine <package folder>` in Terminal before opening it.

If OpenGP then says that macOS is running it from a temporary copy, move the whole package folder
in Finder (to your Documents folder, for example) and open OpenGP from there. The games OpenGP
builds on your Mac open normally.

## What is in it

```
OpenGP[.exe]            the launcher, which players open (OpenGP.app on macOS, with its Qt inside)
qt/, qt.conf            the Qt the launcher uses, on Windows and Linux. On Windows, Qt's DLLs are
                        next to OpenGP.exe, with Microsoft's Visual C++ runtime and Direct3D shader
                        compilers (d3dcompiler_47.dll, dxcompiler.dll and dxil.dll)
opengp-cli[.exe]        the installer, for the command line
sdk/package.toml        the version, the pinned compiler, compile and link settings
sdk/include/            the runtime's headers
sdk/lib/                the runtime as static libraries, with SDL3 and Dear ImGui
sdk/games/<game>/       game.toml, recomp.toml, config/symbols.txt, patches.cpp, status.cpp
sdk/games/common/       the games' main() and the code they share
ISO/                    for your images
licenses/               the licences of the third-party code in the package
docs/, README.md, LICENSE, CHANGELOG.md, THIRD-PARTY-NOTICES.md
```

After installing, the folder also holds the games, `opengp-<game>[.exe]`, and `user/`. On Windows,
and on Linux systems that can't build with their own compiler, it holds `toolchain/` too.

The Linux package has no symbolic links, so that it unpacks onto any drive. Qt's deployment names
each library by its full version and links the name the loader looks for to it
(`libQt6Core.so.6 -> libQt6Core.so.6.10.3`). The package workflow replaces those links with the
files, under the names the loader looks for, with `tools/flatten_symlinks.py`.

## Building the package

A package is a CMake install of a build configured with `OPENGP_PACKAGE=ON`. `cmake/package.cmake`
lays it out. The package workflow in `.github/workflows/package.yml` builds all three packages,
runs the tests, and checks each package with `tools/package_probe.py`. The probe builds the test
suite's recompiled fixture the way the installer builds a game.

The workflow then builds the launcher,
[opengp-launcher](https://github.com/OpenGP-dev/opengp-launcher) at `LAUNCHER_REF`, against the
same checkout of OpenGP and with the Qt that `QT_VERSION` names. It runs the launcher's tests,
installs it into the package, and opens the installed launcher once (`--version` and
`--smoke-test`). For a version tag, the workflow attaches the packages to the release. It runs for
every version tag, on main and pull requests when a CMake file, the installer or the probe changes,
and by hand (Actions > Package > Run workflow, or `gh workflow run package.yml --ref <branch>`):
run it on the release commit before tagging, since other changes can break a package too.

While the launcher's repository is private, the workflow needs the repository secret
`LAUNCHER_TOKEN` to check it out, because its own token can't read another private repository. It
is a fine-grained personal access token whose only access is read-only Contents on
OpenGP-dev/opengp-launcher. Save it twice, both times as `LAUNCHER_TOKEN`: as an Actions secret
(Settings > Secrets and variables > Actions) and as a Dependabot secret (Settings > Secrets and
variables > Dependabot), as Dependabot's pull requests get only Dependabot secrets. When the token
expires, replace both. Once the repository is public, nothing needs setting: without the token the
workflow uses its own, as in pull requests from forks.

**Windows.** Unpack the llvm-mingw release that `cmake/package.cmake` pins, then run:

```sh
export OPENGP_LLVM_MINGW=/path/to/llvm-mingw-20260922-ucrt-x86_64   # PowerShell: $env:OPENGP_LLVM_MINGW = ...
cmake --preset package-windows
cmake --build --preset package-windows
cmake --install build/package-windows        # -> out/OpenGP-windows-x64
```

**macOS.** On Apple Silicon, with Apple's Clang:

```sh
cmake --preset package-macos
cmake --build --preset package-macos
cmake --install build/package-macos          # -> out/OpenGP-macos-arm64
```

**Linux.** Build with GCC 12 on the oldest distribution the package supports. The installer links
the games against the player's system libraries, so the runtime must not need newer ones. Set `CC`
and `CXX` for the whole build, the launcher's below included.

```sh
export CC=gcc-12 CXX=g++-12
cmake --preset package-linux
cmake --build --preset package-linux
cmake --install build/package-linux          # -> out/OpenGP-linux-x64
```

Then build the launcher against the same checkout, and install it into the package folder, as the
launcher's README says under Building. The folder must be given as a full path: Qt's deployment
fails on a relative one. On Linux, do that with `CC` and `CXX` still set to GCC 12: the launcher
builds OpenGP's libraries too. On Windows, do it in OpenGP's dev shell (`tools/devshell.ps1`) with
the MSVC build of Qt, and add `-DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl`:

```sh
cmake -S <launcher> -B build/launcher -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH=<Qt>/6.10.3/<kit> -DOPENGP_SOURCE_DIR=$PWD -DLAUNCHER_DEV_HOME= -DLAUNCHER_NEWS_URL=
cmake --build build/launcher
cmake --install build/launcher --prefix $PWD/out/OpenGP-linux-x64     # or -windows-x64, -macos-arm64
python tools/flatten_symlinks.py out/OpenGP-linux-x64                  # Linux only
```

To try a package build, open its launcher, for example `out/OpenGP-windows-x64/OpenGP.exe`, or run
its installer, `opengp-cli`, with an image.

Some settings must change together:
- CI builds the runtime with the llvm-mingw release that `cmake/package.cmake` pins, and the
  Windows installer downloads that same release. Change its version and SHA-256 together.
- The Linux toolchain that `cmake/package.cmake` pins (`OPENGP_LINUX_TOOLCHAIN_*`): change its
  name and SHA-256 together, and the `glibc` its programs need with them. The package workflow
  builds the probe with it, and `tools/package_probe.py --toolchain` fails if the probe needs a
  newer glibc than `package.toml` says.
- `cxx_flags` in `cmake/package.cmake` must match the flags the generated code needs, which
  `opengp_guest_flags` in `CMakeLists.txt` sets.
- The games' hand-written sources are listed once, in `cmake/game_sources.cmake`. The source build
  compiles that list, and the package writes it into `package.toml` for the installer.
- The link libraries in `cmake/package.cmake` must cover what the runtime and SDL3 need. The
  probe fails if one is missing.
- `LAUNCHER_REF` in the workflow names the launcher release for this OpenGP release. It is built
  against this OpenGP, whatever its own `external/OpenGP` submodule points to.
- `QT_VERSION` in the workflow is the Qt the packages carry. When it changes, make
  `thirdparty/qt/third-party.txt` again with `tools/qt_notices.py` from that Qt's source, and
  change the version in `THIRD-PARTY-NOTICES.md`.

## Releasing

1. Set the new version in `project(OpenGP VERSION ...)` in `CMakeLists.txt`. Every release needs a
   new one: the installer rebuilds the games only when the version changes.
2. In `CHANGELOG.md`, give the `## Unreleased` heading the version and the date, with a short
   summary under it.
3. Set `LAUNCHER_REF` in `.github/workflows/package.yml` to the tag the launcher release for it
   will have, such as `v1.0.0`.
4. Run the package workflow by hand on the release commit (Actions > Package > Run workflow, or
   `gh workflow run package.yml --ref <branch>`), and check that all three packages build. Until
   the launcher's tag exists, give its release branch as `launcher_ref`
   (`-f launcher_ref=<branch>`).
5. Release the launcher: merge its release branch into its `main`, tag the merge as `LAUNCHER_REF`
   says, and push the tag. The packages are built from that tag. Its GitHub release is made in
   step 8, once there are packages to put on it.
6. Merge the release branch into `main` with `git merge --no-ff`.
7. Tag the merge `v<version>`, the same version as in `CMakeLists.txt`, and push the tag. The
   workflow builds the packages again and attaches them to a draft release; it fails if the tag
   and the version differ. Check the draft, then publish it.
8. Put the release on the launcher. The launcher updates itself and OpenGP from the latest release
   of [opengp-launcher](https://github.com/OpenGP-dev/opengp-launcher), whose tag is the launcher's
   version (`LAUNCHER_REF`) and whose files are OpenGP's packages. Until this release's packages
   are on it, the launcher does not offer the new version.
   - If step 5 made a new launcher tag, it has no release yet. Create it with this release's
     packages, name and notes:

     ```sh
     gh release download v<version> --repo OpenGP-dev/OpenGP --dir out/release \
       --pattern 'OpenGP-*' --pattern SHA256SUMS
     gh release view v<version> --repo OpenGP-dev/OpenGP --json body --jq .body \
       > out/release/notes.md
     gh release create <LAUNCHER_REF> --repo OpenGP-dev/opengp-launcher --verify-tag --latest \
       --title "OpenGP <version>" --notes-file out/release/notes.md \
       out/release/OpenGP-* out/release/SHA256SUMS
     ```

     `gh` uploads the files before it publishes the release, so the launcher's latest release is
     never without packages. Don't create it in step 5: it would be the latest release, with
     nothing on it. Then check it with
     `python tools/copy_release_to_launcher.py v<version> --dry-run`.
   - If the launcher's version didn't change, run
     `python tools/copy_release_to_launcher.py v<version>`. It replaces the launcher release's
     packages, name and notes with this release's, and keeps its tag. The script needs that
     release to exist and be published.

An internal release is tagged like any other, but its draft release is left unpublished, or
deleted.

## Beta builds

The `beta` branch is `main` plus fixes that need someone else's hardware to check, such as a
particular wheel, graphics card or CPU. `BETA.md`, which is only on that branch, lists them and
is the notes of each beta build.

- **Adding a fix:** make it on its own branch from `main`, as any other. Merge that branch into
  `beta`, and add a line to `BETA.md` with its issue and what to test.
- **When a tester confirms it:** open a pull request from the fix's own branch into `main`, and
  take its line out of `BETA.md`. If it doesn't work, fix it on its branch and merge that again,
  or revert the merge on `beta`.
- **Never merge `beta` into `main`:** that would bring every unconfirmed fix with it. Merge `main`
  into `beta` after each release, and when a fix needs it.

To make a build for testers:

1. On `beta`, set the version in `CMakeLists.txt` to the last release's with a fourth number,
   counting up from 1: `1.1.2.1`, then `1.1.2.2`. The installer rebuilds the games only when the
   version changes, and the number shows in reports which build a tester has.
2. Tag that commit `v<version>` and push the tag. The workflow makes a draft pre-release with the
   packages. Check it, then publish it, leaving **Set as a pre-release** ticked.
3. Tell testers in the issue. With **Beta builds** on in their launcher (**Settings > Launcher**),
   it offers them the build and installs it in place of their OpenGP. 1.1.2's launcher doesn't have
   the setting: with that one or an older one, give them the release's link, to unpack into a new
   folder, so their own OpenGP and its saves stay as they are.

`LAUNCHER_REF` in `package.yml` on `beta` must name a launcher that has the **Beta builds** setting:
the first release after 1.1.2, or later. A beta brings its own launcher, and one without the
setting (1.1.2's) only compares versions of three numbers, so it would offer neither the next beta
nor the next normal release, and testers would be stuck on the build. Until `LAUNCHER_REF` is such
a launcher, make no beta for testers to install over their OpenGP.

Leave step 8 of [Releasing](#releasing) out: the launcher finds normal releases in its own
repository and betas in this one's pre-releases, and offers a beta only to players who have the
setting on. The newest version wins, so testers get the next normal release when it is out, and
turning the setting off on a beta offers the latest normal release.
