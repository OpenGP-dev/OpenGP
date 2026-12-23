# OpenGP beta

A test build of OpenGP 1.1.3 with four fixes for slower and older PCs. If OpenGP already runs well on your PC, you don't need it. Fixes may not work, or may break something else.

New in 1.1.3.2: **Faster drawing**, and the launcher and the games now say when you're on a beta.

Report in the fix's issue whether it worked, your PC (processor, graphics card and operating system) and the version the launcher shows.

If you download it from this page instead of through the launcher, unpack it into a new folder so your own OpenGP and saves stay untouched.

## To test

### Faster drawing ([#85](https://github.com/OpenGP-dev/OpenGP/issues/85))

For PCs where busy races drop to half speed. OpenGP now prepares the picture on a second processor core while the game runs, and does it in fewer steps. Thank you to iuridiniz, who wrote it.

- **Test:** Nothing to turn on, and it runs on every PC. With **Slow PC mode** off, race a busy course on GP 1 and GP 2 (if you have both) and compare the speed with 1.1.3.
- **Check for:** Wrong or flickering pictures (karts, items, shadows, photo screens), stutter, and freezes. If the game stops responding, attach `user/hang-report.txt`.

### Slow PC mode ([#80](https://github.com/OpenGP-dev/OpenGP/issues/80))

For PCs that run races in slow motion. It keeps the game at full speed, or closer to it, by drawing fewer pictures per second, so a less smooth picture is normal and not a fault. It does nothing while cabinets are linked.

- **Turn on:** Off by default. In the game, open the menu with Escape, go to the **Video** tab and turn on **Slow PC mode**, or set `slow_pc_mode = true` under `[video]` in `user/settings.toml`. The launcher's Settings don't have it yet.
- **Test:** Race the same course with it on and off (on GP 1 and GP 2 if you have both). Time a lap with a stopwatch and compare with the game's lap time: with the mode on, both should match or be much closer.
- **Check for:** Wrong pictures (shadows, photo screens, the picture while a race loads) and races that run too fast.

### Faster on CPUs without FMA3 ([#80](https://github.com/OpenGP-dev/OpenGP/issues/80))

For processors without FMA3 (a processor feature): Intel before Haswell (3rd generation Core and older), Pentiums and Celerons before Alder Lake, and older AMD processors.

- **Test:** Nothing to turn on. With **Slow PC mode** off, compare race speed with 1.1.3. Everything else should work the same, including linked races with other PCs.

### First-generation GCN Radeon cards on Linux ([#81](https://github.com/OpenGP-dev/OpenGP/issues/81))

For AMD cards such as the Radeon HD 7700 to 7900, R7 240, R7 250 and R9 270 to 280, on Linux with Mesa's driver (RADV), where OpenGP said it found no graphics card or drew slowly on the processor.

- **Test:** Nothing to turn on. Start a game without any workaround. It should start and print a line in the console with the card's name saying it is untested. Report how the menus and a race look.
- **Other cards and Windows:** Nothing should change on other cards; report it if the game picks another card or prints that line. On Windows, a PC whose only Vulkan driver draws with the processor now uses Direct3D 12 instead.
