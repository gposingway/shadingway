#include "pch.h"
// shadingway/src/infra/game_target.cpp

#include "game_target.h"

#include <filesystem>
#include <string>
#include <vector>

#pragma comment(lib, "version.lib")

namespace shadingway::infra {

namespace {

std::string wide_to_utf8(const wchar_t* w) {
    if (w == nullptr || *w == L'\0') return {};
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<std::size_t>(len - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    return out;
}

// Read a string field from the version resource's StringFileInfo block.
// Tries the U.S. English language ID (040904B0) first — that's what
// FFXIV's exe uses; falls back to the first translation table if the
// canonical one isn't present.
std::string read_string_field(const std::vector<uint8_t>& buffer, const char* field) {
    struct LangCp { WORD lang; WORD code_page; };

    LangCp* translations = nullptr;
    UINT translations_bytes = 0;
    if (!::VerQueryValueW(buffer.data(),
                          L"\\VarFileInfo\\Translation",
                          reinterpret_cast<void**>(&translations),
                          &translations_bytes) ||
        translations == nullptr ||
        translations_bytes < sizeof(LangCp)) {
        return {};
    }

    const std::size_t count = translations_bytes / sizeof(LangCp);
    // Build candidate query path. Canonical first.
    const LangCp canonical{0x0409, 0x04B0};
    std::vector<LangCp> ordered;
    ordered.reserve(count + 1);
    ordered.push_back(canonical);
    for (std::size_t i = 0; i < count; ++i) ordered.push_back(translations[i]);

    for (const auto& t : ordered) {
        wchar_t path[128];
        ::swprintf_s(path, L"\\StringFileInfo\\%04x%04x\\%hs",
                     t.lang, t.code_page, field);
        wchar_t* value = nullptr;
        UINT value_len = 0;
        if (::VerQueryValueW(buffer.data(), path,
                             reinterpret_cast<void**>(&value), &value_len) &&
            value != nullptr && value_len > 0) {
            return wide_to_utf8(value);
        }
    }
    return {};
}

// Format a VS_FIXEDFILEINFO dword pair (Most | Least) as "M.m.b.r".
std::string format_version_dwords(DWORD most, DWORD least) {
    char buf[64];
    ::sprintf_s(buf, "%u.%u.%u.%u",
                HIWORD(most), LOWORD(most),
                HIWORD(least), LOWORD(least));
    return buf;
}

} // namespace

domain::GameTarget read_host_game_target() {
    domain::GameTarget out;

    wchar_t exe_path[MAX_PATH];
    const DWORD path_len = ::GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (path_len == 0 || path_len >= MAX_PATH) return out;

    out.exe_path = wide_to_utf8(exe_path);
    out.exe_filename = std::filesystem::path(out.exe_path).filename().string();

    DWORD handle = 0;
    const DWORD size = ::GetFileVersionInfoSizeW(exe_path, &handle);
    if (size == 0) return out;

    std::vector<uint8_t> buffer(size);
    if (!::GetFileVersionInfoW(exe_path, handle, size, buffer.data())) {
        return out;
    }

    // Fixed file info — authoritative numeric version. Use this as
    // the cache-validity key; the string fields are decorative.
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffi_len = 0;
    if (::VerQueryValueW(buffer.data(), L"\\",
                         reinterpret_cast<void**>(&ffi), &ffi_len) &&
        ffi != nullptr && ffi_len >= sizeof(VS_FIXEDFILEINFO) &&
        ffi->dwSignature == 0xFEEF04BD) {
        out.file_version    = format_version_dwords(ffi->dwFileVersionMS,    ffi->dwFileVersionLS);
        out.product_version = format_version_dwords(ffi->dwProductVersionMS, ffi->dwProductVersionLS);
    }

    // String fields override if present — they're how the vendor
    // wants the version displayed (e.g. "Dawntrail 7.5").
    const auto product_version_str = read_string_field(buffer, "ProductVersion");
    if (!product_version_str.empty()) out.product_version = product_version_str;

    return out;
}

} // namespace shadingway::infra
