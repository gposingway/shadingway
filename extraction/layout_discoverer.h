// shadingway/extraction/layout_discoverer.h
//
// Implements the "shape-based" half of the extraction-layout identity.
//
//   Everything has a signature, everything has a shape.
//   Discover the shape and take note.
//   When things change, name by shape.
//
// v0.16.11 hardcoded MOTIONVECTORS to (compute_stage, root_param=3, slot=0)
// because that's where FFXIV 1.0.0.0 at 4K happened to bind the MV UAV.
// v0.16.12 lifts that constant out of code: every time a dispatch matches
// a group whose extraction layout we want, we observe its full descriptor
// inventory, score candidates against a per-semantic SHAPE rule, and
// promote a candidate once it has fired across enough matching dispatches.
//
// The shape rules live in compile-time data; the discovered (rp, slot)
// becomes session state, persisted alongside hash overrides in the
// exe-version-keyed discovery cache. Future patches that move the MV
// output around don't require a code change — discovery re-runs against
// the new layout and the cache rewrites.
//
// Hot-path budget: each observation scans up to ~16 root_params × ~16
// slots through atomic descriptor lookups (~5 ns each) and applies cheap
// filters. ~5-10 µs per matched dispatch, called at most ~once per frame
// per semantic. Once promoted, discovery stops scanning until reset.

#pragma once

#include "../ffxiv/known_hashes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <reshade.hpp>
#include <string>
#include <vector>

namespace shadingway::extraction {

enum class LayoutKind : uint8_t {
    Unknown               = 0,
    ShaderResourceView    = 1,
    UnorderedAccessView   = 2,
    RenderTarget          = 3,   // pixel-shader output (MRT slot) — not yet used
};

const char* layout_kind_name(LayoutKind k) noexcept;
LayoutKind  layout_kind_from_string(std::string_view s) noexcept;

// Compile-time shape rule for ONE semantic. A binding matches when:
//   * kind matches (SRV / UAV / RT)
//   * stage matches (compute = 5, pixel = 4)
//   * format ∈ acceptable_formats (or accept any if list empty)
//   * texture dimensions match the swap-chain (if screen_resolution=true)
struct LayoutHint {
    ffxiv::GroupId                          group           = ffxiv::GroupId::None;
    LayoutKind                              kind            = LayoutKind::Unknown;
    int                                     stage           = -1;
    std::array<reshade::api::format, 4>     acceptable_formats{};   // 0 = end
    bool                                    screen_resolution = true;
    int                                     preferred_mrt_slot = -1; // for RT kind only
};

// One binding observed during a matched dispatch/draw.
struct ObservedBinding {
    uint32_t                       root_param  = 0;
    uint32_t                       slot        = 0;
    reshade::api::descriptor_type  type        = reshade::api::descriptor_type::sampler;
    reshade::api::format           format      = reshade::api::format::unknown;
    uint32_t                       width       = 0;
    uint32_t                       height      = 0;
};

// Discovery state for one semantic. Lives until reset (retrain).
struct DiscoveredLayout {
    ffxiv::GroupId   group               = ffxiv::GroupId::None;
    LayoutKind       kind                = LayoutKind::Unknown;
    int              stage               = -1;
    int              root_param          = -1;
    int              slot                = -1;
    uint32_t         format              = 0;
    bool             promoted            = false;
    uint64_t         observations        = 0;   // total matching observations
    uint64_t         first_observed_frame = 0;
    uint64_t         last_observed_frame  = 0;

    // Promotion accumulator — last seen (rp, slot) and consecutive-match
    // count. Resets to 0 each time the observation diverges from the
    // accumulator.
    int              candidate_root_param = -1;
    int              candidate_slot       = -1;
    uint32_t         candidate_format     = 0;
    int              consecutive_matches  = 0;
};

class LayoutDiscoverer {
public:
    // Number of consecutive same-(rp, slot) observations before promotion.
    // ~30 = half a second at 60 fps when the matched dispatch fires once
    // per frame. Conservative; cuts both ways:
    //   * higher = more confidence the shape is stable
    //   * lower  = faster fast-path adoption
    static constexpr int kPromotionThreshold = 30;

    void register_hint(LayoutHint hint);

    // Hot path. Called from on_dispatch when a hash resolved to a group.
    // `bindings` is the full descriptor inventory at this dispatch — pass
    // the same shape we already build for the MV diagnostic. `screen_w/h`
    // are the swap-chain dimensions for the screen-resolution filter.
    void observe(ffxiv::GroupId                       group,
                 const std::vector<ObservedBinding>& bindings,
                 uint32_t                              screen_w,
                 uint32_t                              screen_h,
                 uint64_t                              frame_index);

    // v0.16.15 — RT-side discovery. Called from on_draw when a pixel-shader
    // hash resolved to a group. The bound MRT array IS the data we want;
    // discovery picks which slot of that array matches the semantic's
    // shape (format + dimensions). The discovered "slot" is the MRT index
    // (0..7); root_param is unused for RT kind.
    struct ObservedRenderTarget {
        uint32_t              mrt_slot = 0;
        reshade::api::format  format   = reshade::api::format::unknown;
        uint32_t              width    = 0;
        uint32_t              height   = 0;
    };
    void observe_render_targets(ffxiv::GroupId                               group,
                                const std::vector<ObservedRenderTarget>&     rts,
                                uint32_t                                      screen_w,
                                uint32_t                                      screen_h,
                                uint64_t                                      frame_index);

    // Cold-path. Returns the promoted layout for a group, or nullopt if
    // not yet promoted.
    std::optional<DiscoveredLayout> get(ffxiv::GroupId group) const;

    // Cold-path. Seeds a promoted layout (used to replay from cache).
    // Bypasses the observation threshold; the cache vouches.
    void seed_promoted(const DiscoveredLayout& layout);

    // Cold-path. Reset all discovery (called on user-initiated retrain).
    void reset();

    // Diagnostics.
    struct Snapshot {
        std::vector<DiscoveredLayout> entries;   // all hints, promoted or not
    };
    Snapshot snapshot() const;

private:
    bool matches_kind(const ObservedBinding& b, LayoutKind k) const noexcept;
    bool matches_format(const ObservedBinding& b, const LayoutHint& h) const noexcept;
    bool matches_resolution(const ObservedBinding& b, uint32_t sw, uint32_t sh, bool need_screen) const noexcept;

    mutable std::mutex                       mutex_;
    // One DiscoveredLayout per hint (registered at startup). Mutation is
    // cheap-enough to stay under a single mutex — observe() runs ≤ once per
    // frame per semantic.
    std::vector<LayoutHint>                  hints_;
    std::vector<DiscoveredLayout>            state_;
};

LayoutDiscoverer& layout_discoverer();

} // namespace shadingway::extraction
