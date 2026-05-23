// shadingway/ffxiv/target_detector.h
//
// Detects the host process - specifically, whether we're loaded into
// ffxiv_dx11.exe - and extracts its PE FileVersion. Run once at addon init;
// results cached for the session and exposed via the instrumentation API.

#pragma once

#include <string>

namespace shadingway::ffxiv
{

    struct TargetInfo
    {
        bool detected = false;       // ffxiv_dx11.exe found in the process
        std::string exe_path;        // absolute path
        std::string exe_filename;    // bare filename ("ffxiv_dx11.exe")
        std::string file_version;    // e.g., "2024.06.05.0000.0000"
        std::string product_version; // PE ProductVersion (may differ)
    };

    // Probes the host process. Cheap; safe to call at addon init.
    TargetInfo detect_target();

} // namespace shadingway::ffxiv
