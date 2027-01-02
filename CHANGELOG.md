## 1.1.4 (02/01/2027)

Faster drawing on a second processor core, plus three fixes for slower and older PCs from the 1.1.3 beta builds: Slow PC mode, faster multiply-adds on CPUs without FMA3, and first-generation AMD GCN Radeon support on Linux.

- Heavy scenes run faster on PCs with a slower processor: OpenGP now prepares the picture on a second processor core while the game runs. Thank you to iuridiniz ([#21](https://github.com/OpenGP-dev/OpenGP/issues/21), [#85](https://github.com/OpenGP-dev/OpenGP/issues/85), [#86](https://github.com/OpenGP-dev/OpenGP/pull/86))
- **Slow PC mode** (menu, Video tab; experimental, off by default): on a PC too slow to draw every frame, the game keeps its speed, or gets nearer to it, by drawing fewer of them, instead of dropping to half speed. Off while linked. Thank you to ArnaldoPinto for the report and the approach ([#80](https://github.com/OpenGP-dev/OpenGP/issues/80))
- Faster on older CPUs without FMA3 (Intel before Haswell, Pentiums and Celerons before Alder Lake, older AMD): the games' multiply-adds no longer go through the C library's slow software routine there. ArnaldoPinto measured it at about 40% of the game's CPU time in races on a Core i3-3210. The results are the same to the bit, so linked races are unaffected ([#20](https://github.com/OpenGP-dev/OpenGP/issues/20), [#80](https://github.com/OpenGP-dev/OpenGP/issues/80))
- Linux: OpenGP now runs on AMD's first GCN cards (Radeon HD 7000, R7 240 and others) with Mesa's Vulkan driver, which doesn't claim to conform to Vulkan there and was skipped. Such a GPU is used only when no other works, and the console says it is untested. Thank you to ArnaldoPinto for the report and for finding the cause ([#81](https://github.com/OpenGP-dev/OpenGP/issues/81))
- Windows: a PC whose only Vulkan driver draws with the processor now uses Direct3D 12 instead
- Beta builds say that they are one: in the game window's title, in the menu, and in a message when a game starts

## 1.1.3 (22/12/2026)

A welcome page for first-time setup and a **Beta builds** setting in the launcher for players who want to help test fixes. No gameplay changes.

- New installs now open on a welcome page where you can add your disc images, choose full screen, resolution and aspect ratio (and the graphics API on Windows), and sign in to the Internet Ranking with Discord if you want. Updating from an earlier version skips it, and you can open it any time in Settings > Launcher > **Welcome page** ([opengp-launcher#7](https://github.com/OpenGP-dev/opengp-launcher/pull/7))
- Added a **Beta builds** setting in Settings > Launcher (off by default) so the launcher can also offer test builds with fixes that need trying on more PCs. Turning it off again offers a way back to the normal release ([opengp-launcher#13](https://github.com/OpenGP-dev/opengp-launcher/pull/13))
- The launcher's update prompt now explains more clearly that after OpenGP restarts, you press **Update** on each installed game before playing, which takes a few minutes per game. Updating to 1.1.3 still shows the old prompt, and the new one appears from the next update on ([opengp-launcher#13](https://github.com/OpenGP-dev/opengp-launcher/pull/13))
- RecompLauncher: OpenGP now tells RecompLauncher that the game shows its own Discord status, so from RecompLauncher's next version Discord will no longer show two statuses at once. Thank you to Xarishark ([#83](https://github.com/OpenGP-dev/OpenGP/pull/83))
- Hang reports (written when a game stops responding) now name about 1,000 more of GP 1's functions, which makes reported hangs easier to find
- For contributors: `tools/alignmatch.py` applies GP 2's function names to GP 1 when functions are in the same place but their code differs

## 1.1.2 (13/12/2026)

Safer sign-in, a fix for Steam on Linux, and clearer hang reports.

- Sign-in: a sign-in link someone else sends you can no longer sign them into your account. After you approve in Discord, the browser tells you to return to OpenGP
- Linux: games started from Steam no longer rebuild every time ([#60](https://github.com/OpenGP-dev/OpenGP/issues/60))
- Hang reports now name nearly all of GP 2's code and much more of GP 1's using [mkgp2-decomp](https://github.com/naari3/mkgp2-decomp). Thank you to naari3 and everyone who worked on the finished GP 2 decompilation
- For contributors: code uses the decompilation's names, and patches use `ppc_addresses.h` names instead of raw numbers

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

