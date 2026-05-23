// shadingway/src/infra/addon_paths.cpp

#include "pch.h"

#include "addon_paths.h"

#include <array>

namespace shadingway::infra {

namespace {

HMODULE                g_module = nullptr;
std::filesystem::path  g_directory;

void resolve_directory() {
    g_directory.clear();
    if (g_module == nullptr) return;

    // MAX_PATH is fine for the typical install location; the long-path
    // workaround would be GetModuleFileNameW with a growing buffer.
    // ReShade itself ships with a MAX_PATH-class layout so this is safe.
    std::array<wchar_t, MAX_PATH> buf{};
    const DWORD n = GetModuleFileNameW(g_module, buf.data(),
                                        static_cast<DWORD>(buf.size()));
    if (n == 0 || n >= buf.size()) return;

    std::error_code ec;
    auto p = std::filesystem::path(buf.data()).parent_path();
    g_directory = std::filesystem::absolute(p, ec);
    if (ec) g_directory.clear();
}

} // namespace

void set_addon_module(HMODULE module) {
    if (module == g_module) return;
    g_module = module;
    resolve_directory();
}

const std::filesystem::path& addon_directory() {
    return g_directory;
}

std::filesystem::path addon_path_for(const char* filename) {
    if (g_directory.empty()) return {};
    return g_directory / filename;
}

} // namespace shadingway::infra
