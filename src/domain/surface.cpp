#include "pch.h"
// shadingway/src/domain/surface.cpp

#include "surface.h"

namespace shadingway::domain {

const char* surface_kind_name(SurfaceKind k) {
    switch (k) {
        case SurfaceKind::Texture: return "texture";
        case SurfaceKind::Uniform: return "uniform";
    }
    return "unknown";
}

Surface::Surface(std::string name, SurfaceKind kind)
    : name_(std::move(name)), kind_(kind) {}

void Surface::note_capture(uint64_t frame) {
    ++capture_.copy_count;
    capture_.last_capture_frame = frame;
    capture_.last_error.clear();
}

void Surface::note_capture_error(uint64_t frame, std::string error) {
    capture_.last_capture_frame = frame;
    capture_.last_error = std::move(error);
}

void Surface::set_bound(uint64_t reshade_resource_id, uint64_t frame) {
    publication_.bound = true;
    publication_.reshade_resource_id = reshade_resource_id;
    publication_.last_bound_frame = frame;
}

void Surface::set_unbound() {
    publication_.bound = false;
    publication_.reshade_resource_id = 0;
}

} // namespace shadingway::domain
