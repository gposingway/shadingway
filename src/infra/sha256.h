// shadingway/pipeline/sha256.h
//
// Thin SHA-256 wrapper over Windows BCryptHash. No new dependencies; Windows
// ships BCrypt with every supported OS version. Used for cross-session-stable
// shader fingerprints (CRC32 is fast but collides; SHA-256 doesn't, and gives
// us a content-addressable handle that survives FFXIV patches).

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace shadingway::pipeline {

using Sha256Digest = std::array<uint8_t, 32>;

// Compute SHA-256 over `size` bytes at `data`. Thread-safe; uses a per-call
// algorithm handle. Returns the 32-byte digest.
Sha256Digest sha256(const uint8_t* data, std::size_t size);

// Lowercase-hex string of a digest (64 characters).
std::string to_hex(const Sha256Digest& digest);

// Lenient hex parser: accepts uppercase/lowercase, returns false on malformed
// or wrong-length input.
bool from_hex(const std::string& hex, Sha256Digest& out);

} // namespace shadingway::pipeline
