// SPDX-License-Identifier: GPL-3.0-or-later
//
// SHA-256 (FIPS 180-4): to check a downloaded toolchain (the installer), and
// for the sign-in's PKCE challenge (the online services).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace os {

using Sha256Digest = std::array<std::uint8_t, 32>;

Sha256Digest sha256(const void* data, std::size_t size);

// The SHA-256 of the file at `path` (UTF-8) as lowercase hex, as sha256sum
// prints it; "" if the file cannot be read.
std::string sha256_file(const std::string& path);

}  // namespace os
