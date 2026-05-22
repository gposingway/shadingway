// shadingway/core/module_id.cpp

#include "pch.h"
#include "module_id.h"

namespace shadingway::core {

const char* module_id_string(ModuleId id) noexcept {
    switch (id) {
        case ModuleId::EventRouter:        return "event_router";
        case ModuleId::DescriptorTracking: return "descriptor_tracking";
        case ModuleId::ConstantExtraction: return "constant_extraction";
        case ModuleId::ConstantDiscovery:  return "constant_discovery";
        case ModuleId::RtCensus:           return "rt_census";
        case ModuleId::SrvCensus:          return "srv_census";
        case ModuleId::ExtractionManager:  return "extraction_manager";
        case ModuleId::Probe:              return "probe";
        case ModuleId::UiBypass:           return "ui_bypass";
        case ModuleId::StateTracking:      return "state_tracking";
        case ModuleId::ResolutionPipeline: return "resolution_pipeline";
        case ModuleId::SignatureMatching:  return "signature_matching";
        case ModuleId::_Count:             break;
    }
    return "unknown";
}

ModuleId module_id_from_string(std::string_view s) noexcept {
    if (s == "event_router")        return ModuleId::EventRouter;
    if (s == "descriptor_tracking") return ModuleId::DescriptorTracking;
    if (s == "constant_extraction") return ModuleId::ConstantExtraction;
    if (s == "constant_discovery")  return ModuleId::ConstantDiscovery;
    if (s == "rt_census")           return ModuleId::RtCensus;
    if (s == "srv_census")          return ModuleId::SrvCensus;
    if (s == "extraction_manager")  return ModuleId::ExtractionManager;
    if (s == "probe")               return ModuleId::Probe;
    if (s == "ui_bypass")           return ModuleId::UiBypass;
    if (s == "state_tracking")      return ModuleId::StateTracking;
    if (s == "resolution_pipeline") return ModuleId::ResolutionPipeline;
    if (s == "signature_matching")  return ModuleId::SignatureMatching;
    return ModuleId::_Count;
}

} // namespace shadingway::core
