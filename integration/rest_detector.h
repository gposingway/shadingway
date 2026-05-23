// shadingway/integration/rest_detector.h
//
// Detects whether REST (Reshade Effect Shader Toggler) is installed alongside
// shadingway by scanning the addon directory for known REST DLL filenames.
//
// We deliberately do NOT inspect REST's INI or running state at this stage -
// just presence. Phase 7 will add the "Update REST definitions" button which
// edits the INI; mode resolution stays purely binary (present / not).

#pragma once

#include <string>

namespace shadingway::integration
{

    struct RestInfo
    {
        bool detected = false;
        std::string addon_path; // path to the found REST .addon[64] file
        std::string ini_path;   // adjacent ReshadeEffectShaderToggler.ini if present
    };

    // Scans the directory containing shadingway.addon (we get our module handle
    // from DllMain) for REST. Cheap; cache the result for the session.
    RestInfo detect_rest(void *shadingway_module_handle);

} // namespace shadingway::integration
