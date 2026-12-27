// status_icon.cpp -- see status_icon.h.

#include "status_icon.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace {

std::mutex g_mutex;
uint32_t g_pixels[kNdsStatusIconPixels];  // under g_mutex
std::atomic<int64_t> g_until_ms{INT64_MIN};

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

void nds_status_icon_show(const uint32_t* argb, int show_ms) {
    if (!argb) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    std::copy(argb, argb + kNdsStatusIconPixels, g_pixels);
    g_until_ms.store(NowMs() + show_ms, std::memory_order_release);
}

bool nds_status_icon_shown() {
    return NowMs() < g_until_ms.load(std::memory_order_acquire);
}

bool nds_status_icon_pixels(uint32_t out[kNdsStatusIconPixels]) {
    if (!nds_status_icon_shown()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    std::copy(g_pixels, g_pixels + kNdsStatusIconPixels, out);
    return true;
}
