// shadingway/pipeline/shader_manager.cpp

#include "pch.h"
#include "shader_manager.h"

#include "command_list_state.h"

namespace shadingway::pipeline {

ShaderManager::ShaderManager(const char* name, std::size_t reserve_capacity)
    : name_(name) {
    handle_to_hash_.reserve(reserve_capacity);
}

void ShaderManager::on_pipeline_created(uint64_t pipeline_handle, uint32_t crc32) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    handle_to_hash_[pipeline_handle] = crc32;
}

void ShaderManager::on_pipeline_destroyed(uint64_t pipeline_handle) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    handle_to_hash_.erase(pipeline_handle);
}

uint32_t ShaderManager::lookup(uint64_t pipeline_handle) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto it = handle_to_hash_.find(pipeline_handle);
    return (it == handle_to_hash_.end()) ? kUnknownHash : it->second;
}

std::size_t ShaderManager::tracked_pipeline_count() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return handle_to_hash_.size();
}

ShaderManager& pixel_shader_manager() {
    static ShaderManager mgr("pixel", 4096);
    return mgr;
}

ShaderManager& compute_shader_manager() {
    static ShaderManager mgr("compute", 1024);
    return mgr;
}

} // namespace shadingway::pipeline
