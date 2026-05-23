// shadingway/pipeline/shader_persister.h
//
// Writes captured shader profiles + bytecode to a content-addressed on-disk
// database next to the addon (default: <game-folder>/shadingway-shaders/).
// Cross-session safe: each entry is keyed by SHA-256, so re-launching the
// game won't re-write existing files - the database grows monotonically and
// stays correct across patches (CRC32 may shift; SHA-256 of the bytecode
// itself never collides on identical content).
//
// Layout:
//   shadingway-shaders/
//     manifest/{ab}/{abcdef...}.json     # parsed profile + session context
//     bytecode/{ab}/{abcdef...}.dxbc     # raw DXBC bytes
//
// The {ab} shard is the first 2 hex chars of the SHA-256 - keeps each
// directory under ~150 entries even with 30K shaders.

#pragma once

#include "shader_profile.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace shadingway::pipeline
{

    struct PersistStats
    {
        std::size_t shaders_written = 0;
        std::size_t shaders_skipped_exists = 0;
        std::size_t shaders_skipped_no_bytecode = 0;
        std::size_t shaders_skipped_unhashed = 0; // pending SHA-256 - not yet content-addressable
        std::size_t bytes_written = 0;
        std::string root_directory;
        std::vector<std::string> errors; // empty on success; first ~16 errors retained
    };

    class ShaderPersister
    {
    public:
        // Iterates the global shader_profiles() table, writing every profile not
        // already on disk. Synchronous; intended to be called from the
        // instrumentation HTTP handler thread (cold path).
        PersistStats dump_all();

        // Where files land. Resolved lazily on first use; cached thereafter.
        std::filesystem::path root_directory();

    private:
        std::filesystem::path resolved_root_;
        bool resolved_ = false;

        bool ensure_directory(const std::filesystem::path &dir, PersistStats &stats);
        bool write_file_atomic(const std::filesystem::path &path,
                               const void *data, std::size_t size,
                               PersistStats &stats);
    };

    ShaderPersister &shader_persister();

} // namespace shadingway::pipeline
