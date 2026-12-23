// screenshot.cpp -- see screenshot.h.

#include "screenshot.h"

#include <miniz.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <future>
#include <utility>

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

#include "gpu2d.h"
#if defined(NDS_HAVE_COMPUTE_RENDERER)
#include "melonds_compute/ComputeHost.h"
#endif

namespace {

// Frames to wait for the presenter before taking the native screens (the GL
// host never answers).
constexpr int kCaptureWait = 30;
// The flash: full for a moment, then fading out.
constexpr int64_t kFlashHoldMs = 80, kFlashFadeMs = 320;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::atomic<int64_t> g_flash_start{0};  // now_ms(); 0 = none

struct State {
    std::vector<NdsScreenshotReady> waiting;
    bool capturing = false;
    int frames = 0;
    bool saving = false;  // the player's shot waits for its frame
    std::filesystem::path directory;
    std::vector<std::future<std::string>> files;  // each gives its notice
};

State& state() {
    static State s;
    return s;
}

// Both screens, top over bottom, as the DS shows them; black without one.
void native_screens(NdsScreenshot* shot) {
    shot->width = 256;
    shot->height = 384;
    shot->native = true;
    shot->ui.clear();
    shot->game.assign(256u * 384u * 4u, 0);
    for (int screen = 0; screen < 2; ++screen) {
        const uint32_t* fb = nds_gpu2d_framebuffer(screen);
        if (!fb) continue;
        uint8_t* out = shot->game.data() + size_t(screen) * 256u * 192u * 4u;
        for (size_t i = 0; i < 256u * 192u; ++i) {
            out[4 * i] = static_cast<uint8_t>(fb[i] >> 16);
            out[4 * i + 1] = static_cast<uint8_t>(fb[i] >> 8);
            out[4 * i + 2] = static_cast<uint8_t>(fb[i]);
            out[4 * i + 3] = 255;
        }
    }
}

// The UI over the game, as RGB8.
std::vector<uint8_t> flatten(const NdsScreenshot& shot) {
    const size_t count = size_t(shot.width) * shot.height;
    std::vector<uint8_t> rgb(count * 3u);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* game = shot.game.data() + 4 * i;
        const uint8_t* ui = shot.ui.empty() ? nullptr : shot.ui.data() + 4 * i;
        const uint32_t a = ui ? ui[3] : 0u;
        for (size_t c = 0; c < 3; ++c)
            rgb[3 * i + c] = a == 0u ? game[c]
                : static_cast<uint8_t>(
                      (ui[c] * a + game[c] * (255u - a) + 127u) / 255u);
    }
    return rgb;
}

// A name for a shot's files: the time, numbered when the last shot had the
// same, so that a shot's files share one.
std::string timestamp() {
    const std::time_t now = std::chrono::system_clock::to_time_t(
        std::chrono::system_clock::now());
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%d_%H-%M-%S", &local);
    static std::string last;
    static int count = 0;
    count = last == text ? count + 1 : 1;
    last = text;
    return count > 1 ? last + "_" + std::to_string(count) : last;
}

#if defined(__ANDROID__)
// The activity's saveScreenshot(String, byte[]) -> String: the folder the
// file went to, null when it could not be written.
std::string write_file(const std::filesystem::path&, const std::string& name,
                       const void* png, size_t size) {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (!env || env->PushLocalFrame(8) != 0) return "";
    std::string folder;
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    jclass cls = activity ? env->GetObjectClass(activity) : nullptr;
    jmethodID method =
        cls ? env->GetMethodID(cls, "saveScreenshot",
                               "(Ljava/lang/String;[B)Ljava/lang/String;")
            : nullptr;
    jbyteArray bytes =
        method ? env->NewByteArray(static_cast<jsize>(size)) : nullptr;
    if (bytes) {
        env->SetByteArrayRegion(bytes, 0, static_cast<jsize>(size),
                                static_cast<const jbyte*>(png));
        jstring file = env->NewStringUTF((name + ".png").c_str());
        auto result = static_cast<jstring>(
            env->CallObjectMethod(activity, method, file, bytes));
        if (!env->ExceptionCheck() && result) {
            if (const char* text = env->GetStringUTFChars(result, nullptr)) {
                folder = text;
                env->ReleaseStringUTFChars(result, text);
            }
        }
    }
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        folder.clear();
    }
    env->PopLocalFrame(nullptr);
    return folder;
}
#else
std::string write_file(const std::filesystem::path& directory,
                       const std::string& name, const void* png, size_t size) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    std::filesystem::path path = directory / (name + ".png");
    for (int n = 2; std::filesystem::exists(path, ec); ++n)
        path = directory / (name + "_" + std::to_string(n) + ".png");
    std::ofstream file(path, std::ios::binary);
    file.write(static_cast<const char*>(png),
               static_cast<std::streamsize>(size));
    file.close();
    if (!file) {
        std::filesystem::remove(path, ec);
        return "";
    }
    return "screenshots";
}
#endif

