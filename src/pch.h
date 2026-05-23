// pch.h: Precompiled header. Headers listed here are compiled once and reused
// across the project. Add only stable, widely-used headers to keep PCH
// invalidation rare.

#ifndef PCH_H
#define PCH_H

#include "framework.h"

// ImGui must be included BEFORE reshade.hpp (which transitively includes
// reshade_overlay.hpp). The overlay header defines inline wrappers in the
// ImGui namespace that reference ImGui types - those need to be declared
// first or the wrappers won't compile.
//
// ReShade requires ImTextureID == ImU64 (8 bytes). ImGui v1.91.8's default
// ImTextureID is already 64-bit on x64, but we define explicitly to be safe.
#define ImTextureID ImU64
#include <imgui.h>

// ReShade addon API is included by nearly every file in the project; putting
// it in the PCH cuts incremental build times significantly.
#include <reshade.hpp>

#endif // PCH_H
