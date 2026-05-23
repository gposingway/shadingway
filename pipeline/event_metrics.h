// shadingway/pipeline/event_metrics.h
//
// Per-handler cycle accounting for the ReShade event dispatch path. A
// `ScopedTimer` at the top of each instrumented handler records its full
// duration (including the master-kill-switch early-exit) into a global
// per-category accumulator. The diff between "g_enabled=true" and
// "g_enabled=false" totals tells you exactly what each handler costs.
//
// Designed for low overhead:
//   * One `std::chrono::steady_clock::now()` call at entry, one at exit
//     (~10-20 ns each on Windows, backed by QueryPerformanceCounter)
//   * Two relaxed atomic fetch_adds per call (~3-5 ns each)
// Total: ~30-50 ns per measured call. At ~20K events/frame that's roughly
// 0.6 ms/frame of measurement overhead - acceptable for a diagnostic mode
// that ships always-on. The HTTP API endpoint can reset counters between
// samples.
//
// The category list deliberately mirrors the ReShade event names, so the
// API output reads naturally.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace shadingway::pipeline::metrics
{

    enum class Category : uint8_t
    {
        InitPipeline,
        DestroyPipeline,
        BindPipeline,
        BindRenderTargets,
        BindViewports,
        BindScissorRects,
        BindPipelineStates,
        PushDescriptors,
        UpdateDescriptorTables,
        CopyDescriptorTables,
        BindDescriptorTables,
        Draw,
        DrawIndexed,
        DrawIndirect,
        Dispatch,
        Present,
        UiBypassTrigger,
        MapBufferRegion,
        UnmapBufferRegion,
        UpdateBufferRegion,
        InitCommandList,
        DestroyCommandList,
        ResetCommandList,
        Count
    };

    inline constexpr std::size_t kCategoryCount = static_cast<std::size_t>(Category::Count);

    const char *category_name(Category c);

    // Atomic accumulator per category. `total_ns` overflows after ~584 years so
    // we don't worry about it; resetting between samples is the standard usage.
    struct CategoryAccumulator
    {
        std::atomic<uint64_t> calls{0};
        std::atomic<uint64_t> total_ns{0};
    };

    struct CategorySnapshot
    {
        Category category;
        uint64_t calls;
        uint64_t total_ns;
        uint64_t mean_ns; // 0 when calls==0
    };

    void note_call(Category c, uint64_t ns);
    void reset_all();
    CategorySnapshot snapshot(Category c);

    // RAII timer. Place at the top of the instrumented function body -
    // measurement includes the master-kill early-exit path so the "disabled"
    // totals reveal the irreducible cost of the gating itself.
    class ScopedTimer
    {
    public:
        explicit ScopedTimer(Category c) noexcept
            : cat_(c), start_(std::chrono::steady_clock::now()) {}
        ~ScopedTimer() noexcept
        {
            const auto end = std::chrono::steady_clock::now();
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start_).count();
            note_call(cat_, static_cast<uint64_t>(ns));
        }
        ScopedTimer(const ScopedTimer &) = delete;
        ScopedTimer &operator=(const ScopedTimer &) = delete;

    private:
        Category cat_;
        std::chrono::steady_clock::time_point start_;
    };

} // namespace shadingway::pipeline::metrics
