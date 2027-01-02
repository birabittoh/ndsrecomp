// platform.cpp -- the Nintendo Switch build's process entry and the libnx
// behaviour the runner cannot live with.
//
// GPL-3.0-or-later; see ../../THIRD_PARTY_ATTRIBUTION.md.
//
// - main(): logging, arguments, then the runner on a 64 MB stack.
// - __wrap_pthread_create: libnx gives a thread 128 KB of stack. The emulation
//   nests deeply on one of them (cpu_render_handoff.cpp): 8 MB, as on Linux.
// - __wrap_rename: Horizon refuses to rename onto an existing file, which is
//   how every save, setting and cache file is replaced.

#include "platform.h"

#if defined(NDS_COMPANION)
#include "../companion.h"
#endif
#include "../frontend.h"
#include "../gpu2d.h"
#include "../gpu3d.h"
#include "../io.h"
#if NDS_ONLINE
#include "../net/online_lobby.h"
#endif
#include "../progress.h"
#include "../spu.h"
#include "../title_progress.h"
#include "../wifi_net.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <dirent.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>

namespace {
std::mutex g_detached_lock;
std::vector<pthread_t> g_detached;
}  // namespace

extern "C" {
int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*),
                          void*);
int __real_rename(const char*, const char*);

int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                          void* (*entry)(void*), void* arg) {
    if (attr) return __real_pthread_create(thread, attr, entry, arg);
    pthread_attr_t deep;
    pthread_attr_init(&deep);
    pthread_attr_setstacksize(&deep, 8 * 1024 * 1024);
    const int rc = __real_pthread_create(thread, &deep, entry, arg);
    pthread_attr_destroy(&deep);
    return rc;
}

// libnx has no detach: it returns an error, which std::thread::detach() turns
// into an exception. Kept here instead, for join_detached() to free at the end.
int __wrap_pthread_detach(pthread_t thread) {
    const std::lock_guard<std::mutex> hold(g_detached_lock);
    g_detached.push_back(thread);
    return 0;
}

// Not atomic, so the old file is moved aside first and only deleted once the
// new one is in place: whatever interrupts this, one whole copy is on the card
// (main() puts a stranded save's copy back, restore_replaced_files).
int __wrap_rename(const char* from, const char* to) {
    struct stat source, target;
    if (stat(from, &source) != 0 || S_ISDIR(source.st_mode) ||
        stat(to, &target) != 0 || S_ISDIR(target.st_mode))
        return __real_rename(from, to);
    const std::string aside = std::string(to) + ".replaced";
    unlink(aside.c_str());
    if (__real_rename(to, aside.c_str()) != 0) return -1;
    if (__real_rename(from, to) != 0) {
        const int saved = errno;
        __real_rename(aside.c_str(), to);
        errno = saved;
        return -1;
    }
    unlink(aside.c_str());
    return 0;
}
}

// The log is buffered, and neither abort() nor a crash would write out its
// end, the part that says what went wrong. Addresses are offsets into the
// build's nds_runner file, for aarch64-none-elf-addr2line -e.
extern "C" {
void __real_abort() __attribute__((noreturn));
void __wrap_abort() __attribute__((noreturn));

alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
}

namespace {
void log_address(const char* what, u64 address) {
    // The code is one mapping that starts at the file's offset 0. (__start__
    // is an absolute 0, not the load address.)
    static const MemoryInfo code = [] {
        MemoryInfo info{};
        u32 page;
        svcQueryMemory(&info, &page, reinterpret_cast<u64>(&log_address));
        return info;
    }();
    const u64 base = code.addr;
    if (address >= base && address < base + code.size)
        std::fprintf(stderr, "[crash] %s nds_runner+0x%llx\n", what,
                     (unsigned long long)(address - base));
    else
        std::fprintf(stderr, "[crash] %s 0x%llx\n", what,
                     (unsigned long long)address);
}

bool readable(u64 address) {
    MemoryInfo info;
    u32 page;
    return (address & 7) == 0 &&
           R_SUCCEEDED(svcQueryMemory(&info, &page, address)) &&
           (info.perm & Perm_R) && address + 16 <= info.addr + info.size;
}

void log_frames(u64 frame) {
    for (int i = 0; i < 24 && frame && readable(frame); ++i) {
        const u64* record = reinterpret_cast<const u64*>(frame);
        if (!record[1]) break;
        log_address("  from", record[1]);
        if (record[0] <= frame) break;
        frame = record[0];
    }
}
}  // namespace

