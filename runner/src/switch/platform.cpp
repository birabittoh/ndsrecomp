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
#include "../progress.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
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
// into an exception. Only what joining would free is lost, and the runner
// detaches a thread once, for the life of the process (the save writer).
int __wrap_pthread_detach(pthread_t thread) {
    (void)thread;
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

bool nds_switch_run_with_progress(const std::string& title,
                                  const std::string& note,
                                  const std::function<bool()>& work) {
    nds_progress_reset();
    PrintConsole* console = consoleInit(nullptr);
    std::atomic<bool> done{false};
    bool ok = false;
    std::thread worker([&] {
        ok = work();
        done.store(true);
    });
    while (!done.load()) {
        appletMainLoop();
        const int percent =
            static_cast<int>(nds_progress_value() * 100.0 + 0.5);
        std::string bar(50, '.');
        for (int i = 0; i < percent / 2 && i < 50; ++i) bar[i] = '#';
        if (console) {
            std::printf("\x1b[20;14H%s\x1b[22;14H[%s] %3d%%"
                        "\x1b[24;14H%s",
                        title.c_str(), bar.c_str(), percent, note.c_str());
            consoleUpdate(nullptr);  // waits for the next frame
        } else {
            svcSleepThread(16000000);
        }
    }
    worker.join();
    // Leaves the screen to the game's window.
    if (console) consoleExit(nullptr);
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

}  // namespace

int main(int argc, char** argv) {
    mkdir("/switch", 0777);
    mkdir(kDataDir, 0777);
    chdir(kDataDir);
    restore_replaced_files(kDataDir);
    restore_replaced_files(std::string(kDataDir) + "/saves");

    // nxlink -s shows the output on the computer that sent the file;
    // otherwise it goes to the card.
    const bool sockets = R_SUCCEEDED(socketInitializeDefault());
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
    if (R_SUCCEEDED(rc)) {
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
    flushing.store(false);
    flusher.join();
    std::fflush(nullptr);
    appletUnhook(&g_exit_hook);
    appletUnlockExit();
    // Everything is on the card. Returning would load the Homebrew Menu into
    // a title the console is waiting to see end.
    if (asked) {
        fsdevCommitDevice("sdmc");
        svcExitProcess();
    }
    if (sockets) socketExit();
    return run.result;
}
