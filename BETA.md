# OpenGP beta

A test build, with fixes that need hardware we don't have. They may not work, or may break
something else. Say in the fix's issue whether it worked, with your system and the version the
launcher shows.

With a launcher newer than 1.1.2, turn on **Beta builds** in **Settings > Launcher**. It then
offers each beta and installs it in place of your OpenGP, with your settings and saves kept. When
the next normal release is out it offers that instead, and if you turn **Beta builds** off, it
takes you back to the latest normal release.

1.1.2's launcher doesn't have the setting: there, download the package below and unpack it into a
new folder, so your own OpenGP and your saves stay as they are.

## To test

### Slow PC mode ([#80](https://github.com/OpenGP-dev/OpenGP/issues/80))

For PCs that run races in slow motion, such as a Core i3-3210 with a Radeon R7 240. It is off
until you turn it on: open the menu (Escape) in the game and turn on **Slow PC mode** in the
**Video** tab, or set `slow_pc_mode = true` under `[video]` in `user/settings.toml`. The
launcher's own Settings don't have it yet.

Race the same course with it on and off, on GP 1 and GP 2, and time a lap with a stopwatch against
the game's own lap time: with the mode on they should be the same, or much closer. Then look for
pictures that are wrong (shadows, the photo screens, the picture while a race loads), and for
races that run too fast. Fewer pictures a second is what it does. It stays off while cabinets are
linked.

### Faster on CPUs without FMA3 ([#80](https://github.com/OpenGP-dev/OpenGP/issues/80))

For Intel CPUs before Haswell (2nd and 3rd generation Core and older), Pentiums and Celerons
before Alder Lake, and older AMD ones. There is nothing to turn on. With **Slow PC mode** off,
compare the speed of a race with 1.1.2's. The game should do exactly what it did before, linked
races with other PCs included.

### Radeon cards of the first GCN generation on Linux ([#81](https://github.com/OpenGP-dev/OpenGP/issues/81))

For AMD cards such as the Radeon HD 7700 to 7900, R7 240, R7 250 and R9 270 to 280, with Mesa's
driver (RADV). OpenGP said it found no graphics card on them, or drew with the processor. There is
nothing to turn on: start a game without any workaround. It should start, and print a line on the
console with the card's name that says it is untested. Say how the picture looks in the menus and
in a race. On any other card, nothing should change; if the game now picks another card, or says
that line, tell us.