extern "C" void __wrap_abort() {
    std::fprintf(stderr, "[crash] abort()\n");
    log_frames(reinterpret_cast<u64>(__builtin_frame_address(0)));
    std::fflush(stderr);
    __real_abort();
}

extern "C" void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    std::fprintf(stderr, "[crash] exception 0x%x, address 0x%llx\n",
                 ctx->error_desc, (unsigned long long)ctx->far.x);
    log_address("at", ctx->pc.x);
    log_address("  from", ctx->lr.x);
    log_frames(ctx->fp.x);
    std::fflush(stderr);
    svcExitProcess();
}

namespace {
void wait_for_plus() {
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(nullptr);
    }
}
}  // namespace

void nds_switch_show_error(const std::string& message) {
    std::fflush(stderr);
    // Not libnx's error applet: that files an error report on the console.
    if (!consoleInit(nullptr)) return;
    std::printf("\n\n  %s\n\n  Press + to leave.\n", message.c_str());
    wait_for_plus();
    consoleExit(nullptr);
}

namespace {
// The window's surface, drawn by the CPU as libnx's text console does it: the
// console itself gives no way to its pixels.
class ProgressScreen {
public:
    static constexpr u32 kWidth = 1280, kHeight = 720;

    ProgressScreen() {
        NWindow* window = nwindowGetDefault();
        if (R_FAILED(nwindowSetDimensions(window, kWidth, kHeight)) ||
            R_FAILED(framebufferCreate(&buffer_, window, kWidth, kHeight,
                                       PIXEL_FORMAT_RGB_565, 2)))
            return;
        ok_ = R_SUCCEEDED(framebufferMakeLinear(&buffer_));
        if (!ok_) framebufferClose(&buffer_);
    }
    // Leaves the screen to the game's window.
    ~ProgressScreen() {
        if (ok_) framebufferClose(&buffer_);
    }
    ProgressScreen(const ProgressScreen&) = delete;
    ProgressScreen& operator=(const ProgressScreen&) = delete;

    bool ok() const { return ok_; }

    void begin() {
        u32 bytes = 0;
        pixels_ = static_cast<u16*>(framebufferBegin(&buffer_, &bytes));
        stride_ = bytes / sizeof(u16);
        fill(0, 0, kWidth, kHeight, RGB565_FROM_RGB8(0x20, 0x22, 0x28));
    }
    void end() { framebufferEnd(&buffer_); }  // waits for the next frame

    void fill(u32 x, u32 y, u32 width, u32 height, u16 colour) {
        for (u32 v = y; v < y + height; ++v)
            std::fill_n(pixels_ + v * stride_ + x, width, colour);
    }

    // In the console's font, 16 x 16 pixels a character of code page 437: a row
    // is a u16 whose top bit is the leftmost pixel.
    void text(u32 x, u32 y, const std::string& text) {
        const ConsoleFont& font = consoleGetDefault()->font;
        for (size_t i = 0; i < text.size(); ++i) {
            unsigned code = u8(text[i]);
            if (code == 0xC3 && i + 1 < text.size())  // UTF-8, U+00C0-00FF
                code = code_page_437(0xC0 + (u8(text[++i]) & 0x3F));
            const unsigned glyph = code - font.asciiOffset;
            if (x + 16 > kWidth) return;
            if (glyph < font.numChars) {
                const u16* rows = static_cast<const u16*>(font.gfx) + 16 * glyph;
                for (u32 v = 0; v < 16; ++v)
                    for (u32 u = 0; u < 16; ++u)
                        if (rows[v] & (0x8000u >> u))
                            pixels_[(y + v) * stride_ + x + u] =
                                RGB565_FROM_RGB8(0xE8, 0xEA, 0xF0);
            }
            x += 16;
        }
    }

