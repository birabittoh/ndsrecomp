// companion.cpp -- see companion.h.

#include "companion.h"

#include <rcomp/rcomp.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

#if defined(NDS_HAVE_SDL3)
#include <SDL3/SDL.h>
#elif defined(NDS_HAVE_SDL2)
#include <SDL.h>
#endif

#include "close_prompt.h"
#include "io.h"
#include "screenshot.h"
#include "title_save.h"

#if !defined(_WIN32) && !defined(__SWITCH__)
#include "update/http.h"
#endif

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kSection = "Companion";
constexpr const char* kAccountKey = "companion.account";
constexpr const char* kCloudKey = "companion.cloud";
// Unpairing takes a second press within this time.
constexpr auto kConfirmTime = std::chrono::seconds(3);
// The code shows at most this long, so a pairing left alone does not keep
// covering the game.
constexpr auto kQrTime = std::chrono::minutes(5);
// The pairing link is short (the server's URL and a code): version 10 is
// plenty.
constexpr int kQrMax = 57;
// The phone browses on the same device: there is nothing to scan.
#if defined(__ANDROID__)
constexpr bool kOpenHere = true;
#else
constexpr bool kOpenHere = false;
#endif

struct State {
    std::mutex mutex;
    bool started = false;
    rcomp_pair_info pair{};
    bool paired = false;
    std::array<char, 96> label{};
    Clock::time_point confirm_until{};
    Clock::time_point qr_since{};
    bool qr_hidden = true;
    bool opened = false;  // the link went to the browser
    std::string qr_text;
    std::vector<uint8_t> qr;
    int qr_size = 0;
};

State& state() {
    static State s;
    return s;
}

bool is(const NdsMenuItem* item, const char* key) {
    return item && item->key && std::strcmp(item->key, key) == 0;
}

std::string fit(const std::string& text, size_t width) {
    if (text.size() <= width) return text;
    return text.substr(0, width - 1) + "~";
}

const char* platform() {
#if defined(__ANDROID__)
    return "android-arm64";
#elif defined(_WIN32)
    return "win-amd64";
#elif defined(__APPLE__)
#if defined(__aarch64__)
    return "macos-arm64";
#else
    return "macos-amd64";
#endif
#elif defined(__SWITCH__)
    return "switch-arm64";
#elif defined(__aarch64__)
    return "linux-arm64";
#else
    return "linux-amd64";
#endif
}

void log_line(void*, int level, const char* message) {
    if (level < RCOMP_LOG_INFO) return;
    std::fprintf(stderr, "[companion] %s\n", message);
}

void open_url(const std::string& url) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (SDL_OpenURL(url.c_str())) return;
#endif
    std::fprintf(stderr, "[companion] could not open a browser; visit %s\n",
                 url.c_str());
}

#if !defined(_WIN32) && !defined(__SWITCH__)
// Where rcomp has no transport of its own (Android: no libcurl), the
// updater's HTTPS client carries the requests.
int post_json(void*, const char* url, const char* body, size_t len,
              char** out_body, size_t* out_len) {
    const nds::net::HttpResponse r =
        nds::net::HttpPostJson(url, std::string_view(body, len));
    *out_body = nullptr;
    *out_len = 0;
    if (!r.error.empty()) return 0;
    char* copy = static_cast<char*>(std::malloc(r.body.size() + 1));
    if (copy) {
        std::memcpy(copy, r.body.data(), r.body.size());
        copy[r.body.size()] = 0;
        *out_body = copy;
        *out_len = r.body.size();
    }
    return static_cast<int>(r.status);
}

void free_body(void*, char* body) { std::free(body); }

const rcomp_transport kHttpTransport = {post_json, free_body, nullptr};
#endif

std::atomic<NdsCompanionTick> g_tick{nullptr};

bool confirming(const State& s) {
    return s.paired && Clock::now() < s.confirm_until;
}

