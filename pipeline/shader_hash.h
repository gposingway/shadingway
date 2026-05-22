// shadingway/pipeline/shader_hash.h
//
// CRC32 hashing for shader bytecode, matching REST's hashing function so that
// hashes are byte-compatible with REST-FFXIV's INI. Used by Phase 1+ to
// identify shaders inside init_pipeline events.
//
// The CRC32 implementation in shader_hash.cpp is derived from the public-domain
// table by Gary S. Brown (1986), via REST. Free for use without restriction.

#pragma once

#include <cstddef>
#include <cstdint>

namespace shadingway::pipeline {

// Compute CRC32 over raw bytes. Matches REST's compute_crc32 byte-for-byte.
uint32_t compute_crc32(const uint8_t* data, std::size_t size);

} // namespace shadingway::pipeline