    // In the bottom right corner, `scale` times its size.
    void corner(const u32* picture, u32 width, u32 height, u32 scale) {
        const u32 left = kWidth - width * scale, top = kHeight - height * scale;
        for (u32 y = 0; y < height * scale; ++y) {
            for (u32 x = 0; x < width * scale; ++x) {
                const u32 c = picture[y / scale * width + x / scale];
                if (c >> 24)
                    pixels_[(top + y) * stride_ + left + x] = RGB565_FROM_RGB8(
                        c & 0xFF, c >> 8 & 0xFF, c >> 16 & 0xFF);
            }
        }
    }

private:
    static unsigned code_page_437(unsigned letter) {
        // From U+00E0 on; of the capitals, those it has.
        static constexpr u8 kSmall[32] = {
            0x85, 0xA0, 0x83, 'a',  0x84, 0x86, 0x91, 0x87,
            0x8A, 0x82, 0x88, 0x89, 0x8D, 0xA1, 0x8C, 0x8B,
            'd',  0xA4, 0x95, 0xA2, 0x93, 'o',  0x94, 0xF6,
            'o',  0x97, 0xA3, 0x96, 0x81, 'y',  'b',  0x98};
        switch (letter) {
            case 0xC4: return 0x8E;
            case 0xC7: return 0x80;
            case 0xC9: return 0x90;
            case 0xD1: return 0xA5;
            case 0xD6: return 0x99;
            case 0xDC: return 0x9A;
            case 0xDF: return 0xE1;
            default: return letter >= 0xE0 ? kSmall[letter - 0xE0] : '?';
        }
    }

    Framebuffer buffer_{};
    bool ok_ = false;
    u16* pixels_ = nullptr;
    u32 stride_ = 0;
};
}  // namespace

bool nds_switch_run_with_progress(const std::string& title,
                                  const std::string& note,
                                  NdsProgressAnimation* animation,
                                  const std::function<bool()>& work) {
    nds_progress_reset();
    ProgressScreen screen;
    std::atomic<bool> done{false};
    bool ok = false;
    std::thread worker([&] {
        // Away from this loop, which draws every frame.
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 0x7);
        ok = work();
        done.store(true);
    });
    while (!done.load()) {
        appletMainLoop();
        if (!screen.ok()) {
            svcSleepThread(16000000);
            continue;
        }
        // The desktop's window (player_launch.cpp), larger.
        constexpr u32 kLeft = 208, kTop = 336, kBarHeight = 44, kBorder = 4;
        constexpr u32 kBarWidth = ProgressScreen::kWidth - 2 * kLeft;
        const double value = nds_progress_value();
        const std::string percent =
            std::to_string(static_cast<int>(value * 100.0 + 0.5)) + "%";
        screen.begin();
        screen.text(kLeft, kTop - 32, title);
        screen.text(kLeft + kBarWidth - 16 * u32(percent.size()), kTop - 32,
                    percent);
        screen.fill(kLeft, kTop, kBarWidth, kBarHeight,
                    RGB565_FROM_RGB8(0x3A, 0x3D, 0x46));
        screen.fill(kLeft + kBorder, kTop + kBorder,
                    u32((kBarWidth - 2 * kBorder) * value),
                    kBarHeight - 2 * kBorder,
                    RGB565_FROM_RGB8(0x4C, 0x9A, 0xFF));
        screen.text(kLeft, kTop + kBarHeight + 16, note);
        if (const uint32_t* picture = animation ? animation->frame() : nullptr)
            screen.corner(picture, animation->width(), animation->height(), 4);
        screen.end();
    }
    worker.join();
    return ok;
}

namespace {
std::atomic<bool> g_exit_requested{false};
u64 g_exit_requested_at = 0;
AppletHookCookie g_exit_hook;

// Runs inside whichever appletMainLoop() call reads the message (SDL's).
void on_applet_message(AppletHookType hook, void*) {
    if (hook != AppletHookType_OnExitRequest) return;
    g_exit_requested_at = armGetSystemTick();
    g_exit_requested.store(true);
    std::fprintf(stderr, "[switch] the console asks the game to close\n");
}
}  // namespace

bool nds_switch_exit_requested() { return g_exit_requested.load(); }

bool nds_switch_keyboard_present() {
    static std::atomic<bool> used{false};
    HidKeyboardState state{};
    if (used.load() || !hidGetKeyboardStates(&state, 1)) return used.load();
    // The upper half of libnx's `modifiers` is the keyboard's attributes, which
    // say that it is connected. A key held down is proof without them.
    for (const u64 keys : state.keys)
        if (keys) used.store(true);
    return used.load() || (state.modifiers >> 32) != 0;
}

