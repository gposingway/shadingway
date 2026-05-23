// shadingway/src/domain/configuration.h
//
// User-controllable knobs persisted alongside Session + Shaders in
// shadingway-state.json. All path fields use this convention:
//
//   - empty string → use the default (addon_directory() + canonical
//                    filename, e.g. "shadingway-seed-hashes.ini")
//   - relative path → resolved against addon_directory()
//   - absolute path → used as-is
//
// Mutations flow through the state repository (see
// StateRepository::mutate_configuration). Anything that depends on a
// field (seed loader, REST detector, debug logger, publishing-mode
// gate) reads it through the repository on demand, so a PUT to
// /api/v1/config followed by re-running the dependents is enough to
// apply changes without an addon reload.

#pragma once

#include <cstdint>
#include <string>

namespace shadingway::domain {

enum class PublishingModeOverride : uint8_t {
    Auto = 0,     // honour REST detection (current behaviour)
    Disabled,
    Standalone,
    Cooperative,
};

const char* publishing_mode_override_name(PublishingModeOverride o);
PublishingModeOverride parse_publishing_mode_override(const std::string& s);

class Configuration {
public:
    // ── Master kill switch ──
    // When false, every hot-path ReShade event handler short-circuits
    // before doing meaningful work (pipeline classify, on_draw bridge,
    // publishing capture). Logging stays on so /api/v1/logs still
    // works. Used to flip the addon "inert" without unloading it,
    // which is essential while iterating on perf or testing whether
    // an unrelated issue is Shadingway's fault.
    bool                   enabled() const { return enabled_; }
    void                   set_enabled(bool on) { enabled_ = on; }

    // ── Path overrides ──
    const std::string& seed_ini_path()   const { return seed_ini_path_; }
    const std::string& rest_ini_path()   const { return rest_ini_path_; }
    const std::string& rest_addon_path() const { return rest_addon_path_; }

    void set_seed_ini_path(std::string p)   { seed_ini_path_   = std::move(p); }
    void set_rest_ini_path(std::string p)   { rest_ini_path_   = std::move(p); }
    void set_rest_addon_path(std::string p) { rest_addon_path_ = std::move(p); }

    // ── Behaviour overrides ──
    PublishingModeOverride publishing_mode_override() const { return publishing_mode_override_; }
    bool                   debug_logging()             const { return debug_logging_; }
    bool                   ui_bypass_enabled()         const { return ui_bypass_enabled_; }

    void set_publishing_mode_override(PublishingModeOverride o) { publishing_mode_override_ = o; }
    void set_debug_logging(bool on)                              { debug_logging_ = on; }
    void set_ui_bypass_enabled(bool on)                          { ui_bypass_enabled_ = on; }

private:
    bool                    enabled_                  = true;
    std::string             seed_ini_path_;
    std::string             rest_ini_path_;
    std::string             rest_addon_path_;
    PublishingModeOverride  publishing_mode_override_ = PublishingModeOverride::Auto;
    bool                    debug_logging_            = false;
    // Default ON — without this, ReShade post-processing (DoF / bloom /
    // colour grading) runs at end-of-frame on a back buffer that
    // already contains the FFXIV HUD, so the HUD gets blurred. The
    // bypass fixes that. composition::apply_ui_bypass still gates it
    // OFF when REST is detected (cooperative mode) — REST owns the
    // bypass there.
    bool                    ui_bypass_enabled_        = true;
};

} // namespace shadingway::domain
