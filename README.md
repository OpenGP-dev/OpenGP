# OpenGP

<a href="https://recomplauncher.com/game/opengp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

OpenGP is a native PC port of **Mario Kart Arcade GP** and **Mario Kart Arcade GP 2**, for
Windows, Linux and macOS.

It runs the arcade games as a normal PC program, with higher resolutions, widescreen and
remappable controls. It works with keyboards, gamepads and wheels.

## Playing

You need your own disc image of each game. OpenGP doesn't include any game files.

1. Download OpenGP from [RecompLauncher](https://recomplauncher.com/game/opengp) or from the
   [releases](https://github.com/OpenGP-dev/OpenGP/releases).
2. Open the launcher and add your disc images.
3. OpenGP builds the games on your PC. Then hit play.

RecompLauncher can install, update and start GP 2. GP 1 is played from OpenGP's own launcher,
in the same folder.

More help: [docs/playing.md](docs/playing.md) and [docs/game-files.md](docs/game-files.md).

## Made with AI

OpenGP is developed with AI. Most of the code is written by Claude through
[Claude Code](https://claude.com/claude-code), and those commits end with a
`Co-Authored-By: Claude` line. Everything is tested on Windows, Linux and macOS on every push.

**TLDR, i check through most commits before committing. i use Claude/T3 to commit. so some human commits made by me are also co-authored by Claude.** 

## For developers

OpenGP is a static recompilation, like [Zelda64Recomp](https://github.com/Zelda64Recomp/Zelda64Recomp)
and [UnleashedRecomp](https://github.com/hedge-dev/UnleashedRecomp): the game's code is turned
into C++ and built into a native program.

- [docs/building.md](docs/building.md): how to build it
- [docs/architecture.md](docs/architecture.md): how it works
- [docs/triforce.md](docs/triforce.md): notes on the arcade hardware
- [CONTRIBUTING.md](CONTRIBUTING.md): how to help

## Legal

This repository contains **no game code, data or assets**, and none may ever be added. That
includes the recompiler's output, because it is made from the game.

Mario Kart and Mario Card are trademarks of Nintendo and Namco; Pac-Man and Tamagotchi are
trademarks of Bandai Namco; other names belong to their owners. This project is not affiliated
with or endorsed by Nintendo, Bandai Namco or Sega.

OpenGP is Copyright (C) 2026 the OpenGP contributors and is licensed under the
**GPL-3.0-or-later** (see [LICENSE](LICENSE)). Parts of it are ported from the
[Dolphin emulator](https://github.com/dolphin-emu/dolphin) (GPL-2.0-or-later) and are marked as
such in the source. Third-party code keeps its own licence: see
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## Thanks

- **[Dolphin](https://github.com/dolphin-emu/dolphin)**: the reference for the GameCube and
  Triforce hardware.
- **[mkgp2-decomp](https://github.com/naari3/mkgp2-decomp)** and
  **[mkgp2-patch](https://github.com/naari3/mkgp2-patch)** by naari3: names and notes for the
  games' code.
- **[Skip-checks patch](https://github.com/coremaven/Mario-Kart-Arcade-GP-2---Skip-Checks-Patch)**
  by coremaven: where GP 2's hardware checks are.
- **[decomp-toolkit](https://github.com/encounter/decomp-toolkit)**: GameCube binary analysis.
- **N64Recomp / Zelda64Recomp** and **XenonRecomp / UnleashedRecomp**: the overall design.
