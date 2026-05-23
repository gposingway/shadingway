// shadingway/pipeline/descriptor_tracking.h
//
// Device-global descriptor heap state tracker. Populated by hooking ReShade's
// `update_descriptor_tables` and `copy_descriptor_tables` events. Queried at
// dispatch/draw time by the extraction subsystem to resolve "what SRV is
// bound at (compute, slot 3)?".
//
// This is the missing half of the DX11 SRV-tracking puzzle. We were only
// hooking `push_descriptors`, which doesn't fire when the game calls
// CSSetShaderResources (ReShade's DX11 emulator translates that into
// update_descriptor_tables + bind_descriptor_tables, not push_descriptors).
//
// Companion: pipeline/command_list_state.h holds per-cmd_list `bound_tables`
// (which descriptor_table is bound to which shader stage / root parameter).
// The two together let `extraction_manager` answer "at this moment, what
// resource_view is the compute stage reading from slot 3?" via:
//
//     descriptor_table t = state.bound_tables[stage_compute][root_param];
//     const auto* d = descriptor_tracker().lookup(t, slot);
//     resource_view srv = d ? d->view : resource_view{0};
//
// Threading: device-level state with a shared_mutex. Updates (from ReShade
// event thread) take unique lock; lookups (also event-thread, at dispatch
// time) take shared lock. Read-heavy access pattern matches REST's design.

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <reshade.hpp>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace shadingway::pipeline::descriptor_tracking
{

    // One descriptor slot's payload. ReShade's descriptor_table_update::descriptors
    // is a typed array - the descriptor_type tag tells us which field to read.
    struct DescriptorData
    {
        reshade::api::descriptor_type type = reshade::api::descriptor_type::sampler;
        reshade::api::resource_view view{0}; // SRV / UAV / sampler_with_view paths
        reshade::api::sampler sampler{0};    // sampler / sampler_with_view paths
        reshade::api::buffer_range buffer{}; // constant_buffer path
    };

    // Device-global tracker. Bound to a single device's lifetime; on_destroy_device
    // clears all state.
    class DeviceDescriptorTracker
    {
    public:
        void on_init_device(reshade::api::device *dev);
        void on_destroy_device(reshade::api::device *dev);

        // Update one or more descriptor table entries from
        // `update_descriptor_tables`. Each update specifies a (table, binding,
        // count, type, descriptors[]) tuple.
        void on_update(reshade::api::device *dev, uint32_t count,
                       const reshade::api::descriptor_table_update *updates);

        // Propagate copy from source descriptor table to destination, per
        // `copy_descriptor_tables`.
        void on_copy(reshade::api::device *dev, uint32_t count,
                     const reshade::api::descriptor_table_copy *copies);

        // Slot lookup. Returns nullptr if the table isn't tracked or the slot
        // is beyond the table's tracked extent. Cheap (one map lookup + one
        // vector index).
        const DescriptorData *lookup(reshade::api::descriptor_table table,
                                     std::size_t binding) const;

        // Diagnostics.
        struct Stats
        {
            std::size_t tracked_tables = 0;
            std::size_t tracked_slots = 0;
            std::size_t updates_total = 0;
            std::size_t copies_total = 0;
        };
        Stats stats() const;

    private:
        mutable std::shared_mutex mutex_;
        // Key: descriptor_table.handle. Value: per-binding descriptor payload.
        // Vector grows lazily on writes.
        std::unordered_map<uint64_t, std::vector<DescriptorData>> tables_;

        std::atomic<reshade::api::device *> device_{nullptr};
        std::atomic<std::size_t> updates_total_{0};
        std::atomic<std::size_t> copies_total_{0};
    };

    DeviceDescriptorTracker &descriptor_tracker();

    // Helpers for ReShade shader_stage flag ↔ stage index conversion. The stage
    // index follows REST's convention: 0=vertex, 1=hull, 2=domain, 3=geometry,
    // 4=pixel, 5=compute. Matches the order most APIs expose stage arrays.
    constexpr std::size_t kStageCount = 6;
    std::size_t shader_stage_to_index(reshade::api::shader_stage stage);
    reshade::api::shader_stage stage_index_to_flag(std::size_t index);
    const char *stage_index_name(std::size_t index);

} // namespace shadingway::pipeline::descriptor_tracking
