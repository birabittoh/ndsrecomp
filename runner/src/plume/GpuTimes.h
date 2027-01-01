// GPL-3.0-or-later; see THIRD_PARTY_ATTRIBUTION.md.
//
// GPU time per pass, for finding out what a slow GPU spends its frame on.
// NDS_GPU_TIMES=1 logs the averages every ten seconds.
#pragma once

#include "plume_render_interface.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

inline bool nds_gpu_times_on() {
    static const bool on = [] {
        const char* v = std::getenv("NDS_GPU_TIMES");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

// The timestamps of one command list, read once its fence has signalled.
class NdsGpuStamps {
public:
    static constexpr uint32_t kMax = 4;
    // The Switch driver we link (mesa-switch 0ff52079) reports a period of 1 ns,
    // but the Tegra X1 timer runs at 19.2 MHz against a 31.25 MHz reference.
    // mesa-switch 7b1eb231 corrects it: back to 1 once the driver has that.
#if defined(__SWITCH__)
    static constexpr double kScale = 31.25 / 19.2;
#else
    static constexpr double kScale = 1.0;
#endif

    void begin(plume::RenderDevice& device, plume::RenderCommandList& commands) {
        count_ = 0;
        if (!nds_gpu_times_on()) return;
        if (!pool_) pool_ = device.createQueryPool(kMax);
        if (!pool_) return;
        commands.resetQueryPool(pool_.get(), 0, kMax);
        mark(commands);
    }
    void mark(plume::RenderCommandList& commands) {
        if (pool_ && count_ < kMax) commands.writeTimestamp(pool_.get(), count_++);
    }
    // Every query has to be written for the results to be there.
    void end(plume::RenderCommandList& commands) {
        passes_ = count_ ? count_ - 1u : 0u;
        while (pool_ && count_ && count_ < kMax) mark(commands);
    }
    // After the fence. `ms` gets the time from each mark to the next one; the
    // number of them, 0 for none.
    uint32_t read(double (&ms)[kMax]) {
        const uint32_t passes = passes_;
        passes_ = 0;
        if (!pool_ || passes == 0) return 0;
        pool_->queryResults();
        const uint64_t* ns = pool_->getResults();
        for (uint32_t i = 0; i < passes; ++i)
            ms[i] = ns[i + 1] > ns[i] ? double(ns[i + 1] - ns[i]) * kScale / 1e6 : 0.0;
        return passes;
    }

private:
    std::unique_ptr<plume::RenderQueryPool> pool_;
    uint32_t count_ = 0, passes_ = 0;
};

struct NdsGpuSums {
    uint32_t frames = 0;
    double ms[NdsGpuStamps::kMax] = {};
    void add(const double (&t)[NdsGpuStamps::kMax], uint32_t passes) {
        ++frames;
        for (uint32_t i = 0; i < passes; ++i) ms[i] += t[i];
    }
    double mean(uint32_t pass) const { return frames ? ms[pass] / frames : 0.0; }
};
