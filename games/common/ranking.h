// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Internet Ranking: the Ranking Password a game makes after a Time Attack
// run with a Mario Card in the reader, since it carries the card's name (GP 2
// shows its 25 characters as "Internet ranking password"; GP 1 prints its 24
// on the card), handed to the launcher, which sends it to the online services
// (runtime/online/client.h).
//
// The game's hook (patches.cpp) calls on_password() when the result screen
// has made a password.
#pragma once

#include <functional>
#include <string>

#include "gekko/types.h"

namespace ranking {

// The game's rankings on the server ("gp2", "gp1"), or "" if OpenGP doesn't
// hear its passwords.
const char* board();

// A course's name from its number on the server, (cup - 1) * 2 + which of the
// cup's two courses; "" if there's none.
std::string course_name(int course);

// Who hears the passwords; set before the game runs.
void set(std::function<void(const std::string& password)> on_password);

// From the game's hook: the password the game has made, a NUL-ended string
// in guest memory at `address`.
void on_password(const gekko::u8* base, gekko::u32 address);

}  // namespace ranking
