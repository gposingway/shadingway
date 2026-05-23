#include "pch.h"
// shadingway/src/domain/session.cpp

#include "session.h"

namespace shadingway::domain {

const char* activity_name(Activity a) {
    switch (a) {
        case Activity::Bootstrapping: return "bootstrapping";
        case Activity::Discovering:   return "discovering";
        case Activity::Steady:        return "steady";
    }
    return "unknown";
}

const char* publishing_mode_name(PublishingMode m) {
    switch (m) {
        case PublishingMode::Disabled:    return "disabled";
        case PublishingMode::Standalone:  return "standalone";
        case PublishingMode::Cooperative: return "cooperative";
    }
    return "unknown";
}

const char* training_lifecycle_name(TrainingLifecycle l) {
    switch (l) {
        case TrainingLifecycle::Initialized: return "initialized";
        case TrainingLifecycle::Operational: return "operational";
        case TrainingLifecycle::Validated:   return "validated";
    }
    return "unknown";
}

} // namespace shadingway::domain
