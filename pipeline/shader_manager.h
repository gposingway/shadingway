// shadingway/pipeline/shader_manager.h
//
// Process-wide pixel/compute shader managers. Each maintains a
// `pipeline_handle → CRC32` map populated on `init_pipeline` and pruned on
// `destroy_pipeline`. Lookups happen synchronously from `bind_pipeline`.
//
// Synchronous CRC32 inside init_pipeline matches REST's proven pattern.
// init_pipeline fires at asset/shader load time (NOT every frame), so the
// per-call cost (microseconds for typical 2-10KB shaders) is amortized over
// loading screens and never appears on the per-frame budget.

#pragma once

#include <cstdint>
#include <reshade.hpp>
#include <shared_mutex>
#include <unordered_map>

namespace shadingway::pipeline {

class ShaderManager {
public:
    // Capacity hint to avoid rehash storms during initial shader compile.
    // FFXIV creates a few hundred pipelines at startup; 4096 has headroom.
    explicit ShaderManager(const char* name, std::size_t reserve_capacity = 4096);

    // Adds a pipeline handle with the given CRC32. Thread-safe.
    void on_pipeline_created(uint64_t pipeline_handle, uint32_t crc32);

    // Removes a pipeline handle. Thread-safe.
    void on_pipeline_destroyed(uint64_t pipeline_handle);

    // Returns the CRC32 for a pipeline handle, or kUnknownHash if not tracked.
    // Hot path: shared lock only.
    uint32_t lookup(uint64_t pipeline_handle) const;

    // Diagnostics.
    std::size_t tracked_pipeline_count() const;

private:
    const char* name_;
    mutable std::shared_mutex mutex_;
    std::unordered_map<uint64_t, uint32_t> handle_to_hash_;
};

// Singletons. Constructed on first access; never destroyed (no shutdown
// ordering issues with global destructors at DLL unload).
ShaderManager& pixel_shader_manager();
ShaderManager& compute_shader_manager();

} // namespace shadingway::pipeline
