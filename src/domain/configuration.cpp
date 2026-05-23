// shadingway/src/domain/configuration.cpp

#include "pch.h"

#include "configuration.h"

namespace shadingway::domain {

const char* publishing_mode_override_name(PublishingModeOverride o) {
    switch (o) {
        case PublishingModeOverride::Auto:        return "auto";
        case PublishingModeOverride::Disabled:    return "disabled";
        case PublishingModeOverride::Standalone:  return "standalone";
        case PublishingModeOverride::Cooperative: return "cooperative";
    }
    return "auto";
}

PublishingModeOverride parse_publishing_mode_override(const std::string& s) {
    if (s == "disabled")    return PublishingModeOverride::Disabled;
    if (s == "standalone")  return PublishingModeOverride::Standalone;
    if (s == "cooperative") return PublishingModeOverride::Cooperative;
    return PublishingModeOverride::Auto;
}

} // namespace shadingway::domain
