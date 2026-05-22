// shadingway/core/worker_thread.cpp

#include "pch.h"
#include "worker_thread.h"

#include "logging.h"

#include <format>

namespace shadingway::core {

WorkerThread::WorkerThread(std::string name)
    : name_(std::move(name))
    , running_(false)
    , stop_requested_(false) {}

WorkerThread::~WorkerThread() {
    // Defensive: subclasses should have already called stop() before destruction,
    // but if they didn't, do it here. Note: relying on this in production is
    // unsafe because the vtable for run_loop() is gone by the time ~Base runs;
    // workers must call stop() in their own destructors or in shutdown sequence.
    if (thread_.joinable()) {
        stop();
    }
}

void WorkerThread::start() {
    if (running_.load(std::memory_order_acquire)) return;
    stop_requested_.store(false, std::memory_order_release);
    thread_ = std::thread(&WorkerThread::thread_main, this);
}

void WorkerThread::stop() {
    stop_requested_.store(true, std::memory_order_release);
    on_stop_requested();
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
}

void WorkerThread::thread_main() {
    running_.store(true, std::memory_order_release);
    logging::info(std::format("WorkerThread[{}]: started", name_));
    try {
        run_loop();
    } catch (const std::exception& e) {
        logging::error(std::format("WorkerThread[{}]: terminated by exception: {}", name_, e.what()));
    } catch (...) {
        logging::error(std::format("WorkerThread[{}]: terminated by unknown exception", name_));
    }
    logging::info(std::format("WorkerThread[{}]: stopped", name_));
    running_.store(false, std::memory_order_release);
}

} // namespace shadingway::core