namespace {
std::string g_nro_path;

void find_nro_path(const char* argument) {
    constexpr std::string_view kCard = "sdmc:";
    std::string path = argument ? argument : "";
    if (path.compare(0, kCard.size(), kCard) == 0) path.erase(0, kCard.size());
    struct stat info;
    if (!path.empty() && path[0] == '/' && stat(path.c_str(), &info) == 0 &&
        S_ISREG(info.st_mode))
        g_nro_path = path;
}
}  // namespace

const std::string& nds_switch_nro_path() { return g_nro_path; }

void nds_switch_start_next(const std::string& path) {
    const std::string full = "sdmc:" + path;
    if (!envHasNextLoad() ||
        R_FAILED(envSetNextLoad(full.c_str(), ("\"" + full + "\"").c_str())))
        std::fprintf(stderr, "[switch] the loader cannot start %s by itself\n",
                     full.c_str());
}

std::string nds_switch_file_sha256(const std::string& path) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return {};
    std::vector<u8> buffer(1024 * 1024);
    std::setvbuf(file, nullptr, _IONBF, 0);  // `buffer` is one already
    Sha256Context context;
    sha256ContextCreate(&context);
    while (const size_t got = std::fread(buffer.data(), 1, buffer.size(), file))
        sha256ContextUpdate(&context, buffer.data(), got);
    const bool ok = !std::ferror(file);
    std::fclose(file);
    if (!ok) return {};
    u8 hash[SHA256_HASH_SIZE];
    sha256ContextGetHash(&context, hash);
    std::string hex;
    for (const u8 byte : hash) {
        hex += "0123456789abcdef"[byte >> 4];
        hex += "0123456789abcdef"[byte & 15];
    }
    return hex;
}

void nds_switch_screen_size(int* width, int* height) {
    const bool docked =
        appletGetOperationMode() == AppletOperationMode_Console;
    *width = docked ? 1920 : 1280;
    *height = docked ? 1080 : 720;
}

namespace {

constexpr const char* kDataDir = kNdsSwitchDataDir;
constexpr size_t kRunnerStack = 64u * 1024u * 1024u;

struct Run {
    int argc;
    char** argv;
    int result;
};

void run_runner(void* opaque) {
    Run* run = static_cast<Run*>(opaque);
    run->result = nds_switch_runner_main(run->argc, run->argv);
}

// A replacement cut off between its two renames left only "<file>.replaced".
void restore_replaced_files(const std::string& dir) {
    static constexpr std::string_view kSuffix = ".replaced";
    DIR* handle = opendir(dir.c_str());
    if (!handle) return;
    std::vector<std::string> found;
    while (const dirent* entry = readdir(handle)) {
        const std::string name = entry->d_name;
        if (name.size() > kSuffix.size() &&
            name.compare(name.size() - kSuffix.size(), kSuffix.size(),
                         kSuffix) == 0)
            found.push_back(dir + "/" + name);
    }
    closedir(handle);
    for (const std::string& aside : found) {
        const std::string original =
            aside.substr(0, aside.size() - kSuffix.size());
        struct stat info;
        if (stat(original.c_str(), &info) == 0) unlink(aside.c_str());
        else __real_rename(aside.c_str(), original.c_str());
    }
}

unsigned clock_mhz(PcvModuleId id, PcvModule module) {
    u32 hz = 0;
    if (hosversionAtLeast(8, 0, 0)) {
        if (R_FAILED(clkrstInitialize())) return 0;
        ClkrstSession session{};
        if (R_SUCCEEDED(clkrstOpenSession(&session, id, 3))) {
            clkrstGetClockRate(&session, &hz);
            clkrstCloseSession(&session);
        }
        clkrstExit();
    } else if (R_SUCCEEDED(pcvInitialize())) {
        pcvGetClockRate(module, &hz);
        pcvExit();
    }
    return hz / 1000000u;
}

}  // namespace

// Half of what is left: the renderer takes its own later.
uint64_t nds_host_available_ram() {
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    return total > used ? (total - used) / 2u : 0u;
}