// One PNG of `channels` bytes a pixel; false when it could not be written.
bool save_png(const std::filesystem::path& directory, const std::string& name,
              const std::vector<uint8_t>& pixels, const NdsScreenshot& shot,
              int channels) {
    size_t size = 0;
    void* png = tdefl_write_image_to_png_file_in_memory(
        pixels.data(), static_cast<int>(shot.width),
        static_cast<int>(shot.height), channels, &size);
    const std::string folder =
        png ? write_file(directory, name, png, size) : std::string();
    mz_free(png);
    if (folder.empty()) {
        std::fprintf(stderr, "[screenshot] could not save %s.png\n",
                     name.c_str());
        return false;
    }
    std::fprintf(stderr, "[screenshot] %s.png, %ux%u%s, in %s\n", name.c_str(),
                 shot.width, shot.height, shot.native ? " (native)" : "",
                 folder.c_str());
    return true;
}

// Worker thread. Returns the notice, "" when saved.
std::string save(const std::shared_ptr<const NdsScreenshot>& shot,
                 const std::filesystem::path& directory,
                 const std::string& name) {
    bool ok = save_png(directory, name, flatten(*shot), *shot, 3);
    if (!shot->ui.empty()) {
        ok &= save_png(directory, name + "_game", shot->game, *shot, 4);
        ok &= save_png(directory, name + "_ui", shot->ui, *shot, 4);
    }
    return ok ? "" : "Could not save the screenshot";
}

void deliver(State& s, NdsScreenshot&& shot) {
    const auto shared = std::make_shared<const NdsScreenshot>(std::move(shot));
    s.capturing = false;
    const std::vector<NdsScreenshotReady> waiting = std::move(s.waiting);
    s.waiting.clear();
    for (const NdsScreenshotReady& ready : waiting) ready(shared);
}

void serve_capture(State& s) {
    if (s.waiting.empty()) return;
    if (!s.capturing) {
        s.capturing = true;
        s.frames = 0;
        g_flash_start.store(0);  // not in this picture
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        nds_compute_host_request_capture();
#endif
        return;
    }
    NdsScreenshot shot;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (nds_compute_host_take_capture(shot.game, shot.ui, shot.width,
                                      shot.height) &&
        shot.width && shot.height) {
        // A frame without a UI of its own (no HD 3D to split, nothing in
        // front of it) is one picture.
        bool has_ui = false;
        for (size_t i = 3; i < shot.ui.size() && !has_ui; i += 4)
            has_ui = shot.ui[i] != 0;
        if (!has_ui) shot.ui.clear();
        deliver(s, std::move(shot));
        return;
    }
#endif
    if (++s.frames < kCaptureWait) return;
    native_screens(&shot);
    deliver(s, std::move(shot));
}

}  // namespace

void nds_screenshot_capture(NdsScreenshotReady ready) {
    state().waiting.push_back(std::move(ready));
}

void nds_screenshot_set_directory(const std::filesystem::path& directory) {
    state().directory = directory;
}

void nds_screenshot_save() {
    State& s = state();
    if (s.saving) return;
    s.saving = true;
    nds_screenshot_capture([](const std::shared_ptr<const NdsScreenshot>& shot) {
        State& st = state();
        st.saving = false;
        g_flash_start.store(now_ms());
        st.files.push_back(std::async(std::launch::async, save, shot,
                                      st.directory, timestamp()));
    });
}

std::string nds_screenshot_tick() {
    State& s = state();
    serve_capture(s);
    if (!s.waiting.empty()) return "";
    for (auto it = s.files.begin(); it != s.files.end(); ++it) {
        if (it->wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            continue;
        const std::string notice = it->get();
        s.files.erase(it);
        return notice;
    }
    return "";
}

unsigned nds_screenshot_flash() {
    const int64_t start = g_flash_start.load();
    if (!start) return 0;
    const int64_t fading =
        std::max<int64_t>(now_ms() - start - kFlashHoldMs, 0);
    if (fading >= kFlashFadeMs) return 0;
    return static_cast<unsigned>(255 * (kFlashFadeMs - fading) / kFlashFadeMs);
}

void nds_screenshot_finish() {
    State& s = state();
    for (std::future<std::string>& file : s.files) file.wait();
    s.files.clear();
}