void refresh(State& s) {
    rcomp_pair_get(&s.pair);
    s.paired = s.pair.state == RCOMP_PAIR_PAIRED;
    const bool waiting = s.pair.state == RCOMP_PAIR_PENDING;
    if (waiting && s.pair.url[0] && s.qr_text != s.pair.url) {
        s.qr_text = s.pair.url;
        s.qr.assign(size_t(kQrMax) * kQrMax, 0);
        if (rcomp_qr_encode(s.pair.url, s.qr.data(), kQrMax, &s.qr_size) !=
            RCOMP_OK)
            s.qr_size = 0;
        if (kOpenHere && !s.opened) {
            s.opened = true;
            open_url(s.pair.url);
        }
    }
    if (!waiting) s.qr_hidden = true;
    std::string label;
    if (confirming(s))
        label = "Press again to unpair";
    else if (s.paired)
        label = "Unpair (" + fit(s.pair.user_name, 18) + ")";
    else if (waiting && !s.pair.url[0])
        label = "Pairing: asking the server";
    else if (waiting && kOpenHere)
        label = "Pairing: see the browser";
    else if (waiting)
        label = std::string("Pair here (") + s.pair.code + ")";
    else if (s.pair.state == RCOMP_PAIR_EXPIRED ||
             s.pair.state == RCOMP_PAIR_ERROR)
        label = "Pairing failed: press to try again";
    else
        label = "Pair with the companion app";
    std::snprintf(s.label.data(), s.label.size(), "%s", label.c_str());
}

// ---- Screenshots ----------------------------------------------------------

// Frontend thread, once per host frame: hands the client the frame it asked
// for (screenshot.h).
void serve_shots() {
    static bool waiting = false;
    if (waiting) return;
    int kind = 0;
    char trigger_text[128], caption_text[256], variant_text[32];
    if (rcomp_poll_capture_request_ex(&kind, trigger_text, sizeof trigger_text,
                                      caption_text, sizeof caption_text,
                                      variant_text, sizeof variant_text) != 1)
        return;
    waiting = true;
    nds_screenshot_capture([kind, trigger = std::string(trigger_text),
                            caption = std::string(caption_text),
                            variant = std::string(variant_text)](
                               const std::shared_ptr<const NdsScreenshot>& shot) {
        waiting = false;
        const int w = int(shot->width), h = int(shot->height);
        const char* var = variant.empty() ? nullptr : variant.c_str();
        // Without a UI of its own it goes as one picture: no layer to show
        // or hide.
        const int rc =
            shot->ui.empty()
                ? rcomp_submit_screenshot_rgba_ex(
                      shot->game.data(), w, h, w * 4, kind, trigger.c_str(),
                      caption.c_str(), var)
                : rcomp_submit_screenshot_layers(
                      shot->game.data(), w * 4, shot->ui.data(), w * 4, w, h,
                      kind, trigger.c_str(), caption.c_str(), var);
        std::fprintf(stderr, "[companion] screenshot %s, %dx%d, %s (%d)\n",
                     trigger.c_str(), w, h,
                     shot->native ? "native"
                                  : shot->ui.empty() ? "no UI" : "with UI",
                     rc);
    });
}

// ---- Cloud save --------------------------------------------------------------

struct Cloud {
    std::mutex mutex;
    bool enabled = false;
    std::vector<uint8_t> image;  // the save file as last loaded or written
    uint64_t seq = 0, pushed = 0;
    bool reported = false;       // the client was told what is here
    std::array<char, 96> label{};
    Clock::time_point confirm_until{};
    bool install_req = false;
    int64_t asked_rev = 0;       // the server save last asked about, 0 none
    bool answered = false;       // and whether the player chose
    rcomp_save_status status{};
};

Cloud& cloud() {
    static Cloud c;
    return c;
}

std::atomic<NdsCompanionSaveGate> g_save_gate{nullptr};
std::atomic<NdsCompanionSavePrompter> g_save_prompter{nullptr};

// The question's answer: set by the prompt, taken by cloud_tick.
enum class Answer { None, Load, Keep };
std::atomic<Answer> g_save_answer{Answer::None};

