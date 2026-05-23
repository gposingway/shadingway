// shadingway/integration/rest_detector.cpp

#include "pch.h"
#include "rest_detector.h"

#include "../core/logging.h"

#include <Windows.h>
#include <filesystem>
#include <format>
#include <string>

namespace shadingway::integration
{

    namespace
    {

        std::filesystem::path module_directory(HMODULE handle)
        {
            wchar_t buf[MAX_PATH * 2];
            const DWORD len = ::GetModuleFileNameW(handle, buf, static_cast<DWORD>(std::size(buf)));
            if (len == 0 || len >= std::size(buf))
                return {};
            return std::filesystem::path(buf).parent_path();
        }

    } // namespace

    RestInfo detect_rest(void *shadingway_module_handle)
    {
        RestInfo info;

        const auto dir = module_directory(static_cast<HMODULE>(shadingway_module_handle));
        if (dir.empty())
        {
            ::shadingway::logging::warning("rest_detector: could not resolve shadingway module path");
            return info;
        }

        // REST ships as ReshadeEffectShaderToggler.addon64 (x64) or .addon (Win32).
        // FFXIV is x64; prioritize .addon64 but accept either.
        const std::filesystem::path candidates[] = {
            dir / "ReshadeEffectShaderToggler.addon64",
            dir / "ReshadeEffectShaderToggler.addon",
        };

        for (const auto &path : candidates)
        {
            if (std::filesystem::exists(path))
            {
                info.detected = true;
                info.addon_path = path.string();
                break;
            }
        }

        // INI is adjacent to either variant. Present even when REST itself isn't
        // - we still surface it so the user can see why we'd patch it later.
        const auto ini = dir / "ReshadeEffectShaderToggler.ini";
        if (std::filesystem::exists(ini))
        {
            info.ini_path = ini.string();
        }

        ::shadingway::logging::info(std::format(
            "rest_detector: rest_present={} addon_path={} ini_path={}",
            info.detected ? "yes" : "no",
            info.addon_path.empty() ? "(none)" : info.addon_path,
            info.ini_path.empty() ? "(none)" : info.ini_path));

        return info;
    }

} // namespace shadingway::integration
