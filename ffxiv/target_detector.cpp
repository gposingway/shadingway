// shadingway/ffxiv/target_detector.cpp

#include "pch.h"
#include "target_detector.h"

#include "../core/logging.h"

#include <Windows.h>
#include <filesystem>
#include <format>
#include <vector>

#pragma comment(lib, "Version.lib")

namespace shadingway::ffxiv {

namespace {

std::string narrow(const std::wstring& ws) {
    if (ws.empty()) return {};
    int needed = ::WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                       nullptr, 0, nullptr, nullptr);
    std::string s(needed, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                          s.data(), needed, nullptr, nullptr);
    return s;
}

std::wstring host_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size()) { buf.resize(len); return buf; }
        buf.resize(buf.size() * 2);
    }
}

struct FileVersionStrings {
    std::string file_version;
    std::string product_version;
};

FileVersionStrings read_file_version(const std::wstring& path) {
    FileVersionStrings out;

    DWORD handle = 0;
    const DWORD size = ::GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (size == 0) return out;

    std::vector<unsigned char> data(size);
    if (!::GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return out;

    // Use fixed file info for the most stable version string.
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffi_len = 0;
    if (::VerQueryValueW(data.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffi_len) && ffi != nullptr) {
        const auto fv = std::format("{}.{}.{}.{}",
            HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
            HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
        const auto pv = std::format("{}.{}.{}.{}",
            HIWORD(ffi->dwProductVersionMS), LOWORD(ffi->dwProductVersionMS),
            HIWORD(ffi->dwProductVersionLS), LOWORD(ffi->dwProductVersionLS));
        out.file_version = fv;
        out.product_version = pv;
    }
    return out;
}

} // namespace

TargetInfo detect_target() {
    TargetInfo info;

    const auto path_w = host_exe_path();
    if (path_w.empty()) {
        ::shadingway::logging::warning("target_detector: could not query host exe path");
        return info;
    }

    info.exe_path = narrow(path_w);
    info.exe_filename = std::filesystem::path(info.exe_path).filename().string();

    // Case-insensitive comparison; the OS may give us mixed-case path on disk.
    std::string lower = info.exe_filename;
    for (auto& c : lower) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    info.detected = (lower == "ffxiv_dx11.exe");

    const auto fv = read_file_version(path_w);
    info.file_version = fv.file_version;
    info.product_version = fv.product_version;

    ::shadingway::logging::info(std::format(
        "target_detector: exe={} detected_as_ffxiv={} file_version={}",
        info.exe_filename, info.detected ? "yes" : "no",
        info.file_version.empty() ? "(unknown)" : info.file_version));

    return info;
}

} // namespace shadingway::ffxiv
