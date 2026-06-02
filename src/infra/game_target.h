// shadingway/src/infra/game_target.h
//
// Reads the host game executable's PE file/product version. v0.30.36
// introduces this so the persisted shaders_ table can be invalidated
// on a game patch — if the running ffxiv_dx11.exe's FileVersion
// differs from the persisted GameTarget.file_version, the cache is
// stale and gets dropped before pipeline events fire.
//
// Returns an empty GameTarget on failure (system without version
// resource, etc.) — callers should treat empty file_version as
// "no cache-validity signal" and not invalidate based on it.

#pragma once

#include "../domain/session.h"

namespace shadingway::infra {

// Reads the running process's exe path + PE version resource. Safe to
// call before ReShade hooks anything — uses only Win32.
domain::GameTarget read_host_game_target();

} // namespace shadingway::infra
