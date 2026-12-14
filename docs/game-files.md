# Game files

OpenGP never contains anything from the games. You supply your own images; everything derived from
them stays on your machine.

## Supported releases

| Game | ID | Release | `main.dol` SHA-1 |
|------|----|---------|------------------|
| Mario Kart Arcade GP (USA) | `GGPE01` | MKA3B8, built 2006-02-08 | `0e84df7cac27eab7d6dbb1892933ae3bf762f742` |
| Mario Kart Arcade GP 2 (USA) | `GGPE02` | MK2100-4-NA-MPR0-A36, built 2007-02-06 | `2969c177219dda71ad36b41575bede7ad4637f96` |

OpenGP is built around these releases' executables: each address it patches and each function it
knows by name is one of theirs, so other releases (an earlier or later revision of the same game)
aren't supported yet. An image of another release is refused with the release its `main.dol`
names, the day it was built and its SHA-1, whatever its header says.

## Preparing an image

OpenGP reads plain disc images, `.iso` or `.gcm`, the kind Dolphin runs, and CHDs made from them.

- A CHD (MAME's compressed format) made from the `.iso` with `chdman createdvd` is read as it is,
  and takes about half the space (GP 1's 336 MiB image is 191 MiB as a CHD; GP 2's 480 MiB is 330
  MiB). Any of chdman's compressions work. As the game starts, OpenGP loads the image into memory
  in the background, as it does a plain one, and decompresses it on the way: about 10 seconds of
  one CPU core with chdman's usual compression, about 1 second for a CHD made with
  `chdman createdvd -c zstd` (a little bigger). The game doesn't wait for it. A CHD made with `chdman createcd`
  lays out a CD's sectors and isn't read, nor is one that needs a parent CHD: OpenGP says so. To
  get the `.iso` back, `chdman extractdvd -i game.chd -o game.iso`.
- Another compressed image (`.rvz`, `.gcz`, `.wia`, `.ciso`) must be converted first: in Dolphin,
  right-click the game, choose **Convert File** and pick the ISO format.
- Raw NAND dumps must be converted first with
  [triforce-nand-iso-extract](https://github.com/FIX94/triforce-nand-iso-extract).
- [triforce-header-patcher](https://github.com/FIX94/triforce-header-patcher) checks images and
  fixes known bad headers.
- Some converted dumps have a placeholder header (ID `RELSAB`, "Sample Game Name"). OpenGP
  recognises them by their `main.dol` and treats them as the right game, so they need no fixing.

In an installer package, OpenGP builds the games from your images: add them in OpenGP, or put them
in the package's `ISO` folder (see [packaging.md](packaging.md)). The rest of this page is for
source builds.

## Setting up a source build

1. Put your images (`.iso`, `.gcm` or `.chd`) in `ISO/` or `private/` at the repository root.
   Both folders are gitignored.
2. Run:
   ```sh
   python tools/setup.py
   ```
   This extracts each game's executable to `orig/<ID>/sys/main.dol` (gitignored) and checks it
   against the table above; an executable of another revision is reported and not written. Then it
   downloads the pinned [decomp-toolkit](https://github.com/encounter/decomp-toolkit) into
   `build/tools/` and checks its SHA-256, for regenerating the symbol lists. `--no-dtk` skips the
   download, and the games build without it.
3. Configure and build as usual (see [building.md](building.md)). CMake builds each game whose
   `main.dol` is present and has the expected hash, and skips the others.
4. Run the game (`opengp-mkgp2` or `opengp-mkgp1`). It finds the image in `ISO/` or `private/` (or
   takes `--iso`), and runs only if the image holds the same `main.dol` the build was made from; any
   other image (a different game, region or revision) is refused with its hash.

## What gets committed

Only files that describe the game without containing it:
- `games/<game>/config/`: the decomp-toolkit config, plus `symbols.txt` / `splits.txt` with
  addresses and names.
- `games/<game>/recomp.toml`: recompiler settings, patches and hooks.
- Hand-written C++ (patches, HLE).

The recompiled C++ is generated at build time under `build/`, because it is derived from the game.

## Regenerating the symbol list

Each game's `games/<game>/config/symbols.txt` comes from decomp-toolkit's analysis (`mkgp1` is
`GGPE01`, `mkgp2` is `GGPE02`). To refresh it, run from the repository root:

```sh
build/tools/dtk dol split games/mkgp2/config/config.yml build/GGPE02
```

The same command also writes disassembly to `build/GGPE02/asm/`, which is useful for reading the
game's code.

To name more SDK functions from Dolphin's signature database (`totaldb.dsy`, downloaded
automatically):

```sh
python tools/sigmatch.py orig/GGPE02/sys/main.dol games/mkgp2/config/symbols.txt           # report
python tools/sigmatch.py orig/GGPE02/sys/main.dol games/mkgp2/config/symbols.txt --apply   # rename
```

It only renames generated `fn_XXXXXXXX` names, and only when the match is unambiguous. A few SDK
functions the runtime replaces are named by hand afterwards (see [triforce.md](triforce.md)):
`OSSetSaveRegion`, `OSGetSaveRegion`, `OSGetSavedRegion`, and `OSGetExecParams` (decomp-toolkit
calls it `__OSGetExecParams`).

The game's own functions and globals are named from
[mkgp2-decomp](https://github.com/naari3/mkgp2-decomp) (CC0), a matching decompilation of the
Japanese release of GP 2 (`GNLJ82`), complete since December 2026: all of its code compiles to
the original's. Its code and data are the same as `GGPE02`'s apart from a few
functions and objects of other sizes, so `tools/decompnames.py` lines up the two symbol lists by
the sizes of their functions and, section by section, of their objects, and takes the decomp's
names. Where the decomp has split an object to name a field of it (`g_DebugPrintfEnable` in the
settings block), the same object here is split the same way. With a clone of the decomp in
`gp2decomp/` (gitignored):

```sh
python tools/decompnames.py gp2decomp/mkgp2-decomp/config/GNLJ82/symbols.txt games/mkgp2/config/symbols.txt --rename-differing --apply
```

GP has no decomp. `tools/crossmatch.py --apply` gives it GP 2's names for the functions whose
code is the same in both games, and for the globals those functions use at the same places in
their code:

```sh
python tools/crossmatch.py orig/GGPE02/sys/main.dol games/mkgp2/config/symbols.txt \
                           orig/GGPE01/sys/main.dol games/mkgp1/config/symbols.txt --apply --rename-differing
```

`tools/alignmatch.py` names more of GP's functions by where they are: both games keep most of
their code in the same order, so between two functions with the same name in both, the ones
left are paired in order, and a pair is kept only if its code, or its size, calls, callers and
named data, agree. A function of a few instructions (a getter) needs its data to agree, or to be
the only one left between the two. `--check` measures it on the names the games share, hiding
some and taking away the GP 2 function of others:

```sh
python tools/alignmatch.py orig/GGPE02/sys/main.dol games/mkgp2/config/symbols.txt \
                           orig/GGPE01/sys/main.dol games/mkgp1/config/symbols.txt --apply
```

They only rename generated names (`fn_XXXXXXXX`, `dtor_XXXXXXXX`, `lbl_XXXXXXXX`), and keep
names that are already taken; run them again as the decomp names more. With
`--rename-differing`, the first two also give functions and objects that already have other
names the decomp's (or GP 2's), which picks up the decomp's own renames and corrects signature
matches (its code is matched against the original). `decompnames.py` renames an object only
where it is the decomp's size: one that is half of the decomp's 8-byte time keeps its own name.
Names hand-written code uses are kept: overrides (`PPC_FUNC(AmCoin_Init)`, or a macro that makes
one, such as `MENU_SCREEN_UPDATE`), calls (`AllocArray(ctx, base)`), `recomp.toml` hooks and
addresses (`addr::g_backupData`, from the generated `ppc_addresses.h`). Where two functions swap
names (`GetBaseSpeedMin` and `GetBaseSpeedMax`), each takes the other's.

A class's methods have the names the decomp's compiler gives them (`Update__11clFlowEntryFv` is
`clFlowEntry::Update()`). The recompiler makes a C++ name of one by adding its address
(`Update_11clFlowEntryFv_801B9D90`), so hand-written code that overrides or calls one keeps a
plain name for it instead (`clFlowClass_Update`), and a call site inside one stays a number.

Where one release has merged or split objects the other has not (an 8-byte time in two 4-byte
halves), pairing objects by size can slip, so `decompnames.py` keeps a pair of objects only if
its two addresses are as far apart as the releases are around it (the distance in the runs of
at least 8 pairs of the same sizes before or after it), and pairs objects left over by that
distance. Addresses inside the decomp's names (`CGameCoin_8012BF5C_rodata_80317060`) are the
Japanese release's and become this release's; a name with one that is no symbol's here is
skipped, and so are the decomp's placeholder names for unnamed data (`rodata_803175A0_...`,
`pad_...`). `DECOMP_FIXES` in the script corrects the decomp where it is wrong.

Renaming objects does not change the generated code. Splitting one does: the recompiler bounds jump tables by their
objects' sizes, so rebuild and play after a split. The decomp's names are its authors'
reading of the code, so they are a guide rather than a fact.

## Working with Claude Code

Cloud sessions (claude.ai/code) start from a fresh clone of the GitHub repository, so they cannot
see your images. Do game-specific work in a local session, in a clone that has `ISO/` or
`private/`. A cloud session can be pulled down with `claude --teleport <session-id>`.
