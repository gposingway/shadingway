// shadingway/src/infra/addon_paths.h
//
// Resolves filesystem paths relative to the *addon module*, not the
// process CWD. ReShade addons load inside the host game's process —
// `std::filesystem::current_path()` is therefore the game directory
// (e.g., `…\game\`), NOT the directory where shadingway.addon lives.
//
// Anything we ship next to the .addon (seed INI, state JSON, REST's
// own files) must be resolved through here, or we read/write garbage.
//
// `set_module_handle()` is called once from DllMain with the HMODULE
// the OS passed in; from then on `addon_directory()` is valid for the
// rest of the process lifetime.

#pragma once

#include <Windows.h>
#include <filesystem>

namespace shadingway::infra {

// Capture the addon module's handle at DllMain. Idempotent.
void set_addon_module(HMODULE module);

// Absolute path of the directory containing shadingway.addon. Empty if
// `set_addon_module` has not been called, or if the OS query failed.
const std::filesystem::path& addon_directory();

// Convenience: `addon_directory() / filename`. Empty path if directory
// resolution failed — callers should still feed the result into
// `std::filesystem::exists()` before opening.
std::filesystem::path addon_path_for(const char* filename);

} // namespace shadingway::infra