namespace {

// For reading a log: the clocks say how fast the game can run, and an applet
// launch has too little memory.
void log_system() {
    u64 total = 0, used = 0, cores = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    const u32 version = hosversionGet();
    std::fprintf(stderr,
                 "[switch] firmware %u.%u.%u, %s, CPU %u MHz, GPU %u MHz, "
                 "memory bus %u MHz\n",
                 HOSVER_MAJOR(version), HOSVER_MINOR(version),
                 HOSVER_MICRO(version),
                 appletGetOperationMode() == AppletOperationMode_Console
                     ? "docked" : "handheld",
                 clock_mhz(PcvModuleId_CpuBus, PcvModule_CpuBus),
                 clock_mhz(PcvModuleId_GPU, PcvModule_GPU),
                 clock_mhz(PcvModuleId_EMC, PcvModule_EMC));
    std::fprintf(stderr,
                 "[switch] memory %llu MB, %llu MB used, core mask 0x%llx, "
                 "applet type %d%s\n",
                 (unsigned long long)(total >> 20),
                 (unsigned long long)(used >> 20), (unsigned long long)cores,
                 (int)appletGetAppletType(),
                 appletGetAppletType() == AppletType_Application
                     ? "" : " (start it with a game's title override: hold R)");
}

// Frees the detached threads that have ended, or do within two seconds.
void join_detached() {
    const std::lock_guard<std::mutex> hold(g_detached_lock);
    const u64 deadline = armGetSystemTick() + armNsToTicks(2'000'000'000);
    for (const pthread_t thread : g_detached) {
        // libnx's pthread_t points to its Thread.
        const Handle handle = reinterpret_cast<const Thread*>(thread)->handle;
        const u64 now = armGetSystemTick();
        if (R_SUCCEEDED(svcWaitSynchronizationSingle(
                handle, now < deadline ? armTicksToNs(deadline - now) : 0)))
            pthread_join(thread, nullptr);
    }
    g_detached.clear();
}

// Ends the threads that otherwise last as long as the process. Static
// destructors would, but do not run here: libnx leaves without exit().
void stop_threads() {
    nds_io_stop_save_writer();
    nds_stop_settings_writer();
    nds_stop_title_updater();
#if NDS_ONLINE
    nds_online_set_enabled(false);  // frees the link, which has threads too
    nds_online_stop();
#endif
    nds_wifi3d_detach();
    nds_gpu3d_set_geometry_thread(false);
    nds_gpu3d_set_interpolation_thread(false);
    nds_gpu3d_set_threaded(false);
    nds_gpu2d_shutdown_workers();
    nds_spu_set_threaded(false);
    join_detached();
}

// Whether the loader can take this program out of memory and give its heap to
// the next one: no thread left to run unmapped code, and no page still lent to
// the kernel, a service or the GPU.
bool can_return_to_loader() {
    const int threads = nds_switch_live_threads();
    if (threads)
        std::fprintf(stderr, "[switch] %d threads are left\n", threads);
    if (!envHasHeapOverride()) return false;
    int lent = 0;
    u64 at = reinterpret_cast<u64>(envGetHeapOverrideAddr());
    const u64 end = at + envGetHeapOverrideSize();
    while (at < end) {
        MemoryInfo info{};
        u32 page;
        if (R_FAILED(svcQueryMemory(&info, &page, at))) return false;
        if ((info.perm != Perm_Rw || info.attr || info.ipc_refcount ||
             info.device_refcount) && ++lent <= 16)
            std::fprintf(stderr,
                         "[switch] heap at 0x%llx, 0x%llx bytes still in use: "
                         "type 0x%x, attr 0x%x, perm %u, ipc %u, device %u\n",
                         (unsigned long long)info.addr,
                         (unsigned long long)info.size, info.type, info.attr,
                         info.perm, info.ipc_refcount, info.device_refcount);
        at = info.addr + info.size;
    }
    return threads == 0 && lent == 0;
}

}  // namespace

int main(int argc, char** argv) {
    mkdir("/switch", 0777);
    mkdir(kDataDir, 0777);
    chdir(kDataDir);
    find_nro_path(argc > 0 ? argv[0] : nullptr);
    restore_replaced_files(kDataDir);
    restore_replaced_files(std::string(kDataDir) + "/saves");

    // A blocking call (a poll, a select) holds a session until it returns, and
    // the default 3 are fewer than the threads that wait on the network: local
    // wireless, the online lobby and its link, the companion app.
    SocketInitConfig socket_config = *socketGetDefaultInitConfig();
    socket_config.num_bsd_sessions = 8;
    bool sockets = R_SUCCEEDED(socketInitialize(&socket_config));
    if (!sockets) sockets = R_SUCCEEDED(socketInitializeDefault());
    // nxlink -s shows the output on the computer that sent the file;
    // otherwise it goes to the card.
    if (!sockets || nxlinkStdio() < 0) {
        std::freopen("switch.log", "w", stderr);
    }
    // One write to the card can take 10 to 25 ms: buffer the log and leave
    // the writes to a thread. main.cpp keeps this buffering.
    static char log_buffer[64 * 1024];
    std::setvbuf(stderr, log_buffer, _IOFBF, sizeof(log_buffer));
    std::atomic<bool> flushing{true};
    std::thread flusher([&flushing] {
        while (flushing.load()) {
            svcSleepThread(500000000);
            std::fflush(stderr);
        }
    });
    log_system();

    // The Homebrew Menu passes no arguments: args.txt holds them, one per
    // line, and "--env NAME=VALUE" there sets a variable.
    std::vector<std::string> words;
    words.emplace_back(argc > 0 && argv[0] ? argv[0] : "DQ9Recompiled");
    for (int i = 1; i < argc; ++i) words.emplace_back(argv[i]);
    std::ifstream file("args.txt");
    for (std::string line; std::getline(file, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("--env ", 0) == 0) {
            const std::string setting = line.substr(6);
            const size_t equals = setting.find('=');
            if (equals != std::string::npos && equals > 0)
                setenv(setting.substr(0, equals).c_str(),
                       setting.c_str() + equals + 1, 1);
            continue;
        }
        words.push_back(line);
    }
    std::vector<char*> args;
    for (std::string& word : words) args.push_back(word.data());
    args.push_back(nullptr);

    // The game must not be suspended or dimmed mid-write, and HOME has to
    // give the runner a chance to flush the save.
    appletLockExit();
    appletHook(&g_exit_hook, on_applet_message, nullptr);
    nds_switch_start_profiler();
    Run run{static_cast<int>(words.size()), args.data(), 1};
    Thread thread;
    Result rc = threadCreate(&thread, run_runner, &run, nullptr, kRunnerStack,
                             0x2C, 0);
    if (R_SUCCEEDED(rc)) rc = threadStart(&thread);
    const bool ran = R_SUCCEEDED(rc);
    if (ran) {
        threadWaitForExit(&thread);
        threadClose(&thread);
    } else {
        std::fprintf(stderr, "[switch] cannot start the runner: 0x%x\n", rc);
    }
    std::fprintf(stderr, "[switch] runner returned %d\n", run.result);
#if defined(NDS_COMPANION)
    // Sends what is left, the last save included, while there are sockets;
    // svcExitProcess below would skip the atexit handler that does this.
    nds_companion_stop();
#endif
    nds_switch_stop_profiler();
    const bool asked = nds_switch_exit_requested();
    if (asked)
        std::fprintf(stderr, "[switch] closing took %llu ms\n",
                     (unsigned long long)(armTicksToNs(armGetSystemTick() -
                                                       g_exit_requested_at) /
                                          1000000u));
    // Asked to close, the console is waiting to see the title end; otherwise
    // the Homebrew Menu comes back, if nothing of this program stays behind.
    bool back = false;
    if (!asked) stop_threads();
    flushing.store(false);
    flusher.join();
    if (!asked) {
        if (sockets) socketExit();
        back = !ran || can_return_to_loader();
        std::fprintf(stderr, "[switch] %s\n",
                     back ? "back to the Homebrew Menu" : "closing to HOME");
    }
    std::fflush(nullptr);
    appletUnhook(&g_exit_hook);
    appletUnlockExit();
    fsdevCommitDevice("sdmc");
    if (back) return run.result;
    // Unasked, the console takes a process that ends for one that failed, and
    // says so. ISelfController's Exit announces it; the console then ends the
    // process. libnx leaves this out for a .nro.
    if (!asked &&
        R_SUCCEEDED(serviceDispatch(appletGetServiceSession_SelfController(), 0)))
        svcSleepThread(10'000'000'000);
    svcExitProcess();
}