// When the save file was written, Unix seconds; 0 when unknown.
int64_t save_file_time() {
    const char* path = nds_io_cartridge_save_path();
    std::error_code ec;
    if (!path || !*path) return 0;
    const auto t = std::filesystem::last_write_time(path, ec);
    if (ec) return 0;
    const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        t - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

std::string fill(const char* pattern, const char* name) {
    std::string text = pattern;
    const size_t at = text.find("{}");
    if (at != std::string::npos) text.replace(at, 2, fit(name && *name ? name : "another device", 18));
    return text;
}

void cloud_label(Cloud& c) {
    std::string label;
    const rcomp_save_status& st = c.status;
    switch (st.state) {
    case RCOMP_SAVE_CHECKING: label = "Cloud save: checking"; break;
    case RCOMP_SAVE_SYNCED: label = "Cloud save: up to date"; break;
    case RCOMP_SAVE_UPLOADING: label = "Cloud save: waiting to upload"; break;
    case RCOMP_SAVE_NEWER:
        label = Clock::now() < c.confirm_until ? std::string("Press again: unsaved play is lost")
                                               : fill("Load the cloud save ({})", st.device_name);
        break;
    case RCOMP_SAVE_ELSEWHERE: label = fill("Cloud save: playing on {}", st.device_name); break;
    case RCOMP_SAVE_LOCKED: label = "Cloud save: off, the game is open twice"; break;
    case RCOMP_SAVE_UNAVAILABLE: label = "Cloud save: not on this server"; break;
    default: label = "Cloud save: after pairing"; break;
    }
    std::snprintf(c.label.data(), c.label.size(), "%s", label.c_str());
}

// Writes the server's save as the cartridge save and resets the console, so
// the game boots with it. Frontend thread, like an imported save.
void cloud_install() {
    size_t len = 0;
    if (rcomp_save_take(nullptr, 0, &len) != RCOMP_ERR_LIMIT || !len) return;
    std::vector<uint8_t> data(len);
    if (rcomp_save_take(data.data(), data.size(), &len) != 1) return;
    std::string error;
    if (!nds_io_replace_cartridge_save(data.data(), static_cast<uint32_t>(len), &error)) {
        std::fprintf(stderr, "[companion] cloud save not installed: %s\n", error.c_str());
        return;
    }
    std::fprintf(stderr, "[companion] installed the cloud save (%zu bytes), resetting\n", len);
    nds_title_request_reset();
}

// Asks which save to play. False when another prompt is up.
bool cloud_ask(const rcomp_save_status& st) {
    NdsCompanionOtherSave save;
    save.device = st.device_name[0] ? fit(st.device_name, 18) : std::string();
    save.cloud_at = st.saved_at;
    save.local_at = st.local_at;
    save.has_local = st.local_at != 0;
    save.older = st.local_newer != 0;
    NdsClosePrompt prompt;
    if (const NdsCompanionSavePrompter fill_in = g_save_prompter.load()) fill_in(save, &prompt);
    if (prompt.lines.empty())
        prompt.lines.push_back(save.older ? "The cloud save is older than the one on this device. Load it?"
                                          : "There is a newer save in the cloud. Load it?");
    g_save_answer.store(Answer::None);
    if (!nds_close_prompt_ask(prompt, [] { g_save_answer.store(Answer::Load); },
                              [] { g_save_answer.store(Answer::Keep); }))
        return false;
    std::fprintf(stderr, "[companion] asking about cloud save %lld, %s than this one\n",
                 static_cast<long long>(st.rev), save.older ? "older" : "newer");
    return true;
}

// Once per host frame, frontend thread.
void cloud_tick() {
    Cloud& c = cloud();
    bool install = false, ask = false;
    rcomp_save_status asked{};
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (!c.enabled) return;
        // The file is loaded before the first frame: none seen by then is none.
        if (!c.reported) {
            if (c.seq == 0 && rcomp_save_set_local(nullptr, 0, 0) == RCOMP_OK) c.reported = true;
            else if (c.seq) c.pushed = 0;
        }
        if (c.seq && c.pushed != c.seq &&
            rcomp_save_set_local(c.image.data(), c.image.size(), save_file_time()) == RCOMP_OK) {
            c.pushed = c.seq;
            c.reported = true;
        }
        rcomp_save_get_status(&c.status);
        if (c.status.state == RCOMP_SAVE_NEWER) {
            const Answer answer = g_save_answer.exchange(Answer::None);
            // An answer is for the save asked about: another came meanwhile.
            if (answer != Answer::None && c.asked_rev == c.status.rev) {
                c.answered = true;
                if (answer == Answer::Load) {
                    install = true;
                } else {
                    const int rc = rcomp_save_keep();
                    std::fprintf(stderr, "[companion] keeping this save (%d)\n", rc);
                }
            }
            install = install || c.install_req;
            const NdsCompanionSaveGate gate = g_save_gate.load();
            // Asked again after a close request took the question's place.
            ask = !install && !(c.answered && c.asked_rev == c.status.rev) &&
                  !nds_close_prompt_active() && gate && gate();
            asked = c.status;
        }
        c.install_req = false;
        cloud_label(c);
    }
    if (install) cloud_install();
    if (ask && cloud_ask(asked)) {
        std::lock_guard<std::mutex> lock(c.mutex);
        c.asked_rev = asked.rev;
        c.answered = false;
    }
}
}  // namespace

