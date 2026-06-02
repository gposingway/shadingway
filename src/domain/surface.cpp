#include "pch.h"
// shadingway/src/domain/surface.cpp

#include "surface.h"

namespace shadingway::domain {

Surface::Surface(std::string name)
    : name_(std::move(name)) {}

} // namespace shadingway::domain
