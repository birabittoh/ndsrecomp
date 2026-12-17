#include "title_save.h"

#if NDS_COMPANION
#include "companion.h"
#endif

#include <atomic>
#include <cstdio>
#include <mutex>

namespace {

struct State {
    std::mutex mutex;
    bool requested = false;  // waiting for the frontend to take it
    bool busy = false;       // taken, not finished yet
    NdsTitleSaveRequest request;
};

State& state() {
    static State s;
    return s;
}

void request(NdsTitleSaveAction action, NdsTitleSaveConvert convert) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.requested || s.busy) {
        std::fprintf(stderr, "[save] %s ignored: one is already pending\n",
                     action == NdsTitleSaveAction::Import ? "import" : "export");
        return;
    }
    std::fprintf(stderr, "[save] %s requested\n",
                 action == NdsTitleSaveAction::Import ? "import" : "export");
    s.requested = true;
    s.request = {action, convert};
}

}  // namespace

void nds_title_save_import(NdsTitleSaveConvert convert) {
    request(NdsTitleSaveAction::Import, convert);
}

void nds_title_save_export() {
    request(NdsTitleSaveAction::Export, nullptr);
}

bool nds_title_save_take_request(NdsTitleSaveRequest* out) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.requested) return false;
    s.requested = false;
    s.busy = true;
    *out = s.request;
    return true;
}

void nds_title_save_finish() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.busy = false;
}

namespace {
std::atomic<bool> g_reset_requested{false};
}  // namespace

void nds_title_request_reset() {
    if (!g_reset_requested.exchange(true))
        std::fprintf(stderr, "[title] console reset requested\n");
}

bool nds_title_take_reset_request() {
    return g_reset_requested.exchange(false);
}

namespace {
std::atomic<NdsTitleSaveObserver> g_save_observer{nullptr};
}  // namespace

void nds_title_set_save_observer(NdsTitleSaveObserver observer) {
    g_save_observer.store(observer);
}

void nds_title_save_observe(const uint8_t* image, size_t size) {
#if NDS_COMPANION
    nds_companion_save_observe(image, size);
#endif
    if (const NdsTitleSaveObserver observer = g_save_observer.load())
        observer(image, size);
}
