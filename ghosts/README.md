# Expert ghosts

OpenGP's own Time Attack ghosts for Mario Kart Arcade GP 2, one file per course and direction at
150cc, in `GGPE02/`. A course's expert ghost unlocks in the game once its staff ghost is beaten
(see "Time Attack ghosts" in [docs/playing.md](../docs/playing.md)).

Each file is a run's inputs (steering, gas, brake, items), recorded by OpenGP: no data from the
game. To add one, play the course at 150cc and copy your file from `user/ghosts/GGPE02/` here,
keeping its name (`mario_highway_150cc.ghost`, `mario_highway_reverse_150cc.ghost`, ...). It should
be faster than the course's staff ghost.

The package installs this folder next to the launcher.