void nds_companion_start(const NdsCompanionConfig& config) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.started) return;
    if (config.server_url.empty() || config.game_id.empty()) {
        std::fprintf(stderr, "[companion] off: no [companion] server_url and "
                             "game_id\n");
        return;
    }
    const std::filesystem::path dir =
        std::filesystem::path(config.data_dir) / "companion";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string data_dir = dir.string();
    rcomp_config c{};
    c.struct_size = sizeof c;
    c.server_url = config.server_url.c_str();
    c.game_id = config.game_id.c_str();
    c.game_version = config.game_version.empty() ? "dev"
                                                 : config.game_version.c_str();
    c.platform = platform();
    c.data_dir = data_dir.c_str();
    c.log = log_line;
#if !defined(_WIN32) && !defined(__SWITCH__)
    if (!rcomp_builtin_transport()) c.transport = &kHttpTransport;
#endif
    const int rc = rcomp_init(&c);
    if (rc != RCOMP_OK) {
        std::fprintf(stderr, "[companion] could not start (%d)\n", rc);
        return;
    }
    s.started = true;
    {
        Cloud& c = cloud();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.enabled = config.cloud_save;
        cloud_label(c);
    }
    refresh(s);
    std::fprintf(stderr, "[companion] %s, game %s, %s\n",
                 config.server_url.c_str(), config.game_id.c_str(),
                 s.paired ? "paired" : "not paired");
}

void nds_companion_stop() {
    State& s = state();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.started) return;
        s.started = false;
    }
    {
        // A save not handed over yet goes up in the client's final flush.
        Cloud& c = cloud();
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.enabled && c.reported && c.seq && c.pushed != c.seq &&
            rcomp_save_set_local(c.image.data(), c.image.size(), save_file_time()) == RCOMP_OK)
            c.pushed = c.seq;
    }
    rcomp_shutdown();
}

bool nds_companion_available() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.started;
}

void nds_companion_menu_append_items(std::vector<NdsMenuItem>* items) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.started) return;
    refresh(s);
    NdsMenuItem account{};
    account.key = kAccountKey;
    account.section = kSection;
    account.label = s.label.data();
    account.description =
        "Your progress and where you are, on your phone. Nothing is sent "
        "before pairing.";
    account.type = NdsMenuItemType::Action;
    items->push_back(account);
    Cloud& c = cloud();
    std::lock_guard<std::mutex> cloud_lock(c.mutex);
    if (!c.enabled) return;
    NdsMenuItem save{};
    save.key = kCloudKey;
    save.section = kSection;
    save.label = c.label.data();
    save.description =
        "Your save on the companion server: the game starts from the latest "
        "one, whichever device made it.";
    save.type = NdsMenuItemType::Action;
    items->push_back(save);
}

bool nds_companion_menu_owns(const NdsMenuItem* item) {
    return item && item->key && std::strncmp(item->key, "companion.", 10) == 0;
}

int nds_companion_menu_run_action(const NdsMenuItem* item) {
    if (is(item, kCloudKey)) {
        Cloud& c = cloud();
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.status.state != RCOMP_SAVE_NEWER) return 0;
        // Installing resets the game: a second press, as unpairing.
        if (Clock::now() < c.confirm_until) {
            c.confirm_until = {};
            c.install_req = true;
        } else {
            c.confirm_until = Clock::now() + kConfirmTime;
        }
        cloud_label(c);
        return 0;
    }
    if (!is(item, kAccountKey)) return 0;
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.started) return 0;
    refresh(s);
    if (s.paired) {
        if (!confirming(s)) {
            s.confirm_until = Clock::now() + kConfirmTime;
        } else {
            s.confirm_until = {};
            rcomp_unpair();
            std::fprintf(stderr, "[companion] unpaired\n");
        }
    } else if (s.pair.state == RCOMP_PAIR_PENDING) {
        // The code is on screen: a second press pairs from this device's
        // own browser instead, and takes the code away.
        if (s.pair.url[0]) {
            s.qr_hidden = true;
            s.opened = true;
            open_url(s.pair.url);
        }
    } else {
        s.opened = false;
        s.qr_hidden = kOpenHere;
        s.qr_since = Clock::now();
        const int rc = rcomp_pair_begin();
        std::fprintf(stderr, "[companion] pairing (%d)\n", rc);
    }
    refresh(s);
    return 0;
}

