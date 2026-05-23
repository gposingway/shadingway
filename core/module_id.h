// shadingway/core/module_id.h
//
// Closed-set enumeration of every shadingway subsystem that participates
// in the safe_call boundary defence + boot sequencer phase gate.
//
// v0.16.5 motivation: every ReShade event handler flows through
// `safe_call(module_id, ...)`, which previously hashed a `const char*`
// string into an `unordered_map<string, Entry>` under THREE
// `shared_mutex` acquisitions (is_enabled, boot_gate_open,
// note_invocation). At ~80M event invocations per session, that was
// 200-400 ns of pure synchronization on every event - the dominant
// floor cost of running the addon.
//
// Switching to a `uint8_t` enum + fixed-size atomic arrays:
//   * is_enabled → one relaxed atomic load (~2 ns).
//   * note_invocation → one relaxed atomic fetch_add (~3 ns).
//   * boot_gate_open → one relaxed atomic load (~2 ns).
//   Total: ~7 ns of feather-touch synchronization per event.
//
// The string IDs survive as the *external* identifier (HTTP API, JSON,
// overlay tooltips). Internal call paths use the enum.

#pragma once

#include <cstdint>
#include <string_view>

namespace shadingway::core
{

    enum class ModuleId : uint8_t
    {
        EventRouter = 0,
        DescriptorTracking = 1,
        ConstantExtraction = 2,
        ConstantDiscovery = 3,
        RtCensus = 4,
        SrvCensus = 5,
        ExtractionManager = 6,
        Probe = 7,
        UiBypass = 8,
        StateTracking = 9,
        ResolutionPipeline = 10,
        SignatureMatching = 11,
        _Count = 12
    };

    inline constexpr std::size_t kModuleCount = static_cast<std::size_t>(ModuleId::_Count);

    // External identifier (used for HTTP API IDs, JSON keys, log lines).
    // snake_case, stable across versions.
    const char *module_id_string(ModuleId id) noexcept;

    // Reverse lookup. Returns ModuleId::_Count if no match.
    ModuleId module_id_from_string(std::string_view s) noexcept;

    // Convenience alias namespace so existing callsites
    // (`safe_call(modules::kEventRouter, ...)`) continue to compile without
    // modification. The constants are now `ModuleId` enumerators, indexable
    // directly into the safe_call / boot_sequencer atomic arrays.
    namespace modules
    {
        inline constexpr ModuleId kEventRouter = ModuleId::EventRouter;
        inline constexpr ModuleId kDescriptorTracking = ModuleId::DescriptorTracking;
        inline constexpr ModuleId kConstantExtraction = ModuleId::ConstantExtraction;
        inline constexpr ModuleId kConstantDiscovery = ModuleId::ConstantDiscovery;
        inline constexpr ModuleId kRtCensus = ModuleId::RtCensus;
        inline constexpr ModuleId kSrvCensus = ModuleId::SrvCensus;
        inline constexpr ModuleId kExtractionManager = ModuleId::ExtractionManager;
        inline constexpr ModuleId kProbe = ModuleId::Probe;
        inline constexpr ModuleId kUiBypass = ModuleId::UiBypass;
        inline constexpr ModuleId kStateTracking = ModuleId::StateTracking;
        inline constexpr ModuleId kResolutionPipeline = ModuleId::ResolutionPipeline;
        inline constexpr ModuleId kSignatureMatching = ModuleId::SignatureMatching;
    } // namespace modules

} // namespace shadingway::core
