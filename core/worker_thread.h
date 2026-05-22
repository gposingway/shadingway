// shadingway/core/worker_thread.h
//
// Base class for managed background worker threads. Each concrete worker (e.g.,
// DiagnosticsWorker, HashComputer in later phases) inherits and implements
// run_loop(). start() launches the thread; stop() signals exit and joins.
//
// IMPORTANT: workers must NOT be started from DllMain (Windows loader lock).
// The addon spawns them lazily from the first init_device event.

#pragma once

#include <atomic>
#include <string>
#include <thread>

namespace shadingway::core {

class WorkerThread {
public:
    explicit WorkerThread(std::string name);
    virtual ~WorkerThread();

    WorkerThread(const WorkerThread&) = delete;
    WorkerThread& operator=(const WorkerThread&) = delete;

    void start();
    void stop();

    bool running() const { return running_.load(std::memory_order_acquire); }
    const std::string& name() const { return name_; }

protected:
    // Subclasses implement: poll the queue, do work, return when stop_requested()
    // becomes true. Implementations should call stop_requested() inside their
    // loop and exit promptly.
    virtual void run_loop() = 0;

    // Hook invoked from stop() after stop_requested_ is set but BEFORE the
    // join. Subclasses with run_loop()s that block on external waits (e.g.,
    // an HTTP server::listen()) override this to signal their wait to abort.
    // Default: no-op (sufficient for queue-driven workers that already poll
    // stop_requested()).
    virtual void on_stop_requested() {}

    bool stop_requested() const { return stop_requested_.load(std::memory_order_acquire); }

private:
    void thread_main();

    std::string name_;
    std::thread thread_;
    std::atomic<bool> running_;
    std::atomic<bool> stop_requested_;
};

} // namespace shadingway::core