int nds_companion_menu_is_enabled(const NdsMenuItem* item) {
    if (is(item, kCloudKey)) {
        Cloud& c = cloud();
        std::lock_guard<std::mutex> lock(c.mutex);
        return c.enabled && c.status.state == RCOMP_SAVE_NEWER ? 1 : 0;
    }
    return is(item, kAccountKey) && nds_companion_available() ? 1 : 0;
}

void nds_companion_menu_tick() {
    State& s = state();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.started) return;
        refresh(s);
    }
    if (const NdsCompanionTick tick = g_tick.load()) tick();
    cloud_tick();
    serve_shots();
}

// Handed to the client at once once it knows what is here: a save written
// as the game closes (the close prompt's quick save) has no frame after it.
void nds_companion_save_observe(const uint8_t* image, size_t size) {
    Cloud& c = cloud();
    std::lock_guard<std::mutex> lock(c.mutex);
    c.image.assign(image, image + size);
    ++c.seq;
    if (c.enabled && c.reported &&
        rcomp_save_set_local(c.image.data(), c.image.size(), save_file_time()) == RCOMP_OK)
        c.pushed = c.seq;
}

void nds_companion_set_save_gate(NdsCompanionSaveGate gate) { g_save_gate.store(gate); }

void nds_companion_set_save_prompter(NdsCompanionSavePrompter prompter) {
    g_save_prompter.store(prompter);
}

void nds_companion_save_in_play() {
    if (!nds_companion_available()) return;
    const int rc = rcomp_save_claim();
    std::fprintf(stderr, "[companion] save in play (%d)\n", rc);
}

void nds_companion_screenshot(int kind, const char* trigger,
                              const char* caption) {
    const int rc = rcomp_request_screenshot(kind, trigger, caption);
    // Not paired (RCOMP_ERR_STATE): nobody to send it to.
    if (rc != RCOMP_OK && rc != RCOMP_ERR_STATE)
        std::fprintf(stderr, "[companion] screenshot refused (%d)\n", rc);
}

void nds_companion_set_tick(NdsCompanionTick tick) { g_tick.store(tick); }

bool nds_companion_qr_drawing() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.started && !s.qr_hidden && s.qr_size > 0 &&
           s.pair.state == RCOMP_PAIR_PENDING &&
           Clock::now() - s.qr_since < kQrTime;
}

void nds_companion_qr_hide() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.qr_hidden = true;
}

void nds_companion_qr_rects(int width, int height,
                            std::vector<NdsCompanionRect>* out) {
    if (!nds_companion_qr_drawing()) return;
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const int n = s.qr_size;
    const int quiet = 3;  // modules of white around the code
    const int span = n + 2 * quiet;
    int m = (height - 16) / span;
    if (m > 2) m = 2;  // under half the screen's height; the window scales it up
    if (m < 1) m = 1;
    const int size = span * m;
    const int x0 = width - size - 8 > 0 ? width - size - 8 : 0;
    const int y0 = (height - size) / 2 > 0 ? (height - size) / 2 : 0;
    out->push_back({x0 - 1, y0 - 1, size + 2, size + 2, 0xFF000000u});
    out->push_back({x0, y0, size, size, 0xFFFFFFFFu});
    const int ox = x0 + quiet * m, oy = y0 + quiet * m;
    for (int y = 0; y < n; ++y) {
        int x = 0;
        while (x < n) {
            if (!s.qr[size_t(y) * n + x]) {
                ++x;
                continue;
            }
            int end = x;
            while (end < n && s.qr[size_t(y) * n + end]) ++end;
            out->push_back({ox + x * m, oy + y * m, (end - x) * m, m,
                            0xFF000000u});
            x = end;
        }
    }
}
