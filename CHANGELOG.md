## 1.1.2 (13/12/2026)

Signing in is safer: the result only ever goes back to the OpenGP that started it. Games started from Steam on Linux no longer build again each time, and both games use the names from GP 2's finished decompilation.

- Signing in to the Internet Ranking: once you approve in Discord, the browser comes back to OpenGP itself, on `127.0.0.1` (a page says you can close the tab), and OpenGP no longer asks the server for the result every two seconds. A sign-in link someone else started can't sign them in as you any more: the result only ever goes to the OpenGP that started the sign-in
- Linux: started from Steam, the launcher no longer says the games were built by another version of OpenGP, which made building one start over each time it finished ([#60](https://github.com/OpenGP-dev/OpenGP/issues/60))
- Updated the game's names from [mkgp2-decomp](https://github.com/naari3/mkgp2-decomp) (CC0), the GP 2 decompilation, which has reached 100%: all of the game's code now builds from its source exactly as the original. Thank you to naari3 and everyone who worked on it! GP 2 now has 7,499 of its 7,612 functions and 6,654 of its data objects named (up from 4,296 and 5,794). A class's methods have the names its compiler gives them, such as `Update__11clFlowEntryFv` for `clFlowEntry::Update()`, and hang reports and status backtraces show those
- GP 1 picks up GP 2's new names wherever the two games share code: 2,520 functions and 1,464 data objects (up from 1,560 and 1,269)
- 181 GP 2 functions and 1,159 data objects named earlier, by signature matching or by older decomp names, now use the decomp's current names: `GetBaseSpeedMin` and `GetBaseSpeedMax` were the wrong way round, `dBodyGetMass` is `clMnCardInfo_CopyName`, and most of the data named by the part of the game it belongs to now says what it is (`StrPcb_rodata_802E9228` is `g_strPcbIntensityScales`, and vtables are named after their class). GP 1 gets the same corrections for the 43 functions and 304 data objects it shares
- 11 GP 2 data objects are split into their named parts, as the decomp has them. None of them is a jump table, so the recompiled code of both games is the same as 1.1.1's apart from the names
- OpenGP's own hooks into the games use the decomp's names where it has a plain one: `AmCoin_Init`, `Frustum_Build`, `TaPassword_Build`, `PlayerProgress_MarkCourseVisited`, `clFlowCard_Update` and `AllocArray`
- The notes no longer say GP 2 may use the ODE physics library: the one function that matched ODE's signature is the game's own
- `tools/decompnames.py` and `tools/crossmatch.py`: `--rename-differing` renames data objects too (`decompnames.py` only where they are the decomp's size, so the halves of an 8-byte time keep their names), and two functions that swap names each take the other's, without an address added
- The naming tools leave alone functions that hand-written code overrides through a macro (`MENU_SCREEN_UPDATE`) or calls directly, as renaming them breaks the game's build
- The recompiler writes `ppc_addresses.h`, with the address of every function and named data object, and both games' patches use it instead of numbers (`addr::g_backupData`). GP 1 gives six more of its data objects GP 2's names for this
- GP 1's Time Attack functions have GP 2's names: `TaMode_Init`, `TaMode_FrameUpdate`, `TaPassword_Build` and the nine others its ghosts and Ranking Password use
- GP 1's memory allocator has GP 2's name, `Alloc`, in hang reports and backtraces
- The four data objects OpenGP's hooks use that were named with their address have plain names in both games: `g_amCoinState`, `g_bootPcbCheckTimer`, `g_tolowerTable` and `g_taGhostFrameCount`

## 1.1.1 (12/12/2026)

GP 1's Time Attack gets ghosts and the Internet Ranking, like GP 2's did in 1.1.0. OpenGP also runs on SteamOS, reads CHD disc images, and lets a 900-degree wheel steer like a cabinet's.

- GP 1: Time Attack ghosts. Staff ghosts race at 50cc once you beat a course's target time with a Mario Card, and your best 50cc run on each course is kept to race with **Your best**
- GP 1: the Internet Ranking. The Ranking Password on your Mario Card after a Time Attack run is now sent to GP 1's boards ([#46](https://github.com/OpenGP-dev/OpenGP/issues/46))
- The launcher's **Rankings** tab and the website's Rankings page show GP 1's boards too, at 50cc and 150cc, without a kart column ([opengp-launcher#4](https://github.com/OpenGP-dev/opengp-launcher/pull/4))
- On SteamOS and other Linux systems that can't build the games, OpenGP now downloads its own compiler once (about 160 MB) instead of stopping with an error ([#26](https://github.com/OpenGP-dev/OpenGP/issues/26))
- Linux: OpenGP now works from an exFAT or FAT drive, such as a Steam Deck's microSD card
- CHD images: add a CHD made with `chdman createdvd` in the launcher, put it in the `ISO` folder or give it to `opengp-cli`. CHDs made with `chdman createcd` are refused ([#8](https://github.com/OpenGP-dev/OpenGP/issues/8))
- Steering wheels: the new **Steering range** setting in Controls lets a 900-degree wheel steer like an arcade cabinet's. **Wheel rotation** shows how far your wheel turns ([#52](https://github.com/OpenGP-dev/OpenGP/issues/52))
- A disc image of an unsupported release is now refused with the release's name ([#48](https://github.com/OpenGP-dev/OpenGP/issues/48))
- Discord Rich Presence now shows GP 1's 150cc class correctly instead of 100cc
- Settings sliders no longer change a value from the settings file until you move them

## 1.1.0 (06/12/2026)

GP 2's Time Attack gets ghosts and Internet Ranking. OpenGP also gets a new DX12 Backend, Plus a plethora of external controller fixes and cleanup.

- GP 2: Internet Ranking. Sign in with Discord in the menu's Game tab or the launcher's Settings, and the password the game shows after each Time Attack run with a Mario Card is sent to the server.
- GP 2: Time Attack ghosts. OpenGP records your 150cc runs and keeps your best on each course. Choose to race against Namco's staff ghost, your best, or no ghost.
- The launcher has a **Rankings** tab on GP 2's page, with each course's board
- The menu and the launcher's Settings now have the same pages in the same order with updated descriptions
- Restoring the default controls now asks for a confirmation
- Windows: OpenGP now runs on PCs without Vulkan, using Direct3D 12 instead.
- When the game can't draw at start-up, the message now says what each graphics API reported and what your system needs: Vulkan or Direct3D 12 on Windows, Metal on macOS, Vulkan on Linux
- Fixed pedals that only reached half their travel, or read as half pressed in the menus.
- A control you bind now works only on the controller you bound it on
- Controls shows the current controller's name.
- Force feedback that stops partway through a race (seen on a Logitech G29) is fixed
- The games no longer ask to clean the card reader ("Please clean the card R/W").
- With **Frame pacing** on, the Performance overlay (F7) no longer counts dropped frames that didn't happen

## 1.0.6 (17/11/2026)

OpenGP can now be installed and played from [RecompLauncher](https://recomplauncher.com/game/opengp): pick your GP 2 disc image there, and it builds the game and starts it, with OpenGP's settings on the game's page. No gameplay changes.

- The package carries a `recomplauncher.json`. RecompLauncher asks for your Mario Kart Arcade GP 2 disc image (GGPE02), builds the game from it, and starts it with Play. Each new version of OpenGP builds the game again there. GP 1 is built and played from OpenGP's own launcher, as before
- OpenGP's settings show on the game's page in RecompLauncher: window, window size, aspect ratio, resolution, V-Sync, even frame pacing, volume, free play, brake goes back, pausing, camera, Discord status and linked cabinets. RecompLauncher's save backups pick up your Mario Cards, the game's records, settings and controls
- `opengp-cli --only ID` builds just that game; an image of the other game is refused, with a message naming it. `opengp-cli --prepare` prints its progress as `progress <0..1> <text>` lines for other launchers, and doesn't wait for a key at the end
- The README has a "Get it on RecompLauncher" badge

## 1.0.5 (17/11/2026)

This release pulls in the latest changes from [mkgp2-decomp](https://github.com/naari3/mkgp2-decomp), the GP 2 decompilation. Thank you to naari3 and everyone working on it! Thousands more of the games' functions and data now have names, which makes hang reports easier to read and the code easier to work on. No gameplay changes.

- Updated the game's names from the latest [mkgp2-decomp](https://github.com/naari3/mkgp2-decomp) (CC0): GP 2 now has 4,296 of its 7,612 functions and 5,794 of its data objects named (up from 3,427 and 488). Most of the new data names say which part of the game the data belongs to rather than what it is. Hang reports and status backtraces show the new names
- GP 1 picks up GP 2's new names wherever the two games share code: 1,560 functions and 1,269 data objects (up from 1,021 and 77)
- 34 GP 2 functions named earlier by signature matching or by older decomp names now use the decomp's names, which are checked against the game's code (for example `GX_SetNumTevStages` is now `GXSetNumTexGens` and `dGeomDisable` is now `sndConvertMs`). GP 1 gets the same corrections for the 27 of these functions it shares
- 48 GP 2 data objects are split into their named parts, as the decomp has them. This changes the recompiled code slightly (the recompiler bounds jump tables by object size); both games have been rebuilt and played through a race
- `tools/decompnames.py`: data is paired only where its address agrees with the distance between the two releases there, which stops names landing on the wrong object where the releases lay data out differently. Addresses inside the decomp's names are converted to the US release's (names that can't be converted are skipped), the decomp's placeholder names for unnamed data are skipped, and a list of fixes corrects names the decomp has wrong (`GXGetCPUFifo`)
- `tools/decompnames.py` and `tools/crossmatch.py`: the new `--rename-differing` option replaces existing function names with the decomp's or GP 2's (names used by OpenGP's own code are kept)
- `tools/crossmatch.py` no longer renames a label that shares its address with a function instead of the function, and converts addresses inside names

## 1.0.4 (12/11/2026)

- GP 2: the brake goes back through this play's menu screens to change a class, character, kart, cup, course or round. **Brake goes back** is on by default in the Game tab and can be turned off.
- Going back skips the photo screen and stops working once the gas confirms a choice on the current screen. Menu history resets when a race starts. This feature is disabled in linked play and does not apply to GP 1.

- Added a live Performance page and an optional overlay (F7, rebindable in Controls): frame times, drops, hitches, computer CPU usage, GPU textures, sound queue and scene information. No profile recording or stack sampling is included.

### Known issues

- Graphics fixes remain outstanding: reported Yoshi Park 2 Trick House flicker, widescreen HUD/banner and screen-effect distortions, and the macOS GP 2 rainbow fade. Solid-white highlights still need confirmation against the existing texture fix.
- Brake-back is GP 2 only and disabled in linked play. Return to title and Restart race are not included.

## 1.0.3 (7/11/2026)

- Fixed the periodic freezes in linked races: the cabinets now keep in step (a cabinet runs a fraction of a percent faster or slower to follow the one that leads the race), and one that falls a frame behind catches up without freezing the race

## 1.0.2

- The command-line installer is now called `opengp-cli`, so it is no longer mistaken for the way to install OpenGP 
- The menu no longer shows your full folder path: an **Open folder** button opens the card or controls folder instead
- Plainer names and help text in the menu's settings, These now match the settings text from the launcher
- Aspect ratio and resolution choices now name their sizes (16:9, 1080p, 4K and so on)
- Gamepads without a Guide button (or where Steam takes it) open the menu with **Back** and **Start** held together
- Key bindings now show the correct key labels on non-US keyboards
- Fixed the default window size on high-DPI displays
- Removed debug spam from the console (use `--verbose` to restore pre 1.0.2 behaviour)
- Added a first-run hint for inserting a coin and opening the menu
- Improved wheel and pedal precision
- Fixed pedals reading as half-pressed until they were first moved
- Fixed pedals binding to the wrong axis half when bound before they were first moved
- The webcam no longer switches on at start-up: the game's camera check gets a picture without it
- Fixed the first photo coming out darker than intended
- Fixed audio drifting out of sync after changing the audio device
- Fixed occasional audio stutter
- Fixed a small periodic stutter on 60 and 120 Hz displays

### Known issues

- Races need most of a CPU core: a PC busy with something else (another game) can drop below
  60 fps.
- Linked races can still freeze for a moment now and then; this is being fixed for 1.0.3.
- 1.0.2 cabinets link with 1.0.1 ones, but not with 1.0.0, run 1.0.1 or newer on every cabinet.

## 1.0.1 (2/11/2026)

- A new in-game menu in the OpenGP launcher's look: a pause card, with the settings in a dialog
- GP 1: fixed objects popping in at the sides of the screen in widescreen
- Fewer dropped frames on Windows: the game's timed events now arrive on time
- Less GPU work at high internal resolutions, for the same picture
- Fixed the picture staying blank or white after the GPU briefly ran out of memory
- Fixed a possible freeze in effects that read the picture back
- Fixed crashes and freezes caused by damaged disc images or bad game data
- Linked play: less lag between computers, and cabinets are harder to disrupt by mistake
- Linked cabinets only connect over the local network (virtual LANs such as Radmin VPN and Hamachi still work)
- Fixed a brief freeze when a link connection was refused
- Linked cabinets on mismatched versions now tell you why they can't connect
- Fixed steering stuck at full lock when extra USB devices (pedals, handbrakes) were connected
- Fixed inputs a device doesn't have reading as half-pressed
- Steering wheels get fewer force-feedback updates: only forces that change are sent
- Fixed menu keys carrying over into the game
- Fixed a bug where binding certain keys broke the controls file
- Menu sliders now stay within their range
- "Restore defaults" now asks for confirmation
- Fixed Mario Card progress being lost when saving failed, and the game now tells you
- Fixed card and settings saves failing on Windows with OneDrive or antivirus running
- A bad value in the settings file no longer resets everything
- Settings and controls are now saved when you close the menu
- A second copy of a game can no longer share a user folder with one that is running
- Fixed the second-cabinet command not finding the game
- Fixed the game not finding its image when launched from another folder
- Fixed crashes and install failures when the folder path contains accented or non-Latin characters
- Fixed the game ignoring or crashing on ISO files with non-ASCII names
- Start-up errors are now shown in a message box
- Crashes now write a crash report (on Windows, the game tells you where it is)
- Linux: fixed the webcam staying on after a game restart
- Linux: the installer finds GCC 12 and newer Clang versions, so Ubuntu 22.04 works
- Improved compiler download feedback and recovery from interrupted installs
- Clearer messages for unsupported or compressed disc images
- Clearer errors for unwritable or zipped folders

### Known issues

- Races need most of a CPU core: a PC busy with something else (another game) can drop below
  60 fps.

