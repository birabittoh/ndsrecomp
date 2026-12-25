// wifi_net.cpp -- see wifi_net.h and wifi.h for the bridge's status/scope.
//
// This file is now the SOLE Wi-Fi device-model implementation on the live
// bus: it implements every declaration in wifi.h (previously implemented
// by the retired runner/src/wifi.cpp) against the vendored melonDS Wifi
// class, plus the melonDS::NDS single-slot scheduler shim (declared in
// runner/vendor/melonds/NDS.h) and the melonDS::Platform::{Mutex_*,MP_*,
// Net_SendPacket,Net_RecvPacket[,DynamicLibrary_*]} shim functions
// (declared in runner/vendor/melonds/Platform.h) that the vendored
// Wifi.cpp/WifiAP.cpp/net/*.cpp translation units call into.
//
// melonDS::NDS::SetIRQ/ClearIRQ/CheckDMAs/GXFIFOStall/GXFIFOUnstall and
// melonDS::Platform::Log/Thread_*/Semaphore_* are already implemented in
// gpu3d.cpp for the (same, shared) NDS.h/Platform.h -- this file only adds
// the members those did not already cover. gpu3d.cpp's NDS::SetIRQ also
// pushes the Wi-Fi IRQ-assertion net-ring event when irq == IRQ_Wifi (see
// that file); nothing here duplicates it.

#include "wifi_net.h"
#include "wifi.h"
#include "emu_profile.h"
#include "network_savestate_guard.h"
#include "savestate.h"
#include "net/netplay_chat.h"
#if NDS_ONLINE
#include "net/ice_link.h"
#include "net/online_lobby.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <array>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <mswsock.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if defined(NDS_ENABLE_PCAP_BACKEND) && defined(_WIN32)
#include <windows.h>
#endif

#include "io.h"
#include "state.h"        // g_nds_active, NDS_ARM9/NDS_ARM7, nds_reschedule_slice
#include "scheduler.h"    // scheduler_system_timestamp, scheduler_cpu_state (Wiimmfi M8)
#include "net/net_ring.h"
#include "net/net_classify.h"
#include "net/net_capture.h"
#include "net/net_replay.h"
#include "net/wfc_local_server.h"
#include "net/mp_beacon.h"
#include "net/mp_link.h"
#include "net/mp_reliable.h"
#include "net/mp_wire.h"

// Explicit relative paths, not bare quote-includes: runner/src/wifi.h
// (the existing hand-written device model's header, kept as a thin bridge
// header -- see its own comment) collides case-insensitively with
// runner/vendor/melonds/Wifi.h on Windows, and quote-include search checks
// the including file's own directory (runner/src/) before any -I path, so
// a bare #include "Wifi.h" from a file in runner/src/ silently resolves to
// the WRONG header (confirmed by hitting exactly this: a "class
// melonDS::Wifi" forward-declared-but-never-completed error whose note
// pointed at wifi_net.h's forward decl, because "Wifi.h" had resolved to
// runner/src/wifi.h, which declares no such class at all).
#include "../vendor/melonds/NDS.h"
#include "../vendor/melonds/Wifi.h"
#include "../vendor/melonds/WifiAP.h"
#include "../vendor/melonds/net/Net.h"
#include "../vendor/melonds/net/NetDriver.h"
#include "../vendor/melonds/net/Net_Slirp.h"
#if defined(NDS_ENABLE_PCAP_BACKEND)
#include "../vendor/melonds/net/Net_PCap.h"
#endif

// ── melonDS::NDS single-slot scheduler shim ─────────────────────────────
// Wifi::Wifi()/~Wifi() (Wifi.cpp:92-104) register/unregister exactly one
// event func (USTimer) under exactly one id (Event_Wifi); ScheduleTimer/
// UpdatePowerOn only ever schedule/cancel that same id with FuncID 0. See
// NDS.h's declaration comment for why a single slot suffices and what is
// intentionally simplified (no CurCPU/ARM7Timestamp split -- Wifi is
// ARM7-only hardware, so real melonDS's ARM9 branch of ScheduleEvent's
// non-periodic case is unreachable for Event_Wifi; CurrentSystemTimestamp
// always plays the role of real melonDS's ARM7Timestamp here).

namespace melonDS {

void NDS::RegisterEventFuncs(u32 id, void* that,
                              const std::initializer_list<EventFunc>& funcs) {
    EventID = id;
    EventThat = that;
    EventCallback = funcs.size() ? *funcs.begin() : nullptr;
    EventParam = 0;
    EventScheduled = false;
}

void NDS::UnregisterEventFuncs(u32 id) {
    if (id != EventID) return;
    EventThat = nullptr;
    EventCallback = nullptr;
    EventScheduled = false;
    EventID = kNoEvent;
}

void NDS::ScheduleEvent(u32 id, bool periodic, s32 delay, u32 funcid,
                         u32 param) {
    (void)funcid;  // Wifi always passes 0, its only registered func.
    if (id != EventID) return;
    if (EventScheduled) {
        // Real melonDS logs "EVENT ALREADY SCHEDULED" and bails rather than
        // clobbering a pending deadline; preserve that invariant.
        Platform::Log(Platform::Debug,
                       "[wifi_net] event %u already scheduled\n", id);
        return;
    }
    if (periodic) {
        EventTimestamp += static_cast<u64>(delay);
    } else {
        // Matches real melonDS::NDS::ScheduleEvent's non-periodic branch
        // (NDS.cpp:1159-1177) with CurCPU fixed to the ARM7 case (see the
        // NDS.h comment on CurrentSystemTimestamp for why that's always
        // correct for Event_Wifi): the new deadline is "now" (in system
        // cycles) plus delay (also system cycles, per
        // Wifi::ScheduleTimer's 33513982 Hz-based formula).
        EventTimestamp = CurrentSystemTimestamp + static_cast<u64>(delay);
        // A device write may schedule an earlier system event than the
        // live dispatch slice's cap already accounts for -- shorten it,
        // exactly like every other device deadline (io.cpp's
        // nds_reschedule_slice call sites for DIV/SQRT/card/SPI). Only the
        // non-periodic ("first") path needs this: a periodic reschedule
        // happens from inside nds_wifi_run_events, between CPU dispatch
        // slices, never inside one.
        nds_reschedule_slice(EventTimestamp);
    }
    EventParam = param;
    EventScheduled = true;
}

void NDS::CancelEvent(u32 id) {
    if (id == EventID) EventScheduled = false;
}

void NDS::RunPendingEvent() {
    if (!EventScheduled || !EventCallback) return;
    if (CurrentSystemTimestamp < EventTimestamp) return;
    EventScheduled = false;
    EventCallback(EventThat, EventParam);
}

}  // namespace melonDS

// ── melonDS::Platform::Mutex_* ──────────────────────────────────────────
// Backs PacketDispatcher's queue lock (PacketDispatcher.h:45). Real
// primitive (std::mutex), matching the existing Semaphore_*/Thread_* shim
// convention in gpu3d.cpp -- correct under real contention even though
// nothing drives concurrent access from this vendoring pass.

namespace melonDS::Platform {

struct Mutex { std::mutex m; };

Mutex* Mutex_Create() { return new Mutex(); }
void Mutex_Free(Mutex* mutex) { delete mutex; }
void Mutex_Lock(Mutex* mutex) { mutex->m.lock(); }
void Mutex_Unlock(Mutex* mutex) { mutex->m.unlock(); }

// melonDS::Platform::MP_* (local wireless).
// Defined below, after WifiBridgeState. With local wireless disabled these
// hooks report no local peer, so infrastructure-mode TX/RX still falls through
// to WifiAP exactly as it did when the hooks were unconditional no-ops.

#if defined(NDS_ENABLE_PCAP_BACKEND)
// Backs Net_PCap's runtime (not link-time) load of wpcap.dll/Packet.dll.
// Only compiled when the off-by-default NDS_ENABLE_PCAP_BACKEND CMake
// option is set. LibPCap::New() (Net_PCap.cpp) probes several library
// names and tolerates load failure (Npcap not installed) by returning
// std::optional{}, so a null return here is an expected, handled case,
// not an error path we need to report.
struct DynamicLibrary { HMODULE handle; };

DynamicLibrary* DynamicLibrary_Load(const char* lib) {
    HMODULE handle = LoadLibraryA(lib);
    if (!handle) return nullptr;
    return new DynamicLibrary{handle};
}

void DynamicLibrary_Unload(DynamicLibrary* lib) {
    if (!lib) return;
    FreeLibrary(lib->handle);
    delete lib;
}

void* DynamicLibrary_LoadFunction(DynamicLibrary* lib, const char* name) {
    if (!lib) return nullptr;
    return reinterpret_cast<void*>(GetProcAddress(lib->handle, name));
}
#endif  // NDS_ENABLE_PCAP_BACKEND

}  // namespace melonDS::Platform

// ── host networking worker thread + bounded cross-thread queues ────────
//
// Design (see the task's requirement -- host packet reception must never
// run on the emulation thread, and only the emulation thread may touch
// guest-visible state):
//
//   * ONE worker thread (melonDS::Platform::Thread_Create, the same real
//     std::thread-backed shim already used for GPU3D's optional threaded
//     softrenderer -- see gpu3d.cpp) owns EVERY interaction with the
//     vendored Net_Slirp driver -- both SendPacket() (guest->host) and
//     PollHostSockets() (host->guest polling, ex-RecvCheck() body, see
//     Net_Slirp.cpp/.h) -- from the moment it starts until it is joined
//     at shutdown. Because it is the driver's ONLY caller, on a single
//     thread, in a single unsynchronized loop, Ctx/PollList are never
//     touched from two threads at once and need no mutex of their own.
//     This also fixes a real latent bug found while wiring this up: the
//     libslirp send_packet callback used to be a no-op lambda here, so
//     every host->guest packet libslirp ever produced (DHCP/ARP/TCP/UDP
//     replies -- DNS synthesis included, since HandleDNSFrame funnels
//     through the same Callback) was silently discarded before reaching
//     the guest at all. Real melonDS's own frontend
//     (src/frontend/qt_sdl/main.cpp) wires this callback straight to
//     `net.RXEnqueue(data, len)`; this bridge now does the equivalent,
//     via the RX queue below, quantized to the guest's own RX tick.
//   * TWO bounded, mutex-guarded single-producer/single-consumer queues
//     of *complete, independently-owned* packet buffers (std::vector,
//     moved -- never a shared/aliased pointer) are the only channel
//     between the worker thread and the emulation thread:
//       - tx_queue: producer = emulation thread (Net_SendPacket, guest
//         TX), consumer = worker thread (drains, then calls
//         Driver->SendPacket() -- this is also where a blocking
//         getaddrinfo() inside HandleDNSFrame's DNS synthesis now runs,
//         off the emulation thread, closing a second host-wall-clock
//         hazard beyond the poll() timeout patch 0002 already fixed).
//       - rx_queue: producer = worker thread (the driver's SendPacket
//         callback below, fired from inside PollHostSockets or from a
//         DNS-synthesis SendPacket call, both worker-thread-only),
//         consumer = emulation thread (Net_RecvPacket, guest RX tick).
//     Bounded at kWifiNetTxQueueCapacity/kWifiNetRxQueueCapacity entries;
//     a full queue drops the new packet and records it, never blocks and
//     never grows unbounded under a host flood.
//   * A drop on the tx_queue is detected on the emulation thread already
//     (that IS the producer), so it is net_ring_push'd right there. A
//     drop on the rx_queue is detected on the WORKER thread (the
//     producer) -- net_ring_push itself is NOT thread-safe (plain global
//     counters/array, no atomics, by design: every other ring in this
//     runner assumes a single emulation thread, see net_ring.cpp), so the
//     worker thread only increments an atomic counter; the emulation
//     thread's next Net_RecvPacket call drains that counter and is the
//     one that actually calls net_ring_push, keeping every ring write on
//     the emulation thread as the rest of the codebase requires.
//   * Delivery into the guest is entirely tick-quantized: Net_RecvPacket
//     is reached only from Wifi::USTimer's own periodic CheckRX(0) poll
//     (a guest-cycle-scheduled event), never from the worker thread or
//     from any host-wall-clock-timed callback. Packets can sit in
//     rx_queue for an arbitrary amount of *host* wall-clock time before
//     the next guest tick drains them -- that time is not guest-visible
//     (Wifi has no register that exposes "how long a packet waited in a
//     host-side queue"), so it does not violate "no host wall-clock may
//     influence any guest-visible transition": the transition itself
//     (the packet becoming visible to the guest) always lands exactly on
//     a guest tick, never earlier.
//   * Synchronization primitive: plain std::mutex (one per queue) rather
//     than melonDS::Platform::Mutex_* (defined above for PacketDispatcher,
//     a vendored class that only knows Platform::Mutex's opaque forward
//     declaration). This bridge is ordinary project C++ on both ends of
//     every queue operation, so a raw std::mutex + std::lock_guard avoids
//     an unnecessary heap-allocated indirection through the C-shaped
//     shim; nothing here is vendored code that only knows the Platform.h
//     forward declaration.
//   * Shutdown: WifiBridgeState's own destructor sets the stop flag,
//     wakes the worker, and Platform::Thread_Wait()s (joins) it -- BEFORE
//     any member (net/wifi, and therefore the Net_Slirp driver and its
//     libslirp Ctx) is destroyed, by ordinary C++ object-destruction
//     order (a class's own destructor body runs before its members are
//     destroyed). This guarantees no thread ever polls a destroyed slirp
//     context and the join never races the teardown it is waiting for.
//     g_bridge is a namespace-scope std::unique_ptr with static storage
//     duration, so this destructor also runs automatically at normal
//     process exit even if nds_wifi3d_detach() is never called explicitly
//     (it currently isn't, from anywhere in this build -- matching real
//     melonDS's own NDS::Reset() not reconstructing its Wifi/Net members
//     either).

namespace {

NdsNetworkSavestateGuard g_savestate_network_guard;

bool wifi_savestate_eligibility_hook(void*, std::string* error) {
    return g_savestate_network_guard.AllowSavestate(error);
}

constexpr int kNetInstance = 0;

// Set once by nds_wifi_configure_network() before the first
// nds_wifi3d_attach() call (see wifi_net.h). Namespace-scope, not a
// WifiBridgeState member, because it must be readable/writable before
// WifiBridgeState even exists.
NdsWifiNetworkConfig g_network_config{};

// Mirrors Net_Slirp.cpp's own `len > 2048` rejection in SendPacket() and
// SlirpCbSendPacket() -- no packet on either queue can ever exceed this,
// so the worst-case memory bound below is exact, not a guess.
constexpr size_t kWifiNetMaxPacketBytes = 2048;
// Slirp tends to emit a small guest-specific stream, but pcap sees the live LAN
// and can enqueue many accepted broadcasts or peer frames before the guest's
// next Wifi::CheckRX(0) tick drains them. Keep the worst-case bound
// ((tx + rx) * kWifiNetMaxPacketBytes = 18 MiB) fixed regardless of host
// traffic volume -- a host flood still drops packets past this point instead
// of growing memory.
constexpr size_t kWifiNetTxQueueCapacity = 1024;
constexpr size_t kWifiNetRxQueueCapacity = 8192;

uint16_t ReadNet16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | p[1]);
}

uint32_t ReadNet32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

#if defined(NDS_ENABLE_PCAP_BACKEND)
uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | p[1]);
}

uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

void WriteBe16(uint8_t* p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value >> 8u);
    p[1] = static_cast<uint8_t>(value);
}

uint16_t InternetChecksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2)
        sum += ReadBe16(data + i);
    if (len & 1u) sum += static_cast<uint16_t>(data[len - 1] << 8u);
    while (sum >> 16u)
        sum = (sum & 0xFFFFu) + (sum >> 16u);
    return static_cast<uint16_t>(~sum);
}

bool RewriteDhcpDnsOption(std::vector<uint8_t>* packet,
                          uint32_t dns_ipv4_host_order) {
    if (!packet || dns_ipv4_host_order == 0u) return false;
    std::vector<uint8_t>& p = *packet;
    if (p.size() < 14u + 20u + 8u + 240u) return false;
    if (ReadBe16(&p[12]) != 0x0800u) return false;  // Ethernet: IPv4

    const size_t ip = 14u;
    const uint8_t version = static_cast<uint8_t>(p[ip] >> 4u);
    const size_t ihl = static_cast<size_t>(p[ip] & 0x0Fu) * 4u;
    if (version != 4u || ihl < 20u || p.size() < ip + ihl + 8u + 240u)
        return false;
    if (p[ip + 9u] != 17u) return false;  // UDP

    const size_t udp = ip + ihl;
    const uint16_t src_port = ReadBe16(&p[udp]);
    const uint16_t dst_port = ReadBe16(&p[udp + 2u]);
    if (src_port != 67u || dst_port != 68u) return false;
    const uint16_t udp_len = ReadBe16(&p[udp + 4u]);
    if (udp_len < 8u + 240u || p.size() < udp + udp_len) return false;

    const size_t dhcp = udp + 8u;
    if (p[dhcp + 236u] != 0x63u || p[dhcp + 237u] != 0x82u ||
        p[dhcp + 238u] != 0x53u || p[dhcp + 239u] != 0x63u) {
        return false;
    }

    const size_t options_begin = dhcp + 240u;
    const size_t options_end = udp + udp_len;
    for (size_t opt = options_begin; opt < options_end;) {
        const uint8_t code = p[opt++];
        if (code == 0u) continue;       // pad
        if (code == 255u) return false; // end
        if (opt >= options_end) return false;
        const uint8_t len = p[opt++];
        if (opt + len > options_end) return false;
        if (code == 6u && len >= 4u) {
            for (size_t i = 0; i + 3u < len; i += 4u) {
                p[opt + i + 0u] =
                    static_cast<uint8_t>(dns_ipv4_host_order >> 24u);
                p[opt + i + 1u] =
                    static_cast<uint8_t>(dns_ipv4_host_order >> 16u);
                p[opt + i + 2u] =
                    static_cast<uint8_t>(dns_ipv4_host_order >> 8u);
                p[opt + i + 3u] =
                    static_cast<uint8_t>(dns_ipv4_host_order);
            }

            WriteBe16(&p[ip + 10u], 0u);
            WriteBe16(&p[ip + 10u], InternetChecksum(&p[ip], ihl));
            // IPv4 UDP checksums are optional; clear rather than carrying a
            // checksum over a payload we intentionally changed.
            WriteBe16(&p[udp + 6u], 0u);
            return true;
        }
        opt += len;
    }
    return false;
}

bool PcapAdapterHasMac(const melonDS::AdapterData& adapter) {
    for (uint8_t b : adapter.MAC) {
        if (b != 0u) return true;
    }
    return false;
}

bool PcapAdapterHasIpv4(const melonDS::AdapterData& adapter) {
    for (uint8_t b : adapter.IP_v4) {
        if (b != 0u) return true;
    }
    return false;
}

bool PcapAdapterHasLinkLocalIpv4(const melonDS::AdapterData& adapter) {
    return adapter.IP_v4[0] == 169u && adapter.IP_v4[1] == 254u;
}

bool PcapAdapterHasLoopbackIpv4(const melonDS::AdapterData& adapter) {
    return adapter.IP_v4[0] == 127u;
}

std::string PcapAdapterIpv4String(const melonDS::AdapterData& adapter) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  adapter.IP_v4[0], adapter.IP_v4[1],
                  adapter.IP_v4[2], adapter.IP_v4[3]);
    return std::string(buf);
}

bool PcapAdapterNameMatches(const melonDS::AdapterData& adapter,
                            const std::string& requested) {
    return requested == adapter.DeviceName ||
           requested == adapter.FriendlyName ||
           requested == adapter.Description;
}

bool ContainsAsciiInsensitive(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;
    for (const char* h = haystack; *h; ++h) {
        const char* hp = h;
        const char* np = needle;
        while (*hp && *np &&
               std::tolower(static_cast<unsigned char>(*hp)) ==
                   std::tolower(static_cast<unsigned char>(*np))) {
            ++hp;
            ++np;
        }
        if (!*np) return true;
    }
    return false;
}

bool IsPcapAdapterProbablyVirtual(const melonDS::AdapterData& adapter) {
    for (const char* needle : {
             "bluetooth",
             "hyper-v",
             "tap-windows",
             "twingate",
             "virtual",
             "vethernet",
             "vpn",
             "wsl",
         }) {
        if (ContainsAsciiInsensitive(adapter.FriendlyName, needle) ||
            ContainsAsciiInsensitive(adapter.Description, needle) ||
            ContainsAsciiInsensitive(adapter.DeviceName, needle)) {
            return true;
        }
    }
    return false;
}

const char* PcapAdapterUnsuitableReason(
    const melonDS::AdapterData& adapter,
    bool allow_explicit_virtual_adapter) {
    const bool loopback = (adapter.Flags & PCAP_IF_LOOPBACK) != 0u;
    const bool up = (adapter.Flags & PCAP_IF_UP) != 0u;
    const bool running = (adapter.Flags & PCAP_IF_RUNNING) != 0u;
    if (loopback) return "adapter is loopback";
    if (!up) return "adapter is not up";
    if (!running) return "adapter is not running";
    if (!PcapAdapterHasMac(adapter)) return "adapter has no MAC address";
    if (!PcapAdapterHasIpv4(adapter)) return "adapter has no IPv4 address";
    if (PcapAdapterHasLinkLocalIpv4(adapter))
        return "adapter IPv4 is link-local/APIPA";
    if (PcapAdapterHasLoopbackIpv4(adapter))
        return "adapter IPv4 is loopback";
    if (!allow_explicit_virtual_adapter &&
        IsPcapAdapterProbablyVirtual(adapter)) {
        return "adapter appears to be virtual/VPN";
    }
    return nullptr;
}

bool MacEqual(const uint8_t* a, const std::array<uint8_t, 6>& b) {
    for (size_t i = 0; i < b.size(); ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

bool IsBroadcastMac(const uint8_t* mac) {
    for (size_t i = 0; i < 6u; ++i) {
        if (mac[i] != 0xFFu) return false;
    }
    return true;
}

bool IsPcapArpFrameForGuest(const uint8_t* data, int len,
                            uint32_t guest_ipv4,
                            bool guest_ipv4_known) {
    if (!guest_ipv4_known) return false;
    if (len < 14 + 28) return false;
    if (ReadBe16(data + 12u) != 0x0806u) return false;

    const size_t arp = 14u;
    if (ReadBe16(data + arp + 0u) != 1u) return false;       // Ethernet
    if (ReadBe16(data + arp + 2u) != 0x0800u) return false;  // IPv4
    if (data[arp + 4u] != 6u || data[arp + 5u] != 4u) return false;
    const uint32_t target_ip = ReadBe32(data + arp + 24u);
    return target_ip == guest_ipv4;
}

bool IsPcapDhcpFrameForGuest(const uint8_t* data, int len,
                             const std::array<uint8_t, 6>& guest_mac,
                             bool guest_mac_known) {
    if (len < 14 + 20 + 8 + 44) return false;
    if (ReadBe16(data + 12u) != 0x0800u) return false;

    const size_t ip = 14u;
    const uint8_t version = static_cast<uint8_t>(data[ip] >> 4u);
    const size_t ihl = static_cast<size_t>(data[ip] & 0x0Fu) * 4u;
    if (version != 4u || ihl < 20u ||
        static_cast<size_t>(len) < ip + ihl + 8u + 44u) {
        return false;
    }
    if (data[ip + 9u] != 17u) return false;  // UDP

    const size_t udp = ip + ihl;
    const uint16_t src_port = ReadBe16(data + udp);
    const uint16_t dst_port = ReadBe16(data + udp + 2u);
    if (!((src_port == 67u && dst_port == 68u) ||
          (src_port == 68u && dst_port == 67u))) {
        return false;
    }

    if (!guest_mac_known) return true;
    const size_t bootp = udp + 8u;
    const uint8_t hlen = data[bootp + 2u];
    if (hlen != 6u) return false;
    return MacEqual(data + bootp + 28u, guest_mac);
}

bool IsPcapGuestUnicastFrame(const uint8_t* data, int len,
                             const std::array<uint8_t, 6>& guest_mac,
                             bool guest_mac_known,
                             uint32_t guest_ipv4,
                             bool guest_ipv4_known) {
    const uint16_t ethertype = ReadBe16(data + 12u);
    if (ethertype == 0x0806u)
        return IsPcapArpFrameForGuest(data, len, guest_ipv4,
                                      guest_ipv4_known);
    if (ethertype != 0x0800u) return false;

    if (IsPcapDhcpFrameForGuest(data, len, guest_mac, guest_mac_known))
        return true;

    if (!guest_ipv4_known) return false;
    if (len < 14 + 20) return false;
    const size_t ipv4 = 14u;
    const uint8_t version = static_cast<uint8_t>(data[ipv4] >> 4u);
    const size_t ihl = static_cast<size_t>(data[ipv4] & 0x0Fu) * 4u;
    if (version != 4u || ihl < 20u ||
        static_cast<size_t>(len) < ipv4 + ihl) {
        return false;
    }
    return ReadBe32(data + ipv4 + 16u) == guest_ipv4;
}

bool IsPcapRequiredBroadcastFrame(const uint8_t* data, int len,
                                  const std::array<uint8_t, 6>& guest_mac,
                                  bool guest_mac_known,
                                  uint32_t guest_ipv4,
                                  bool guest_ipv4_known) {
    return IsPcapArpFrameForGuest(data, len, guest_ipv4,
                                  guest_ipv4_known) ||
           IsPcapDhcpFrameForGuest(data, len, guest_mac, guest_mac_known);
}

const melonDS::AdapterData* ChoosePcapAdapter(
    const std::vector<melonDS::AdapterData>& adapters,
    const std::string& requested,
    std::string* rejection_reason) {
    if (!requested.empty()) {
        for (const melonDS::AdapterData& adapter : adapters) {
            if (!PcapAdapterNameMatches(adapter, requested)) continue;

            const char* reason =
                PcapAdapterUnsuitableReason(adapter, true);
            if (reason) {
                if (rejection_reason) {
                    *rejection_reason = std::string(reason) + ": " +
                        PcapAdapterIpv4String(adapter);
                }
                return nullptr;
            }
            return &adapter;
        }
        if (rejection_reason) {
            *rejection_reason = "no adapter matched requested name";
        }
        return nullptr;
    }

    for (const melonDS::AdapterData& adapter : adapters) {
        if (!PcapAdapterUnsuitableReason(adapter, false)) {
            return &adapter;
        }
    }
    if (rejection_reason) {
        *rejection_reason =
            "no suitable physical adapter with a routable IPv4 address";
    }
    return nullptr;
}

void LogPcapAdapters(const std::vector<melonDS::AdapterData>& adapters) {
    for (const melonDS::AdapterData& adapter : adapters) {
        melonDS::Platform::Log(melonDS::Platform::Info,
            "[wifi_net] pcap adapter: device='%s' friendly='%s' "
            "description='%s' ipv4=%s flags=0x%08x\n",
            adapter.DeviceName, adapter.FriendlyName, adapter.Description,
            PcapAdapterIpv4String(adapter).c_str(), adapter.Flags);
    }
}
#endif

// A bounded FIFO of complete, independently-allocated packet buffers.
// Ownership transfers cleanly across the thread boundary: TryPush moves
// the caller's buffer in (the caller's copy is left empty), TryPop moves
// it back out to the caller (the queue's copy is left empty) -- there is
// never a shared pointer or a live alias on both sides, so there is no
// use-after-free or torn-frame hazard: each byte range is owned by
// exactly one side at any given time, transferred, never copied-in-place.
// Single internal std::mutex; both queues in this file are used as
// strict single-producer/single-consumer, so contention is a non-issue.
class BoundedPacketQueue {
public:
    explicit BoundedPacketQueue(size_t capacity) : capacity_(capacity) {}

    bool TryPush(std::vector<uint8_t>&& packet) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= capacity_) return false;
        queue_.push_back(std::move(packet));
        return true;
    }

    bool TryPop(std::vector<uint8_t>* out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) return false;
        *out = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

private:
    std::mutex mutex_;
    std::deque<std::vector<uint8_t>> queue_;
    size_t capacity_;
};

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

void WriteLe32(std::vector<uint8_t>* out, uint32_t value) {
    out->push_back(static_cast<uint8_t>(value));
    out->push_back(static_cast<uint8_t>(value >> 8u));
    out->push_back(static_cast<uint8_t>(value >> 16u));
    out->push_back(static_cast<uint8_t>(value >> 24u));
}

using LocalMpFrame = mpnet::Frame;

class LocalMpFrameQueue {
public:
    explicit LocalMpFrameQueue(size_t capacity) : capacity_(capacity) {}

    bool TryPush(LocalMpFrame&& frame) {
        if (queue_.size() >= capacity_) return false;
        queue_.push_back(std::move(frame));
        return true;
    }

    bool TryPop(LocalMpFrame* out) {
        if (queue_.empty()) return false;
        *out = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    void Clear() { queue_.clear(); }
    size_t Size() const { return queue_.size(); }
    const LocalMpFrame& At(size_t i) const { return queue_[i]; }
    void Erase(size_t i) {
        queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(i));
    }

    template <typename Pred>
    bool Any(Pred pred) const {
        for (const LocalMpFrame& f : queue_)
            if (pred(f)) return true;
        return false;
    }

private:
    std::deque<LocalMpFrame> queue_;
    size_t capacity_;
};

// Phase 0 latency lab knobs (see NdsLocalWirelessOptions in frontend.h).
struct LocalMpTuning {
    uint32_t delay_ms = 0;
    uint32_t jitter_ms = 0;
    uint32_t loss_pct = 0;
    bool late_replies = true;
    uint32_t reply_budget_us = 2000;
    bool stats_log = false;
    // NDS_LOCAL_MP_TRACE=1: one line per non-beacon management frame at
    // send, socket arrival, release to the guest, and guest pickup.
    bool trace = false;
    bool stay_awake = false;
    // Link: loopback reaches instances
    // on this machine only, lan also finds runners on the local network.
    bool lan = false;
    std::vector<mpnet::PeerAddr> peers;
};

#if NDS_ONLINE
// Netplay on: the online lobby's link and the UDP link side by side, so the
// runners on the local network stay in range next to the lobby's members.
// Lobby members have seat addresses (mpnet::SeatOf), everyone else is on
// the UDP link. Either link may fail to open; the other still works.
class DualLink : public mpnet::MpLink {
public:
    DualLink(std::unique_ptr<mpnet::MpLink> udp,
             std::unique_ptr<mpnet::MpLink> online)
        : udp_(std::move(udp)), online_(std::move(online)) {}

    bool Open() override {
        const bool udp = udp_->Open();
        const bool online = online_->Open();
        return udp || online;
    }
    void Close() override {
        udp_->Close();
        online_->Close();
    }
    bool IsOpen() const override {
        return udp_->IsOpen() || online_->IsOpen();
    }
    bool SendTo(const mpnet::PeerAddr& to, const uint8_t* data,
                size_t len) override {
        mpnet::MpLink& link = mpnet::SeatOf(to) >= 0 ? *online_ : *udp_;
        return link.IsOpen() && link.SendTo(to, data, len);
    }
    void SendDiscovery(const uint8_t* data, size_t len) override {
        if (udp_->IsOpen()) udp_->SendDiscovery(data, len);
        if (online_->IsOpen()) online_->SendDiscovery(data, len);
    }
    // Takes turns at which link goes first, so a busy one cannot starve
    // the other.
    int Recv(uint8_t* data, size_t capacity,
             mpnet::PeerAddr* from) override {
        mpnet::MpLink* first = udp_first_ ? udp_.get() : online_.get();
        mpnet::MpLink* second = udp_first_ ? online_.get() : udp_.get();
        udp_first_ = !udp_first_;
        int got = first->IsOpen() ? first->Recv(data, capacity, from) : 0;
        if (got > 0) return got;
        const int other =
            second->IsOpen() ? second->Recv(data, capacity, from) : 0;
        return other != 0 ? other : got;
    }
    // Waits on the UDP socket in short slices and checks the online queue
    // between them: a LAN datagram still wakes the wait at once, one from
    // the lobby within a slice (well below the relay's own latency).
    bool WaitReadable(int64_t timeout_us) override {
        if (!udp_->IsOpen()) return online_->WaitReadable(timeout_us);
        if (!online_->IsOpen()) return udp_->WaitReadable(timeout_us);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::microseconds(
                                  timeout_us > 0 ? timeout_us : 0);
        for (;;) {
            if (online_->WaitReadable(0)) return true;
            const int64_t left =
                std::chrono::duration_cast<std::chrono::microseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
            if (udp_->WaitReadable(std::min<int64_t>(
                    left > 0 ? left : 0, kSliceUs)))
                return true;
            if (left <= kSliceUs) return online_->WaitReadable(0);
        }
    }
    std::string Describe() const override {
        return udp_->Describe() + " + " + online_->Describe();
    }

private:
    static constexpr int64_t kSliceUs = 1000;
    std::unique_ptr<mpnet::MpLink> udp_;
    std::unique_ptr<mpnet::MpLink> online_;
    bool udp_first_ = true;
};
#endif

// Set once from a title's static initializer (nds_netplay_set_host_decoder).
std::atomic<NdsNetplayHostDecoder> g_netplay_host_decoder{nullptr};
std::atomic<NdsNetplayTitleMessageSource> g_netplay_title_source{nullptr};

// The BSSID the radio model is set to (an MP host's own MAC, a client's
// host's), all zero when none. Defined after g_bridge.
bool CurrentBssid(uint8_t out[6]);

// Between the radio model's MP_Begin and MP_End (Wifi power on / off).
std::atomic<bool> g_local_mp_radio_on{false};

class LocalMpTransport {
public:
    void Configure(bool enabled, uint32_t instance, uint16_t base_port,
                   const LocalMpTuning& tuning) {
        enabled_ = enabled && instance < kMaxInstances;
        instance_ = instance;
        base_port_ = base_port;
        tuning_ = tuning;
        base_tuning_ = tuning;
        rng_.seed(0x9E3779B9u ^ instance ^
                  static_cast<uint32_t>(std::chrono::steady_clock::now()
                                            .time_since_epoch()
                                            .count()));
    }

    ~LocalMpTransport() { StopNetThread(); }

    // Radio on (MP_Begin): opens the link and starts the network thread.
    void Begin() {
        if (!enabled_) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (LinkOpen()) return;
        }
        // A network thread whose relink failed has stopped on its own.
        StopNetThread();
        std::lock_guard<std::mutex> lock(mutex_);
        if (!OpenLocked()) return;
        stop_ = false;
        net_thread_ = std::thread([this] { NetLoop(); });
    }

    // Radio off (MP_End).
    void End() {
        StopNetThread();
        std::lock_guard<std::mutex> lock(mutex_);
        ResetLocked();
    }

private:
    void StopNetThread() {
        if (!net_thread_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        rx_cv_.notify_all();
        net_thread_.join();
    }

    // The network thread. The guest's radio calls only take frames from
    // packet_queue_ / reply_queue_ and send; everything that has to happen
    // on time whatever the guest is doing runs here: reading the link, the
    // latency lab, the reliability timers (acks, retransmits), hellos,
    // peer timeouts, chat and the move to a new link when Netplay is
    // switched on or off. The link is waited on without the lock; sends
    // from the emulation thread meanwhile are fine (UDP socket, or the
    // online link's own lock), and the link itself is only replaced or
    // closed by this thread or once it has stopped.
    void NetLoop() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stop_) {
#if NDS_ONLINE
            if (link_ && nds_online_link_epoch() != online_epoch_) {
                std::fprintf(stderr,
                             "[local_mp] inst=%u Netplay %s: new link\n",
                             static_cast<unsigned>(instance_),
                             nds_online_enabled() ? "on" : "off");
                ResetLocked();
                OpenLocked();
            }
#endif
            if (!LinkOpen()) break;
            PumpLocked();
            const auto now = std::chrono::steady_clock::now();
            // Capped: a send from the emulation thread may set an earlier
            // reliability deadline, and chat lines wait here too.
            auto wake = std::min(now + kNetPollInterval, NextServiceDeadline());
            if (!delayed_.empty() && delayed_.front().release < wake)
                wake = delayed_.front().release;
            mpnet::MpLink* link = link_.get();
            lock.unlock();
            const auto wait =
                std::chrono::duration_cast<std::chrono::microseconds>(
                    wake - std::chrono::steady_clock::now()).count();
            if (wait > 0) link->WaitReadable(wait);
            lock.lock();
        }
    }

    // What Begin did before the network thread: open the link, start the
    // session. With mutex_ held.
    bool OpenLocked() {
        tuning_ = base_tuning_;
        // Guests that do not wait for each other drift apart, so a radio
        // that sleeps by its own clock would miss the other's frames.
        if (tuning_.late_replies) tuning_.stay_awake = true;
        mpnet::UdpLinkConfig link_config;
        link_config.lan = tuning_.lan;
        link_config.instance = instance_;
        link_config.base_port = base_port_;
        link_config.peers = tuning_.peers;
        link_ = mpnet::MakeUdpLink(link_config);
#if NDS_ONLINE
        // Netplay on: the lobby's members come into range next to the
        // runners on the local network, and internet latency needs a radio
        // that stays awake and late replies (LateMask).
        online_epoch_ = nds_online_link_epoch();
        if (std::shared_ptr<mpnet::IceLink> online = nds_online_link()) {
            link_ = std::make_unique<DualLink>(
                std::move(link_), mpnet::MakeLinkView(std::move(online)));
            tuning_.stay_awake = true;
            online_link_ = true;
        }
#endif
        if (!link_->Open()) {
            link_.reset();
            return false;
        }
        link_open_.store(true, std::memory_order_relaxed);
        stay_awake_.store(tuning_.stay_awake, std::memory_order_relaxed);
        ++rx_seq_;
        // A fresh node id per session: peers tell a restarted runner from
        // the old one, and two machines may both run instance 0.
        uint32_t node = 0;
        while (node == 0)
            node = static_cast<uint32_t>(rng_()) ^
                   (static_cast<uint32_t>(rng_()) << 16u);
        rel_.Reset(node);
        rel_.set_stamp_sends(tuning_.delay_ms != 0 || tuning_.jitter_ms != 0);
        peers_.clear();

        std::fprintf(stderr,
            "[local_mp] enabled instance=%u node=%08x link=%s\n",
            static_cast<unsigned>(instance_), static_cast<unsigned>(node),
            link_->Describe().c_str());
        if (tuning_.delay_ms || tuning_.jitter_ms || tuning_.loss_pct ||
            tuning_.late_replies || tuning_.stay_awake) {
            std::fprintf(stderr,
                "[local_mp] latency lab: delay=%u ms jitter=%u ms loss=%u%% "
                "late_replies=%s reply_budget=%u us stay_awake=%s\n",
                static_cast<unsigned>(tuning_.delay_ms),
                static_cast<unsigned>(tuning_.jitter_ms),
                static_cast<unsigned>(tuning_.loss_pct),
                tuning_.late_replies ? "on" : "off",
                static_cast<unsigned>(tuning_.reply_budget_us),
                tuning_.stay_awake ? "on" : "off");
        }
        g_savestate_network_guard.SetLocalMpListening(true);
        stats_log_last_ = std::chrono::steady_clock::now();
        SnapshotStats(&stats_log_prev_);
        SendHellos(std::chrono::steady_clock::now());
        return true;
    }

    // What End did before the network thread: close the link, forget the
    // session. With mutex_ held. Wakes a guest waiting for a frame, which
    // then finds the link gone (or new).
    void ResetLocked() {
        link_open_.store(false, std::memory_order_relaxed);
        ++rx_seq_;
        rx_cv_.notify_all();
        g_savestate_network_guard.SetLocalMpListening(false);
        packet_queue_.Clear();
        packet_queued_.store(0, std::memory_order_relaxed);
        last_host_cmd_ts_ = 0;
        last_host_cmd_taken_ = 0;
        reply_queue_.Clear();
        for (auto& q : late_queue_) q.clear();
        for (auto& t : late_seen_) t = {};
        for (auto& t : late_polled_since_) t = {};
        for (auto& n : late_node_) n = 0;
        for (auto& t : reply_heard_) t = {};
        for (auto& t : poll_since_) t = {};
        poll_last_mask_ = 0;
        late_last_mask_ = 0;
        late_known_macs_ = 0;
        ForgetHostLocked();
        late_ack_only_ = 0;
        late_mask_used_ = 0;
        late_aid_known_ = 0;
        late_aid_online_ = 0;
        for (JoinOrigin& o : join_origin_) o = {};
        join_origin_next_ = 0;
        delayed_.clear();
        last_release_ = {};
        peers_.clear();
        nds_netplay_chat_set_lan_peers(0);
        rel_.Reset(0);
        if (link_) link_->Close();
        link_.reset();
        online_link_ = false;
        held_.clear();
        title_due_ = false;
        std::lock_guard<std::mutex> lock(title_mutex_);
        title_rx_.clear();
    }

public:
    // ---- lobby beacons (see wifi_net.h) ------------------------------------

    bool OwnBeacon(std::vector<uint8_t>* out) {
        std::lock_guard<std::mutex> lock(beacon_mutex_);
        if (!beacon_watch_.active() || own_beacon_.empty()) return false;
        if (out) *out = own_beacon_;
        return true;
    }

    void SetReplayBeacons(std::vector<std::vector<uint8_t>> frames) {
        std::lock_guard<std::mutex> lock(replay_mutex_);
        std::vector<ReplayBeacon> next;
        for (auto& f : frames) {
            if (f.size() < 12 + 24 + 12 || f.size() > kMaxFrameBytes) continue;
            ReplayBeacon b;
            b.frame = std::move(f);
            // Keep the pacing of a host that was already listed.
            for (const ReplayBeacon& old : replay_)
                if (std::memcmp(old.frame.data() + 12 + 16,
                                b.frame.data() + 12 + 16, 6) == 0)
                    b.last_given = old.last_given;
            next.push_back(std::move(b));
        }
        if (next.size() != replay_.size())
            std::fprintf(stderr, "[local_mp] inst=%u replaying %zu lobby "
                         "beacon(s)\n", static_cast<unsigned>(instance_),
                         next.size());
        replay_ = std::move(next);
    }

    bool TakeJoinRequest(uint8_t bssid[6]) {
        std::lock_guard<std::mutex> lock(replay_mutex_);
        if (!join_request_) return false;
        join_request_ = false;
        std::memcpy(bssid, join_bssid_, 6);
        return true;
    }

    void NoteRxChannel(int channel) {
        rx_channel_.store(channel, std::memory_order_relaxed);
    }

    // ---- the radio model's MP calls (emulation thread) ---------------------
    // Each holds mutex_ for its whole run, except while it waits for a
    // frame (rx_cv_).

    int SendPacket(uint8_t* data, int len, uint64_t timestamp) {
        std::unique_lock<std::mutex> lock(mutex_);
        EmuEnterLocked();
        return SendGeneric(lock, 0, data, len, timestamp);
    }

    int RecvPacket(uint8_t* data, uint64_t* timestamp) {
        std::unique_lock<std::mutex> lock(mutex_);
        EmuEnterLocked();
        return RecvPacketGeneric(lock, data, timestamp, false, /*beacon=*/true);
    }

    int SendCmd(uint8_t* data, int len, uint64_t timestamp) {
        std::unique_lock<std::mutex> lock(mutex_);
        EmuEnterLocked();
        return SendGeneric(lock, 1, data, len, timestamp);
    }

    int SendReply(uint8_t* data, int len, uint64_t timestamp, uint16_t aid) {
        std::unique_lock<std::mutex> lock(mutex_);
        EmuEnterLocked();
        return SendGeneric(lock, 2u | (static_cast<uint32_t>(aid) << 16u),
                           data, len, timestamp);
    }

    int SendAck(uint8_t* data, int len, uint64_t timestamp) {
        std::unique_lock<std::mutex> lock(mutex_);
        EmuEnterLocked();
        return SendGeneric(lock, 3, data, len, timestamp);
    }

    // A client does not wait for the frames of its host (Decoupled): it gets the next queued one or "nothing yet" (0) at once, as
    // a DS that hears nothing for a moment, and its guest keeps running.
    // DQ9's data sharing then just retries its step on a later frame.
    // The model calls this on every 8 us tick past NextSync, so the empty
    // case takes no lock. With late replies off, a client of a LAN host
    // waits for each frame instead.
    int RecvHostPacket(uint8_t* data, uint64_t* timestamp) {
        if (host_async_.load(std::memory_order_acquire) &&
            packet_queued_.load(std::memory_order_acquire) == 0) {
            diag_host_dry_polls_.fetch_add(1, std::memory_order_relaxed);
            const int64_t last =
                last_host_frame_ns_.load(std::memory_order_relaxed);
            if (last == 0 || SteadyNowNs() - last <=
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        kHostGoneAfter).count())
                return 0;
            std::unique_lock<std::mutex> lock(mutex_);
            if (packet_queued_.load(std::memory_order_relaxed) != 0 ||
                last_host_frame_ns_.load(std::memory_order_relaxed) != last)
                return 0;
            melonDS::Platform::Log(melonDS::Platform::Warn,
                "[local_mp] no host frame for %lld ms, host gone\n",
                static_cast<long long>(kHostGoneAfter.count()));
            ForgetHostLocked();
            return -1;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        EmuEnterLocked();
        const bool online = host_async_.load(std::memory_order_relaxed);
        if (online) CatchUpLocked();
        return RecvPacketGeneric(lock, data, timestamp, /*block=*/!online,
                                 /*beacon=*/false);
    }

    uint16_t RecvReplies(uint8_t* data, uint64_t timestamp, uint16_t aidmask) {
        std::unique_lock<std::mutex> lock(mutex_);
        EmuEnterLocked();
        NotePolled(aidmask, std::chrono::steady_clock::now());
        const uint16_t late = LateMask(aidmask);
        if (late != late_mask_used_) {
            std::fprintf(stderr,
                "[local_mp] inst=%u late replies for AIDs %04x, lockstep "
                "for %04x\n", static_cast<unsigned>(instance_),
                static_cast<unsigned>(late),
                static_cast<unsigned>(aidmask & ~late));
            // Coming from the plain lockstep path, which does not use the
            // late queues: start them clean.
            if (late_mask_used_ == 0) {
                for (auto& q : late_queue_) q.clear();
                late_last_mask_ = 0;
                late_ack_only_ = 0;
            }
            late_mask_used_ = late;
        }
        if (late)
            return RecvRepliesLate(lock, data, timestamp, aidmask,
                                   static_cast<uint16_t>(aidmask & ~late));
        uint16_t received = 0;
        const auto start = std::chrono::steady_clock::now();
        const auto deadline = start + kLockstepWait;
        stats_recv_replies_calls_.fetch_add(1, std::memory_order_relaxed);
        for (;;) {
            LocalMpFrame frame;
            if (!reply_queue_.TryPop(&frame)) {
                if ((received & aidmask) == aidmask) break;
                // A client gone quiet (its wifi went off, the app closed)
                // is not waited for: until WM drops its AID it would cost
                // every exchange the whole kLockstepWait.
                const uint16_t quiet = QuietMask(
                    static_cast<uint16_t>(aidmask & ~received),
                    std::chrono::steady_clock::now());
                if (((received | quiet) & aidmask) == aidmask) {
                    ++diag_quiet_skips_;
                    break;
                }
                // Woken as soon as the network thread queues a frame.
                // Sleeping a fixed tick here instead costs every MP
                // cmd/reply exchange a millisecond-scale round trip on
                // BOTH peers (the client waits the same way in
                // RecvPacketGeneric), and a video frame runs many MP
                // exchanges -- that is what capped local wireless at ~20
                // FPS while infrastructure-mode Wiimmfi (which never
                // blocks here) held 60.
                if (!WaitForRx(lock, deadline)) {
                    stats_recv_replies_timeouts_.fetch_add(
                        1, std::memory_order_relaxed);
                    break;
                }
                continue;
            }
            if (frame.timestamp + 32u < timestamp) {
                stats_stale_reply_drops_.fetch_add(
                    1, std::memory_order_relaxed);
                continue;
            }
            const uint16_t aid = static_cast<uint16_t>(frame.type >> 16u);
            if (aid == 0 || aid > 15) continue;
            if ((aidmask & (1u << aid)) == 0) continue;
            if (!frame.payload.empty()) {
                std::memcpy(&data[(aid - 1u) * 1024u],
                            frame.payload.data(), frame.payload.size());
            }
            received |= static_cast<uint16_t>(1u << aid);
            if ((received & aidmask) == aidmask) break;
        }
        stats_recv_replies_wait_us_.fetch_add(
            static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start).count()),
            std::memory_order_relaxed);
        MaybeLogStats();
        return received;
    }

    // Late-reply mode: the radio-level MP exchange is answered locally and
    // the data behind it travels with the link's latency, like a split
    // proxy. The host waits at most the budget, then hands the guest the
    // OLDEST queued reply of each client, one per cmd, so every reply a
    // client sent is delivered exactly once and in order. A client with
    // nothing queued yet but heard from recently, or newly polled (see
    // kLateJoinGrace), is reported as having
    // answered without a frame (TakeLateAckOnly; vendored patch 0027): it
    // did get the cmd, and its reply is still in flight. Reporting it
    // failed instead makes both WM ends retransmit data that is going to
    // arrive anyway, and collapsing a backlog to the newest reply loses
    // data that the ACK already confirmed; together those kept DQ9 on
    // "connecting" forever.
    //
    // The clients in `lockstep` (runners on the local network, see
    // LateMask) are answered as RecvReplies does: their reply to this cmd
    // is waited for up to kLockstepWait, a stale one is dropped, and one
    // still missing is reported missing.
    uint16_t RecvRepliesLate(std::unique_lock<std::mutex>& lock,
                             uint8_t* data, uint64_t timestamp,
                             uint16_t aidmask, uint16_t lockstep = 0) {
        const auto start = std::chrono::steady_clock::now();
        stats_recv_replies_calls_.fetch_add(1, std::memory_order_relaxed);
        // No hold for a slower client: its replies carry the stamp of the
        // host cmd they answer (SendGeneric), so they stay fresh however
        // slowly its guest runs, and the game's own data sharing waits for
        // its data while this guest keeps running.
        const auto budget_start = start;
        const auto deadline =
            budget_start + std::chrono::microseconds(tuning_.reply_budget_us);
        const auto lockstep_deadline = budget_start + kLockstepWait;
        bool gap_waited = false;
        for (;;) {
            SortLateReplies(timestamp);
            uint16_t ready = 0;
            for (uint32_t aid = 1; aid < 16; ++aid) {
                const uint16_t bit = static_cast<uint16_t>(1u << aid);
                auto& q = late_queue_[aid];
                if (lockstep & bit) DropLockstepStale(&q, timestamp);
                if (!q.empty()) ready |= bit;
            }
            if ((ready & aidmask) == aidmask) break;
            // A client gone quiet (it left, or its link is down) is not
            // waited for: it ends the wait as if ready, and its gap does
            // not count. The delivery below treats it as before.
            const uint16_t quiet = QuietMask(
                static_cast<uint16_t>(aidmask & ~ready),
                std::chrono::steady_clock::now());
            if (((ready | quiet) & aidmask) == aidmask) {
                ++diag_quiet_skips_;
                break;
            }
            const uint16_t late_missing =
                static_cast<uint16_t>(aidmask & ~lockstep & ~ready & ~quiet);
            if ((aidmask & lockstep & ~ready & ~quiet) != 0) {
                // A lockstep client's reply is due: wait for it. The late
                // clients' replies keep arriving meanwhile.
                if (!WaitForRx(lock, lockstep_deadline)) {
                    stats_recv_replies_timeouts_.fetch_add(
                        1, std::memory_order_relaxed);
                    break;
                }
                continue;
            }
            // A client whose next reply sits behind a lost datagram gets
            // waited for, not answered for: every reply fabricated below
            // while its real one is in flight leaves one more reply
            // queued for good (only the client's own empty replies can be
            // shed), and at 3 % loss that backlog grew past
            // kLateReplyWindowUs within seconds, so real replies were
            // dropped as stale and DQ9 hung on "connecting".
            const bool gap = LateGapPending(late_missing);
            if (gap && !gap_waited) {
                gap_waited = true;
                stats_late_gap_waits_.fetch_add(1, std::memory_order_relaxed);
            }
            if (!WaitForRx(lock, gap ? budget_start + kLateGapWait : deadline)) {
                stats_recv_replies_timeouts_.fetch_add(
                    1, std::memory_order_relaxed);
                break;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        uint16_t received = 0;
        uint16_t ack_only = 0;
        for (uint32_t aid = 1; aid < 16; ++aid) {
            const uint16_t bit = static_cast<uint16_t>(1u << aid);
            if ((aidmask & bit) == 0) continue;
            if ((late_last_mask_ & bit) == 0) late_polled_since_[aid] = now;
            auto& q = late_queue_[aid];
            DropStaleDefaultReplies(&q, timestamp);
            // Jitter and every reply answered for (below) leave a standing
            // backlog, and every queued reply is one more cmd of delay.
            // Empty default replies carry no data, so they are the ones to
            // shed, wherever they sit: the replies with data keep their
            // order.
            if (lockstep & bit) DropLockstepStale(&q, timestamp);
            for (size_t i = 0; (lockstep & bit) == 0 &&
                               q.size() > kLateBacklogTarget && i < q.size();) {
                if (!IsDefaultReply(q[i])) {
                    ++i;
                    continue;
                }
                q.erase(q.begin() + static_cast<std::ptrdiff_t>(i));
                stats_late_trimmed_.fetch_add(1, std::memory_order_relaxed);
            }
            if (!q.empty()) {
                LocalMpFrame& frame = q.front();
                if (!frame.payload.empty()) {
                    std::memcpy(&data[(aid - 1u) * 1024u],
                                frame.payload.data(), frame.payload.size());
                }
                if (frame.timestamp + 32u < timestamp)
                    stats_late_replies_.fetch_add(
                        1, std::memory_order_relaxed);
                if (frame.payload.size() >= 12u + 24u)
                    late_reply_seq_[aid] = static_cast<uint16_t>(
                        (frame.payload[12 + 22] |
                         (frame.payload[12 + 23] << 8)) >> 4);
                q.pop_front();
                received |= bit;
            } else if ((lockstep & bit) == 0 && LateClientPresent(aid, now)) {
                // The client did get this cmd; its reply is still in
                // flight. Hand WM the empty reply the client's radio sends
                // on its own when nothing is queued: WM only treats a
                // reply frame as an answer and otherwise re-sends the cmd
                // at once (same sequence number). The client's hardware
                // filters that duplicate out of its RX ring but still
                // retires its previous reply, so DQ9's WL code on ARM7
                // finds a reply finished outside an MP cmd, raises status
                // 0x80 (0x037FA0F0) and WM disconnects (reason 0x8003).
                // Without the client's MAC yet, fall back to answering
                // without a frame (TakeLateAckOnly).
                if (FabricateDefaultReply(aid, &data[(aid - 1u) * 1024u]))
                    received |= bit;
                else
                    ack_only |= bit;
                stats_late_ack_only_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        late_last_mask_ = aidmask;
        late_ack_only_ = ack_only;
        stats_recv_replies_wait_us_.fetch_add(
            static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    now - start).count()),
            std::memory_order_relaxed);
        MaybeLogStats();
        return received;
    }

    // Clients the last RecvReplies reported as answered without a frame.
    // Read once per exchange by the vendored Wifi model.
    uint16_t TakeLateAckOnly() {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint16_t mask = late_ack_only_;
        late_ack_only_ = 0;
        return mask;
    }

    // Any thread: only Configure's settings and the link_open_ flag.
    bool TraceEnabled() const {
        return base_tuning_.trace &&
               link_open_.load(std::memory_order_relaxed);
    }

    // Once per presented frame, from the frontend thread.
    void FrameTick() {
        std::lock_guard<std::mutex> lock(beacon_mutex_);
        const auto now = std::chrono::steady_clock::now();
        if (beacon_watch_.Poll(now) == mpnet::BeaconWatch::Event::kStopped) {
            std::fprintf(stderr,
                "[local_mp] host beacon inst=%u stopped after %llu beacons\n",
                static_cast<unsigned>(instance_),
                static_cast<unsigned long long>(beacon_watch_.count()));
            beacon_unlogged_ = 0;
            if (host_valid_)
                std::fprintf(stderr, "[netplay] host closed inst=%u\n",
                             static_cast<unsigned>(instance_));
            host_valid_ = false;
            return;
        }
        if (base_tuning_.trace && beacon_unlogged_ != 0 &&
            beacon_watch_.active() &&
            now - beacon_logged_at_ >= kBeaconLogInterval)
            LogBeacon("changed", now);
    }

    bool HostInfo(NdsNetplayHostInfo* out) {
        std::lock_guard<std::mutex> lock(beacon_mutex_);
        if (!host_valid_ || !beacon_watch_.active()) return false;
        if (out) *out = host_info_;
        return true;
    }

    bool InhibitPowerDown() const {
        return stay_awake_.load(std::memory_order_relaxed) &&
               link_open_.load(std::memory_order_relaxed);
    }

    void SnapshotStats(NdsLocalMpStats* out) const {
        out->enabled = enabled_;
        out->frames_sent =
            stats_frames_sent_.load(std::memory_order_relaxed);
        out->frames_received =
            stats_frames_received_.load(std::memory_order_relaxed);
        out->recv_replies_calls =
            stats_recv_replies_calls_.load(std::memory_order_relaxed);
        out->recv_replies_timeouts =
            stats_recv_replies_timeouts_.load(std::memory_order_relaxed);
        out->recv_replies_wait_us =
            stats_recv_replies_wait_us_.load(std::memory_order_relaxed);
        out->recv_host_calls =
            stats_recv_host_calls_.load(std::memory_order_relaxed);
        out->recv_host_timeouts =
            stats_recv_host_timeouts_.load(std::memory_order_relaxed);
        out->recv_host_wait_us =
            stats_recv_host_wait_us_.load(std::memory_order_relaxed);
        out->stale_reply_drops =
            stats_stale_reply_drops_.load(std::memory_order_relaxed);
        out->late_replies =
            stats_late_replies_.load(std::memory_order_relaxed);
        out->late_ack_only =
            stats_late_ack_only_.load(std::memory_order_relaxed);
        out->late_gap_waits =
            stats_late_gap_waits_.load(std::memory_order_relaxed);
        out->late_trimmed =
            stats_late_trimmed_.load(std::memory_order_relaxed);
        out->injected_drops =
            stats_injected_drops_.load(std::memory_order_relaxed);
        out->bytes_sent = stats_bytes_sent_.load(std::memory_order_relaxed);
        out->bytes_received =
            stats_bytes_received_.load(std::memory_order_relaxed);
        out->wire_bytes_sent =
            stats_wire_bytes_sent_.load(std::memory_order_relaxed);
        out->wire_bytes_received =
            stats_wire_bytes_received_.load(std::memory_order_relaxed);
        out->rel_retransmits =
            stats_rel_retransmits_.load(std::memory_order_relaxed);
        out->rel_duplicates =
            stats_rel_duplicates_.load(std::memory_order_relaxed);
        out->rel_reordered =
            stats_rel_reordered_.load(std::memory_order_relaxed);
        out->rel_gap_skips =
            stats_rel_gap_skips_.load(std::memory_order_relaxed);
        out->rel_give_ups =
            stats_rel_give_ups_.load(std::memory_order_relaxed);
        out->rel_held = stats_rel_held_.load(std::memory_order_relaxed);
        out->rel_fast_retransmits =
            stats_rel_fast_retransmits_.load(std::memory_order_relaxed);
        out->rel_recovered =
            stats_rel_recovered_.load(std::memory_order_relaxed);
        out->rel_redundant_bytes =
            stats_rel_redundant_bytes_.load(std::memory_order_relaxed);
        out->rel_redundancy =
            stats_rel_redundancy_.load(std::memory_order_relaxed);
        out->peers = stats_peers_.load(std::memory_order_relaxed);
        for (int i = 0; i < 4; ++i) {
            out->sent_by_type[i] =
                stats_sent_by_type_[i].load(std::memory_order_relaxed);
            out->received_by_type[i] =
                stats_received_by_type_[i].load(std::memory_order_relaxed);
        }
        for (int i = 0; i < 7; ++i) {
            out->reply_latency_ms[i] =
                stats_reply_latency_[i].load(std::memory_order_relaxed);
            out->turnaround_ms[i] =
                stats_turnaround_[i].load(std::memory_order_relaxed);
        }
    }

private:
    static constexpr uint32_t kMaxInstances = mpnet::kMaxInstances;
    static constexpr size_t kMaxFrameBytes = mpnet::kMaxPayloadBytes;
    static constexpr size_t kQueueCapacity = 1024;
    // Peers: at most the other 15 radios in range. One unheard from for
    // kPeerTimeout is gone (hellos keep idle peers alive every
    // kHelloInterval).
    static constexpr size_t kMaxPeers = 15;
    static constexpr std::chrono::milliseconds kHelloInterval{1000};
    static constexpr std::chrono::milliseconds kPeerTimeout{5000};
    // Datagram type of a title message (SendTitleMessage), next to the
    // radio's 0-3; never handed to the radio model.
    static constexpr uint32_t kTypeTitle = 4;
    static constexpr size_t kTitleMessageMax = 256;
    // Datagram type of a chat line (net/netplay_chat.h); never handed to
    // the radio model either. Payload: BSSID, name length (u8), name, text.
    static constexpr uint32_t kTypeChat = 5;
    // Longest a join request holds the guest (AwaitJoinAnswer): well
    // above a LAN or internet round trip, short enough that a host that
    // never answers costs one hitch.
    static constexpr std::chrono::milliseconds kJoinAnswerWait{500};
    static constexpr size_t kDelayedCapacity = 8192;
    // A late reply older than this (host guest time minus the stamp of the
    // cmd it answers) is a previous session's: a round trip plus the
    // client's backlog stays well inside it.
    static constexpr uint64_t kLateReplyWindowUs = 2000000;
    static constexpr size_t kLateQueueCapacity = 256;
    static constexpr size_t kLateBacklogTarget = 2;
    // How long after its last reply a client still counts as present for
    // TakeLateAckOnly. Well above any relay round trip, well below WM's
    // own MP lifetime, so a client that really left is still reported.
    static constexpr std::chrono::milliseconds kLateAliveWindow{500};
    // A client silent this long is not waited for any more, late or
    // lockstep (QuietMask): its replies come once per cmd, so a client still
    // there is heard from many times over within it. One that left would
    // otherwise cost every exchange the whole reply budget until
    // kPeerTimeout drops it.
    static constexpr std::chrono::milliseconds kLateQuietAfter{250};
    // A client that has just joined is polled for a whole round trip
    // before its first reply can arrive (7+ cmds at 100 ms). Reporting
    // those cmds failed brings back the retransmissions and duplicates
    // late mode exists to avoid, in the middle of the game's own join
    // handshake. It gets this long to send its first reply.
    static constexpr std::chrono::milliseconds kLateJoinGrace{2000};
    static constexpr std::chrono::milliseconds kHostGoneAfter{2000};
    // Longest the host waits for a client's reply held behind a lost
    // datagram (a retransmission takes about RTO + one-way delay).
    static constexpr std::chrono::milliseconds kLateGapWait{600};
    // RecvReplies' wait for a lockstep client's reply.
    static constexpr std::chrono::milliseconds kLockstepWait{25};
    // Host frames (a cmd and its ack per exchange) a client of a decoupled
    // host lets queue before CatchUpLocked skips exchanges: ~4 exchanges,
    // ~70 ms of the host's time.
    static constexpr size_t kCatchUpBacklog = 8;

    // Whether a polled client with nothing queued still counts as having
    // answered (TakeLateAckOnly): heard from recently, or newly polled
    // and not heard from since.
    bool LateClientPresent(uint32_t aid,
                           std::chrono::steady_clock::time_point now) const {
        const auto seen = late_seen_[aid];
        const auto polled = late_polled_since_[aid];
        if (seen.time_since_epoch().count() != 0 && seen >= polled)
            return now - seen < kLateAliveWindow;
        return now - polled < kLateJoinGrace;
    }

    // Notes the AIDs the host starts polling (RecvReplies, both paths): a
    // client's polling stretch starts when its AID enters the cmd's mask.
    void NotePolled(uint16_t aidmask,
                    std::chrono::steady_clock::time_point now) {
        const uint16_t fresh = static_cast<uint16_t>(aidmask & ~poll_last_mask_);
        for (uint32_t aid = 1; aid < 16; ++aid)
            if (fresh & (1u << aid)) poll_since_[aid] = now;
        poll_last_mask_ = aidmask;
    }

    // The clients in `mask` (late or lockstep) not to wait for: no reply
    // arrived for kLateQuietAfter, or none in this polling stretch and past
    // kLateJoinGrace (a client that has just joined still gets its grace:
    // the game's join handshake needs those first replies). Every reply
    // counts, stale ones too (Deliver), so a slow client is never quiet.
    uint16_t QuietMask(uint16_t mask,
                       std::chrono::steady_clock::time_point now) const {
        uint16_t quiet = 0;
        for (uint32_t aid = 1; aid < 16; ++aid) {
            if ((mask & (1u << aid)) == 0) continue;
            const auto heard = reply_heard_[aid];
            const auto polled = poll_since_[aid];
            const bool polled_set = polled.time_since_epoch().count() != 0;
            bool q;
            if (heard.time_since_epoch().count() != 0 &&
                (!polled_set || heard >= polled))
                q = now - heard > kLateQuietAfter;
            else
                q = polled_set && now - polled > kLateJoinGrace;
            if (q) quiet |= static_cast<uint16_t>(1u << aid);
        }
        return quiet;
    }

    // A lockstep client's replies to earlier cmds are not this one's
    // (RecvReplies' own check).
    void DropLockstepStale(std::deque<LocalMpFrame>* q, uint64_t timestamp) {
        while (!q->empty() && q->front().timestamp + 32u < timestamp) {
            q->pop_front();
            stats_stale_reply_drops_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Some client in `mask` has frames held behind a gap in its stream.
    bool LateGapPending(uint16_t mask) const {
        for (uint32_t aid = 1; aid < 16; ++aid) {
            if ((mask & (1u << aid)) && late_node_[aid] &&
                rel_.HasGap(late_node_[aid]))
                return true;
        }
        return false;
    }

    // Moves arrived replies into per-client FIFOs (late mode only).
    void SortLateReplies(uint64_t timestamp) {
        const auto now = std::chrono::steady_clock::now();
        LocalMpFrame frame;
        while (reply_queue_.TryPop(&frame)) {
            const uint32_t aid = frame.type >> 16u;
            // aid 0 is the blank a client sends when the cmd did not poll
            // it; it answers nothing.
            if (aid == 0 || aid > 15) continue;
            diag_reply_age_max_us_ = std::max(
                diag_reply_age_max_us_,
                static_cast<int64_t>(timestamp - frame.timestamp));
            if (frame.timestamp + kLateReplyWindowUs < timestamp &&
                IsDefaultReply(frame)) {
                stats_stale_reply_drops_.fetch_add(
                    1, std::memory_order_relaxed);
                continue;
            }
            late_seen_[aid] = now;
            late_node_[aid] = frame.node;
            auto& q = late_queue_[aid];
            if (q.size() >= kLateQueueCapacity) {
                // Full: shed an empty reply if there is one, else the oldest.
                auto victim = std::find_if(q.begin(), q.end(),
                                           IsDefaultReply);
                q.erase(victim != q.end() ? victim : q.begin());
                stats_stale_reply_drops_.fetch_add(
                    1, std::memory_order_relaxed);
            }
            q.push_back(std::move(frame));
        }
    }

    // A late reply older than kLateReplyWindowUs is let go only when it is
    // the client's empty one. One that carries data is the client's share
    // of a data-sharing step (DQ9): the client has already moved on and
    // never sends it again, and the host's game waits for it for good, so
    // a burst of lateness on the link (a 4G stall) would hang the game.
    // Another session's replies never reach here: the queues are emptied
    // on reset, on the switch to late mode and when an AID is given out.
    void DropStaleDefaultReplies(std::deque<LocalMpFrame>* q,
                                 uint64_t timestamp) {
        for (auto it = q->begin(); it != q->end();) {
            if (it->timestamp + kLateReplyWindowUs < timestamp &&
                IsDefaultReply(*it)) {
                it = q->erase(it);
                stats_stale_reply_drops_.fetch_add(
                    1, std::memory_order_relaxed);
            } else {
                ++it;
            }
        }
    }

    // An association response this host sends (802.11 management subtype
    // 1, status 0) names a client's MAC and AID: what FabricateDefaultReply
    // needs to answer for that client.
    void NoteAssocResponse(const uint8_t* p, int len) {
        if (len < 12 + 24 + 6) return;
        const unsigned fc = p[12] | (p[13] << 8);
        if ((fc & 0x00FC) != 0x0010) return;
        const unsigned status = p[12 + 24 + 2] | (p[12 + 24 + 3] << 8);
        const unsigned aid = (p[12 + 24 + 4] | (p[12 + 24 + 5] << 8)) & 0x3FFFu;
        if (status != 0 || aid == 0 || aid > 15) return;
        std::memcpy(late_client_mac_[aid], p + 12 + 4, 6);
        std::memcpy(late_bssid_, p + 12 + 16, 6);
        late_channel_ = p[9];
        late_known_macs_ |= static_cast<uint16_t>(1u << aid);
        late_reply_seq_[aid] = 0;
        late_queue_[aid].clear();  // a previous holder's replies
        late_aid_known_ &= static_cast<uint16_t>(~(1u << aid));
        for (const JoinOrigin& o : join_origin_)
            if (o.used && std::memcmp(o.mac, p + 12 + 4, 6) == 0)
                SetAidOnline(aid, o.online);
    }

    // Writes the client hardware's automatic empty reply (the layout of
    // Wifi::SendMPDefaultReply) for `aid` into `out`. Its sequence number is
    // half the space away from the client's own, so neither ever repeats
    // the other's.
    bool FabricateDefaultReply(uint32_t aid, uint8_t* out) {
        if ((late_known_macs_ & (1u << aid)) == 0) return false;
        static const uint8_t kMpReplyMac[6] = {0x03, 0x09, 0xBF,
                                               0x00, 0x00, 0x10};
        std::memset(out, 0, 12 + 28);
        out[8] = 0x14;
        out[9] = late_channel_;
        out[0xA] = 28;
        out[0xC] = 0x58;
        out[0xD] = 0x01;
        out[0xE] = 0xF0;
        std::memcpy(out + 0xC + 4, late_bssid_, 6);
        std::memcpy(out + 0xC + 10, late_client_mac_[aid], 6);
        std::memcpy(out + 0xC + 16, kMpReplyMac, 6);
        const uint16_t seq =
            static_cast<uint16_t>((late_reply_seq_[aid] + 0x800u) & 0x0FFFu);
        out[0xC + 22] = static_cast<uint8_t>((seq << 4) & 0xFF);
        out[0xC + 23] = static_cast<uint8_t>(seq >> 4);
        return true;
    }

    // The client hardware's automatic empty reply (Wifi::SendMPDefaultReply):
    // frame control 0x0158 and a bare 24-byte header + FCS, no data.
    static bool IsDefaultReply(const LocalMpFrame& frame) {
        return frame.payload.size() == 12u + 28u &&
               (frame.payload[12] | (frame.payload[13] << 8)) == 0x0158;
    }

    struct DelayedFrame {
        std::chrono::steady_clock::time_point release;
        LocalMpFrame frame;
    };

    int RecvPacketGeneric(std::unique_lock<std::mutex>& lock, uint8_t* data,
                          uint64_t* timestamp, bool block, bool beacon) {
        const auto start = std::chrono::steady_clock::now();
        const auto deadline = start + std::chrono::milliseconds(25);
        if (block)
            stats_recv_host_calls_.fetch_add(1, std::memory_order_relaxed);
        MaybeLogStats();
        for (;;) {
            LocalMpFrame frame;
            if (!packet_queue_.TryPop(&frame)) {
                if (!block) {
                    if (timestamp) *timestamp = 0;
                    return beacon ? GiveReplayBeacon(data) : 0;
                }
                // See RecvReplies: wake on the frame's arrival, never on a
                // sleep tick. The client sits here at every NextSync point
                // waiting for the host's next MP frame, so this wait's
                // latency directly paces BOTH instances.
                if (WaitForRx(lock, deadline)) continue;
                stats_recv_host_timeouts_.fetch_add(
                    1, std::memory_order_relaxed);
                RecordHostWait(start);
                // The model calls this on every 8 us tick past NextSync
                // until a host frame arrives, so a host that is gone would
                // stall the client 25 ms per tick, i.e. forever. After a
                // stretch with no host traffic at all, report it gone (< 0):
                // the model leaves MP mode and the game sees the link drop.
                if (last_host_frame_wall_.time_since_epoch().count() != 0 &&
                    std::chrono::steady_clock::now() - last_host_frame_wall_ >
                        kHostGoneAfter) {
                    melonDS::Platform::Log(melonDS::Platform::Warn,
                        "[local_mp] no host frame for %lld ms, host gone\n",
                        static_cast<long long>(kHostGoneAfter.count()));
                    ForgetHostLocked();
                    return -1;
                }
                return 0;
            }
            packet_queued_.fetch_sub(1, std::memory_order_relaxed);
            if (tuning_.trace)
                TraceFrame("rx-take", frame.type, frame.payload.data(),
                           static_cast<int>(frame.payload.size()));
            if (timestamp) *timestamp = frame.timestamp;
            // The model holds a frame until the client's clock reaches its
            // stamp. A client of a decoupled host does not wait for it
            // (RecvHostPacket), so when it runs slower its clock falls
            // further behind the host's stamps every second and each cmd
            // is held longer, until the game gives up on the link. Once it
            // has heard the host's first cmd, every frame of that host is
            // due on arrival instead (a stamp in the past is clamped to
            // now), whichever of the model's two RX paths takes it (both
            // pop packet_queue_): a cmd, ack or beacon held into the
            // future also moves the client's next look for cmds (NextSync)
            // there. The association response keeps its stamp: it sets the
            // client's clock.
            const uint32_t low = frame.type & 0xFFFFu;
            const bool due_now =
                host_async_.load(std::memory_order_relaxed) &&
                Decoupled(frame.from) &&
                (low == 1u || low == 3u ||
                 (low == 0u && frame.payload.size() >= 14u &&
                  (frame.payload[12] & 0xFCu) != 0x10u));
            if (due_now && timestamp) *timestamp = 1;
            if (low == 1u) {
                last_host_cmd_ts_ = frame.timestamp;
                last_host_cmd_taken_ = scheduler_system_timestamp();
            }
            diag_backlog_max_ =
                std::max(diag_backlog_max_, packet_queue_.Size());
            if (!frame.payload.empty())
                std::memcpy(data, frame.payload.data(), frame.payload.size());
            // An ack's first word is how long the client may run before the
            // host's next cmd (Wifi::SendMPAck, up to the next beacon), in
            // the host's time. Taken on arrival that promise is void: the
            // host does not wait for this client, and its next cmds may
            // already be queued. Zero, so the client looks again at once.
            if (due_now && low == 3u && frame.payload.size() >= 4u)
                std::memset(data, 0, 4);
            if (block) RecordHostWait(start);
            return static_cast<int>(frame.payload.size());
        }
    }

    static int64_t SteadyNowNs() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // A client of a decoupled host that runs slower than the host takes its
    // cmds at its own guest pace, so they pile up here and every reply it
    // sends grows older. Past kCatchUpBacklog queued frames it skips
    // exchanges it can afford to miss, oldest first, as a real DS would
    // miss one out of range: a cmd with no port data (WM header 0x8000 or
    // 0x0000, nothing after it), or a cmd whose identical copy (the host's WM
    // re-sending the same data) is queued behind it, each with the host's
    // ack that follows it. A cmd carrying data seen once is never skipped,
    // nor the newest cmd (the client must have one to send its own data
    // in reply to, or the game's data sharing stalls). With mutex_ held.
    void CatchUpLocked() {
        const auto is_cmd = [](const LocalMpFrame& f) {
            return (f.type & 0xFFFFu) == 1u;
        };
        const auto body_equal = [](const LocalMpFrame& a,
                                   const LocalMpFrame& b) {
            return a.payload.size() == b.payload.size() &&
                   a.payload.size() > 12u + 24u &&
                   std::memcmp(a.payload.data() + 12 + 24,
                               b.payload.data() + 12 + 24,
                               a.payload.size() - 12u - 24u) == 0;
        };
        while (packet_queue_.Size() > kCatchUpBacklog) {
            const size_t n = packet_queue_.Size();
            size_t newest_cmd = n;
            for (size_t i = n; i-- > 0;)
                if (is_cmd(packet_queue_.At(i))) {
                    newest_cmd = i;
                    break;
                }
            if (newest_cmd == n) return;
            size_t victim = n;
            for (size_t i = 0; i < newest_cmd && victim == n; ++i) {
                const LocalMpFrame& f = packet_queue_.At(i);
                if (!is_cmd(f)) continue;
                const auto& p = f.payload;
                // Bit 15 of the WM header toggles from packet to packet
                // (datasets and replies too); the rest is 0 when empty.
                if (p.size() == 12u + 24u + 10u && p[40] == 0x00 &&
                    (p[41] & 0x7F) == 0x00) {
                    victim = i;
                    break;
                }
                for (size_t j = i + 1; j <= newest_cmd; ++j)
                    if (is_cmd(packet_queue_.At(j)) &&
                        body_equal(f, packet_queue_.At(j))) {
                        victim = i;
                        break;
                    }
            }
            if (victim == n) return;
            if (tuning_.trace)
                TraceFrame("tx-skip", packet_queue_.At(victim).type,
                           packet_queue_.At(victim).payload.data(),
                           static_cast<int>(
                               packet_queue_.At(victim).payload.size()));
            packet_queue_.Erase(victim);
            packet_queued_.fetch_sub(1, std::memory_order_relaxed);
            if (victim < packet_queue_.Size() &&
                (packet_queue_.At(victim).type & 0xFFFFu) == 3u) {
                packet_queue_.Erase(victim);
                packet_queued_.fetch_sub(1, std::memory_order_relaxed);
            }
            ++diag_catchup_drops_;
        }
    }

    // The host was declared gone: forget when it was last heard (and that
    // whether to wait for it, until its next cmd). With mutex_ held.
    void ForgetHostLocked() {
        last_host_frame_wall_ = {};
        last_host_frame_ns_.store(0, std::memory_order_relaxed);
        host_async_.store(false, std::memory_order_relaxed);
    }

    // A lobby beacon due on the channel the guest listens on, or 0. Only on
    // the Netplay link with no lobby member in range: once a lobby is
    // joined, its host's own beacons come through the link. Runners on the
    // local network do not count.
    int GiveReplayBeacon(uint8_t* data) {
        if (!online_link_ || !LinkOpen() || OnlinePeerInRange()) return 0;
        const int channel = rx_channel_.load(std::memory_order_relaxed);
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(replay_mutex_);
        for (ReplayBeacon& b : replay_) {
            if (b.frame[9] != channel || now - b.last_given < kReplayInterval)
                continue;
            b.last_given = now;
            std::memcpy(data, b.frame.data(), b.frame.size());
            return static_cast<int>(b.frame.size());
        }
        return 0;
    }

    // Called with a management frame the guest is sending while nobody is
    // in range: an authentication or association request to a replayed
    // beacon's BSSID asks to join that lobby. The frame is kept and sent
    // once the host is in range, so the game's first attempt can work.
    // An authentication request (transaction sequence 1 or 3) or a
    // (re)association request: a client asking a host to let it join.
    static bool IsJoinRequest(const uint8_t* p, int len) {
        if (len < 12 + 24 + 4) return false;
        const unsigned fc = p[12] | (p[13] << 8);
        if ((fc & 0x000C) != 0) return false;  // management only
        const unsigned subtype = fc & 0x00F0;
        if (subtype == 0x0000 || subtype == 0x0020) return true;
        if (subtype != 0x00B0) return false;
        return ((p[12 + 24 + 2] | (p[12 + 24 + 3] << 8)) & 1u) != 0;
    }

    // What ends a client's wait after a join request: the host's
    // authentication answer (even sequence), its (re)association response,
    // or a deauthentication / disassociation, addressed to `client`.
    static bool IsJoinAnswer(const LocalMpFrame& frame,
                             const uint8_t* client) {
        const std::vector<uint8_t>& p = frame.payload;
        if ((frame.type & 0xFFFFu) != 0u || p.size() < 12 + 24 + 4)
            return false;
        const unsigned fc = p[12] | (p[13] << 8);
        if ((fc & 0x000C) != 0) return false;
        if (std::memcmp(p.data() + 12 + 4, client, 6) != 0) return false;
        switch (fc & 0x00F0) {
        case 0x0010: case 0x0030: case 0x00A0: case 0x00C0:
            return true;
        case 0x00B0:
            return ((p[12 + 24 + 2] | (p[12 + 24 + 3] << 8)) & 1u) == 0;
        default:
            return false;
        }
    }

    // A join request was just sent to a peer in range. Hold the guest until
    // the host's answer is in the queue (or kJoinAnswerWait passes): on
    // hardware it comes back within microseconds, while the client's
    // firmware still listens for it. Over a real network, and more so on a
    // runner below full speed whose radio sleeps between beacons, it came
    // back ~100 ms of guest time later. The game ignored that late answer,
    // never sent its association request and showed a communication error.
    // Stopping guest time for the round trip makes the answer arrive as
    // it would on hardware.
    void AwaitJoinAnswer(std::unique_lock<std::mutex>& lock,
                         const uint8_t* client) {
        const auto start = std::chrono::steady_clock::now();
        const auto deadline = start + kJoinAnswerWait;
        bool answered = false;
        for (;;) {
            if (!LinkOpen()) break;
            if (packet_queue_.Any([client](const LocalMpFrame& f) {
                    return IsJoinAnswer(f, client);
                })) {
                answered = true;
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline ||
                !WaitForRx(lock, deadline))
                break;
        }
        if (tuning_.trace || !answered)
            std::fprintf(stderr,
                "[local_mp] inst=%u join request: %s after %.1f ms\n",
                static_cast<unsigned>(instance_),
                answered ? "answered" : "no answer",
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count());
    }

    void NoteJoinAttempt(const LocalMpFrame& frame) {
        const std::vector<uint8_t>& p = frame.payload;
        if (!online_link_ || p.size() < 12 + 24) return;
        const unsigned fc = p[12] | (p[13] << 8);
        if ((fc & 0x000C) != 0) return;  // management only
        const unsigned subtype = fc & 0x00F0;
        if (subtype != 0x00B0 && subtype != 0x0000 && subtype != 0x0020)
            return;  // authentication, (re)association request
        const uint8_t* to = p.data() + 12 + 4;
        std::lock_guard<std::mutex> lock(replay_mutex_);
        bool listed = false;
        for (const ReplayBeacon& b : replay_)
            if (std::memcmp(b.frame.data() + 12 + 16, to, 6) == 0)
                listed = true;
        if (!listed) return;
        if (!join_request_ || std::memcmp(join_bssid_, to, 6) != 0) {
            std::fprintf(stderr,
                "[local_mp] inst=%u join request to lobby host "
                "%02x:%02x:%02x:%02x:%02x:%02x\n",
                static_cast<unsigned>(instance_), to[0], to[1], to[2], to[3],
                to[4], to[5]);
        }
        join_request_ = true;
        std::memcpy(join_bssid_, to, 6);
        if (held_.size() >= kMaxHeld) held_.pop_front();
        held_.push_back(HeldFrame{std::chrono::steady_clock::now(), frame});
    }

    // The first peer after a join request: hand it the requests the game
    // made while the lobby was still being joined.
    void FlushHeld(std::chrono::steady_clock::time_point now) {
        if (held_.empty()) return;
        size_t sent = 0;
        while (!held_.empty()) {
            HeldFrame h = std::move(held_.front());
            held_.pop_front();
            if (now - h.at > kHeldLifetime) continue;
            rel_.Send(&h.frame, true, now, PeerSender());
            ++sent;
        }
        if (sent)
            std::fprintf(stderr, "[local_mp] inst=%u sent %zu held join "
                         "frame(s) to the lobby host\n",
                         static_cast<unsigned>(instance_), sent);
    }

    // Start of every radio call (emulation thread, mutex_ held): what the
    // network thread needs from the guest's side.
    void EmuEnterLocked() {
        has_bssid_ = CurrentBssid(bssid_);
        if (title_due_) {
            title_due_ = false;
            SendTitleMessageNow(std::chrono::steady_clock::now());
        }
    }

    // The radio's BSSID as of its last MP call (CurrentBssid is the
    // emulation thread's to read).
    bool SessionBssid(uint8_t out[6]) const {
        if (!has_bssid_) return false;
        std::memcpy(out, bssid_, 6);
        return true;
    }

    void RecordHostWait(std::chrono::steady_clock::time_point start) {
        stats_recv_host_wait_us_.fetch_add(
            static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start).count()),
            std::memory_order_relaxed);
    }

    // Waits (mutex_ released) until the network thread queues a frame for
    // the guest, the link is closed or replaced, or `deadline` passes.
    // True = something arrived, re-check the queues; false = deadline
    // reached, or no link. Wakes on arrival at once; the timeout only bites
    // when the peer is genuinely absent.
    bool WaitForRx(std::unique_lock<std::mutex>& lock,
                   std::chrono::steady_clock::time_point deadline) {
        if (!LinkOpen()) return false;
        const uint64_t seen = rx_seq_;
        return rx_cv_.wait_until(lock, deadline,
                                 [&] { return rx_seq_ != seen || stop_; }) &&
               rx_seq_ != seen;
    }

    bool ReleaseDue(std::chrono::steady_clock::time_point now) const {
        return !delayed_.empty() && delayed_.front().release <= now;
    }

    std::chrono::steady_clock::time_point NextServiceDeadline() const {
        return std::min(rel_.NextDeadline(), last_hello_ + kHelloInterval);
    }

    static int LatencyBucket(std::chrono::steady_clock::duration d) {
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
        if (ms < 1) return 0;
        if (ms < 2) return 1;
        if (ms < 4) return 2;
        if (ms < 8) return 3;
        if (ms < 16) return 4;
        if (ms < 32) return 5;
        return 6;
    }

    bool LinkOpen() const { return link_ && link_->IsOpen(); }

    // Whether this runner and the one at `addr` run without waiting for
    // each other: lobby members always, runners on the local network unless
    // late replies are off. Waiting there cost the host the other machine's
    // whole turnaround on every exchange (a phone's 8-32 ms, 40-60 times a
    // second: the game ran at 60 % speed).
    bool Decoupled(const mpnet::PeerAddr& addr) const {
        return tuning_.late_replies || IsOnlineAddr(addr);
    }

    // The clients in `aidmask` to answer with late replies
    // (RecvRepliesLate): all of them, or with late replies off only the
    // lobby members; the others then get the lockstep wait. A client whose
    // link is not known yet counts as a lobby member while one is in range.
    uint16_t LateMask(uint16_t aidmask) const {
        if (tuning_.late_replies) return aidmask;
        if (!online_link_) return 0;
        const uint16_t unknown =
            OnlinePeerInRange()
                ? static_cast<uint16_t>(aidmask & ~late_aid_known_)
                : 0;
        return static_cast<uint16_t>(
            aidmask & ((late_aid_known_ & late_aid_online_) | unknown));
    }

    // A lobby member's seat address (net/ice_link.h), not a LAN runner's.
    static bool IsOnlineAddr(const mpnet::PeerAddr& addr) {
#if NDS_ONLINE
        return mpnet::SeatOf(addr) >= 0;
#else
        (void)addr;
        return false;
#endif
    }

    bool OnlinePeerInRange() const {
        for (const auto& [node, peer] : peers_)
            if (IsOnlineAddr(peer.addr)) return true;
        return false;
    }

    // Datagrams from the reliability layer, addressed by node.
    mpnet::Reliable::SendFn PeerSender() {
        return [this](uint32_t node, const uint8_t* data, size_t len) {
            const auto it = peers_.find(node);
            if (it == peers_.end() || !link_) return;
            if (link_->SendTo(it->second.addr, data, len)) {
                stats_frames_sent_.fetch_add(1, std::memory_order_relaxed);
                stats_wire_bytes_sent_.fetch_add(len,
                                                 std::memory_order_relaxed);
            }
        };
    }

    // Discovery to every address a peer might listen on, plus a hello to
    // each known peer, which also keeps an idle link alive.
    void SendHellos(std::chrono::steady_clock::time_point now) {
        if (!LinkOpen()) return;
        last_hello_ = now;
        rel_.SendControl(0, mpnet::kFlagHello, now,
                         [this](uint32_t, const uint8_t* data, size_t len) {
                             link_->SendDiscovery(data, len);
                         });
        const auto send = PeerSender();
        for (const auto& [node, peer] : peers_)
            rel_.SendControl(node, mpnet::kFlagHello, now, send);
        SendTitleMessage(now);
    }

    // The title's message for its session (nds_netplay_title_message), to
    // every peer: BSSID, then the title's bytes. Unreliable and repeated
    // with every hello, so a loss costs one interval and a new peer gets it
    // within one. Nothing while the radio has no BSSID or the title has
    // nothing to say. The title's source reads guest memory, so the
    // network thread only marks the message due and the guest's next radio
    // call sends it (EmuEnterLocked).
    void SendTitleMessage(std::chrono::steady_clock::time_point) {
        title_due_ = true;
    }

    void SendTitleMessageNow(std::chrono::steady_clock::time_point now) {
        const NdsNetplayTitleMessageSource source =
            g_netplay_title_source.load(std::memory_order_acquire);
        if (!source || peers_.empty()) return;
        uint8_t bssid[6];
        if (!SessionBssid(bssid)) return;
        uint8_t body[kTitleMessageMax];
        const size_t len = source(body, sizeof(body));
        if (len == 0 || len > sizeof(body)) return;
        LocalMpFrame frame;
        frame.type = kTypeTitle;
        frame.payload.assign(bssid, bssid + 6);
        frame.payload.insert(frame.payload.end(), body, body + len);
        rel_.Send(&frame, false, now, PeerSender());
    }

    // A message of another runner's title: kept when it comes from this
    // radio's session (same BSSID).
    void ReceiveTitleMessage(const LocalMpFrame& frame) {
        const std::vector<uint8_t>& p = frame.payload;
        uint8_t bssid[6];
        if (p.size() <= 6 || !SessionBssid(bssid) ||
            std::memcmp(p.data(), bssid, 6) != 0)
            return;
        std::lock_guard<std::mutex> lock(title_mutex_);
        const bool changed =
            title_rx_.size() != p.size() - 6 ||
            std::memcmp(title_rx_.data(), p.data() + 6, p.size() - 6) != 0;
        title_rx_.assign(p.begin() + 6, p.end());
        title_rx_at_ = std::chrono::steady_clock::now();
        if (changed)
            std::fprintf(stderr,
                "[netplay] inst=%u title message from %08x (%zu bytes)\n",
                static_cast<unsigned>(instance_),
                static_cast<unsigned>(frame.node), title_rx_.size());
    }

public:
    bool TitleMessage(std::vector<uint8_t>* out) {
        std::lock_guard<std::mutex> lock(title_mutex_);
        if (title_rx_.empty() ||
            std::chrono::steady_clock::now() - title_rx_at_ > kPeerTimeout)
            return false;
        if (out) *out = title_rx_;
        return true;
    }

private:

    int SendGeneric(std::unique_lock<std::mutex>& lock, uint32_t type,
                    uint8_t* data, int len, uint64_t timestamp) {
        if ((type & 0xFFFFu) == 0u && len > 0 && data)
            ObserveBeacon(data, static_cast<size_t>(len));
        if (!enabled_) return 0;
        if (!LinkOpen()) return 0;
        if (len < 0 || static_cast<size_t>(len) > kMaxFrameBytes) return 0;
        if (len > 0 && !data) return 0;

        const auto now = std::chrono::steady_clock::now();
        const uint32_t low_type = type & 0xFFFFu;
        if (low_type == 1u) {
            last_cmd_send_wall_ = now;
        } else if (low_type == 2u &&
                   last_cmd_recv_wall_.time_since_epoch().count() != 0) {
            stats_turnaround_[LatencyBucket(now - last_cmd_recv_wall_)]
                .fetch_add(1, std::memory_order_relaxed);
        }

        if (timestamp) diag_tx_ts_ = timestamp;
        LocalMpFrame frame;
        frame.type = type;
        frame.timestamp = timestamp;
        // A client that does not wait for its host's frames
        // (RecvHostPacket) runs its guest clock ahead of the host's on every
        // late frame, for good. Its replies carry the stamp of the newest
        // host cmd it has taken instead, plus the guest time since, so the
        // host's reply age (stale filter) still reads "how far behind this
        // client is", and a host that waits for each reply (late replies
        // off, or an older build) finds it as fresh as a waiting client's.
        // The host's model never sees reply stamps.
        if (low_type == 2u && last_host_cmd_ts_ != 0 &&
            host_async_.load(std::memory_order_relaxed)) {
            const uint64_t guest_now = scheduler_system_timestamp();
            const uint64_t since = guest_now > last_host_cmd_taken_
                                       ? guest_now - last_host_cmd_taken_
                                       : 0u;
            frame.timestamp =
                last_host_cmd_ts_ + since * 1000000u / 33513982u;
        }
        if (len > 0) frame.payload.assign(data, data + len);
        // Every radio frame but beacons must arrive: late-reply mode has
        // no radio-level retransmission left (see mp_reliable.h).
        const bool reliable =
            !mpnet::IsBeacon(type, data, static_cast<size_t>(len));
        if (low_type == 0u && peers_.empty()) NoteJoinAttempt(frame);
        rel_.Send(&frame, reliable, now, PeerSender());

        if (low_type == 0u) NoteAssocResponse(data, len);
        if (tuning_.trace) TraceFrame("tx", type, data, len);
        if (low_type == 0u && !peers_.empty() && IsJoinRequest(data, len))
            AwaitJoinAnswer(lock, data + 12 + 10);
        // Per logical frame, not per peer.
        stats_sent_by_type_[low_type & 3u].fetch_add(
            1, std::memory_order_relaxed);
        stats_bytes_sent_.fetch_add(frame.payload.size(),
                                    std::memory_order_relaxed);
        if (low_type != 2u) MaybeLogStats();
        // The radio transmitted it whether or not anyone is in range.
        return len;
    }

    // One pass of the network thread (mutex_ held): every datagram waiting
    // on the link, the latency lab's frames now due, the timers, chat.
    void PumpLocked() {
        if (!enabled_ || !LinkOpen()) return;
        for (;;) {
            uint8_t datagram[mpnet::kMaxDatagramBytes];
            mpnet::PeerAddr from;
            const int got = link_->Recv(datagram, sizeof(datagram), &from);
            if (got <= 0) break;
            stats_wire_bytes_received_.fetch_add(static_cast<uint64_t>(got),
                                                 std::memory_order_relaxed);
            LocalMpFrame frame;
            if (!mpnet::Decode(datagram, static_cast<size_t>(got), &frame))
                continue;
            if (frame.node == rel_.self()) continue;  // own broadcast
            frame.from = from;
            Admit(std::move(frame));
        }
        const auto now = std::chrono::steady_clock::now();
        while (ReleaseDue(now)) {
            LocalMpFrame frame = std::move(delayed_.front().frame);
            delayed_.pop_front();
            Process(std::move(frame), now);
        }
        Service(now);
        SendChat(now);
    }

    // Chat lines for this session's LAN peers (net/netplay_chat.h). They
    // go on the reliable stream to every peer, since a frame left out for
    // one peer would be a gap in its stream; lobby members drop them
    // (ReceiveChat) and get the line from the lobby server instead.
    void SendChat(std::chrono::steady_clock::time_point now) {
        uint8_t bssid[6];
        int lan = 0;
        if (SessionBssid(bssid))
            for (const auto& [node, peer] : peers_)
                if (!IsOnlineAddr(peer.addr)) ++lan;
        nds_netplay_chat_set_lan_peers(lan);
        if (lan == 0) return;
        std::string from, text;
        while (nds_netplay_chat_take_lan(&from, &text)) {
            if (from.size() > kNdsChatNameMax) from.resize(kNdsChatNameMax);
            if (text.size() > kNdsChatTextMax) text.resize(kNdsChatTextMax);
            LocalMpFrame frame;
            frame.type = kTypeChat;
            frame.payload.assign(bssid, bssid + 6);
            frame.payload.push_back(static_cast<uint8_t>(from.size()));
            frame.payload.insert(frame.payload.end(), from.begin(), from.end());
            frame.payload.insert(frame.payload.end(), text.begin(), text.end());
            rel_.Send(&frame, true, now, PeerSender());
        }
    }

    // A LAN peer's chat line, kept when it comes from this radio's session.
    void ReceiveChat(const LocalMpFrame& frame) {
        if (IsOnlineAddr(frame.from)) return;
        const std::vector<uint8_t>& p = frame.payload;
        uint8_t bssid[6];
        if (p.size() < 7 || !SessionBssid(bssid) ||
            std::memcmp(p.data(), bssid, 6) != 0)
            return;
        const size_t name_len = p[6];
        if (name_len > kNdsChatNameMax || p.size() < 7 + name_len) return;
        NdsChatLine line;
        line.source = NdsChatSource::Lan;
        line.from.assign(p.begin() + 7, p.begin() + 7 + name_len);
        line.text.assign(p.begin() + 7 + name_len, p.end());
        nds_netplay_chat_push(std::move(line));
    }

    // A datagram through the latency lab: the peer table, then the
    // reliability layer, which hands on the guest's frames in order.
    void Process(LocalMpFrame&& frame,
                 std::chrono::steady_clock::time_point now) {
        if (!NotePeer(frame, now)) return;
        std::vector<LocalMpFrame> ready;
        rel_.Receive(std::move(frame), now, &ready);
        for (LocalMpFrame& f : ready) Deliver(std::move(f));
    }

    // Known peer: refreshed. New node: becomes a peer and gets a hello
    // straight back, so it learns this one without waiting for discovery.
    // False when the datagram is to be ignored.
    bool NotePeer(const LocalMpFrame& frame,
                  std::chrono::steady_clock::time_point now) {
        const auto it = peers_.find(frame.node);
        if (it != peers_.end()) {
            if (now - it->second.last_heard <= kPeerTimeout) {
                it->second.last_heard = now;
                return true;
            }
            // This guest stopped polling the radio for longer than the
            // peer timeout (Service did not run), and the peer has already
            // dropped it and restarted its streams. Start over too, rather
            // than wait on frames it is never going to send.
            rel_.RemovePeer(it->first);
            peers_.erase(it);
        }
        // A new node at a known address is that runner restarted.
        for (auto p = peers_.begin(); p != peers_.end();) {
            if (p->second.addr == frame.from) {
                std::fprintf(stderr,
                    "[local_mp] inst=%u peer %08x replaced by %08x at %s\n",
                    static_cast<unsigned>(instance_),
                    static_cast<unsigned>(p->first),
                    static_cast<unsigned>(frame.node),
                    mpnet::FormatPeerAddress(frame.from).c_str());
                rel_.RemovePeer(p->first);
                p = peers_.erase(p);
            } else {
                ++p;
            }
        }
        if (peers_.size() >= kMaxPeers) return false;
        peers_[frame.node] = PeerInfo{frame.from, now};
        rel_.AddPeer(frame.node);
        std::fprintf(stderr, "[local_mp] inst=%u peer %08x at %s\n",
                     static_cast<unsigned>(instance_),
                     static_cast<unsigned>(frame.node),
                     mpnet::FormatPeerAddress(frame.from).c_str());
        rel_.SendControl(frame.node, mpnet::kFlagHello, now, PeerSender());
        SendTitleMessage(now);
        // Held join requests are for the lobby host, not a LAN runner.
        if (IsOnlineAddr(frame.from)) FlushHeld(now);
        return true;
    }

    // Timers: reliability (retransmits, acks, gaps), hellos, peers gone.
    void Service(std::chrono::steady_clock::time_point now) {
        std::vector<LocalMpFrame> ready;
        rel_.Service(now, PeerSender(), &ready);
        for (LocalMpFrame& f : ready) Deliver(std::move(f));
        if (now - last_hello_ >= kHelloInterval) SendHellos(now);
        for (auto p = peers_.begin(); p != peers_.end();) {
            if (now - p->second.last_heard > kPeerTimeout) {
                std::fprintf(stderr,
                    "[local_mp] inst=%u peer %08x gone (silent %lld ms)\n",
                    static_cast<unsigned>(instance_),
                    static_cast<unsigned>(p->first),
                    static_cast<long long>(kPeerTimeout.count()));
                rel_.RemovePeer(p->first);
                p = peers_.erase(p);
            } else {
                ++p;
            }
        }
        const mpnet::Reliable::Stats rs = rel_.stats();
        stats_rel_retransmits_.store(rs.retransmits,
                                     std::memory_order_relaxed);
        stats_rel_duplicates_.store(rs.duplicates, std::memory_order_relaxed);
        stats_rel_reordered_.store(rs.reordered, std::memory_order_relaxed);
        stats_rel_gap_skips_.store(rs.gap_skips, std::memory_order_relaxed);
        stats_rel_give_ups_.store(rs.give_ups, std::memory_order_relaxed);
        stats_rel_held_.store(rs.held, std::memory_order_relaxed);
        stats_rel_fast_retransmits_.store(rs.fast_retransmits,
                                          std::memory_order_relaxed);
        stats_rel_recovered_.store(rs.recovered, std::memory_order_relaxed);
        stats_rel_redundant_bytes_.store(rs.redundant_bytes,
                                         std::memory_order_relaxed);
        stats_rel_redundancy_.store(rs.redundancy,
                                    std::memory_order_relaxed);
        stats_peers_.store(rs.peers, std::memory_order_relaxed);
    }

    // Applies the latency lab to a validated datagram: drop it, hold it
    // for the configured delay, or hand it straight on. It stands in for
    // the network, so it sees every datagram, retransmissions and the
    // transport's own hellos and acks included.
    void Admit(LocalMpFrame&& frame) {
        if (tuning_.trace)
            TraceFrame("rx-arrive", frame.type, frame.payload.data(),
                       static_cast<int>(frame.payload.size()));
        if (tuning_.loss_pct && rng_() % 100u < tuning_.loss_pct) {
            stats_injected_drops_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!tuning_.delay_ms && !tuning_.jitter_ms) {
            Process(std::move(frame), now);
            return;
        }
        if (delayed_.size() >= kDelayedCapacity) {
            stats_injected_drops_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        uint32_t hold_us = tuning_.delay_ms * 1000u;
        if (tuning_.jitter_ms)
            hold_us += rng_() % (tuning_.jitter_ms * 1000u + 1u);
        const auto hold = std::chrono::microseconds(hold_us);
        // Count the delay from the send, as a network would: the datagram
        // is in the socket from send + delay on, however long this guest
        // then sleeps with its radio off before reading it. Counting from
        // the read instead adds a whole beacon interval whenever the guest
        // powers down within the delay (it only reads while awake), which
        // skews beacons and broke the auth/assoc handshake. Instances on
        // this machine share the steady clock; a sender on another machine
        // does not, so its stamp is only trusted when it is plausible.
        auto release = std::chrono::steady_clock::time_point(
                           std::chrono::duration_cast<
                               std::chrono::steady_clock::duration>(
                               std::chrono::nanoseconds(frame.sent_ns))) +
                       hold;
        if (release > now + hold || release < now - std::chrono::seconds(1))
            release = now + hold;
        // Jitter varies the delay but never reorders: a relay path keeps
        // datagram order nearly always, and FIFO keeps the queue sorted.
        if (release < last_release_) release = last_release_;
        last_release_ = release;
        delayed_.push_back(DelayedFrame{release, std::move(frame)});
    }

    // The moment a datagram "arrives" as far as the guest can tell.
    void Deliver(LocalMpFrame&& frame) {
        // Receiving a validated datagram is the first authoritative
        // evidence that another local instance exists. UDP sendto()
        // success alone only proves that the local stack accepted a
        // datagram, not that a peer is listening.
        g_savestate_network_guard.NoteLocalMpPeer();
        if ((frame.type & 0xFFFFu) == kTypeTitle) {
            ReceiveTitleMessage(frame);
            return;
        }
        if ((frame.type & 0xFFFFu) == kTypeChat) {
            ReceiveChat(frame);
            return;
        }
        stats_frames_received_.fetch_add(1, std::memory_order_relaxed);
        stats_bytes_received_.fetch_add(frame.payload.size(),
                                        std::memory_order_relaxed);
        const uint32_t low_type = frame.type & 0xFFFFu;
        stats_received_by_type_[low_type & 3u].fetch_add(
            1, std::memory_order_relaxed);
        if (low_type == 2u) {
            const uint32_t aid = frame.type >> 16u;
            if (aid != 0 && aid < 16)
                reply_heard_[aid] = std::chrono::steady_clock::now();
        }
        if (low_type != 2u) {
            last_host_frame_wall_ = std::chrono::steady_clock::now();
            last_host_frame_ns_.store(SteadyNowNs(), std::memory_order_relaxed);
        }
        // Only the host sends cmds: this decides whether RecvHostPacket
        // waits for its frames.
        if (low_type == 1u)
            host_async_.store(Decoupled(frame.from),
                               std::memory_order_release);
        if (low_type == 1u) {
            last_cmd_recv_wall_ = std::chrono::steady_clock::now();
        } else if (low_type == 2u &&
                   last_cmd_send_wall_.time_since_epoch().count() != 0) {
            stats_reply_latency_[LatencyBucket(
                std::chrono::steady_clock::now() - last_cmd_send_wall_)]
                .fetch_add(1, std::memory_order_relaxed);
        }
        if (tuning_.trace)
            TraceFrame("rx-ready", frame.type, frame.payload.data(),
                       static_cast<int>(frame.payload.size()));
        NoteOrigin(frame);
        bool queued;
        if (low_type == 2u) {
            queued = reply_queue_.TryPush(std::move(frame));
        } else {
            queued = packet_queue_.TryPush(std::move(frame));
            if (queued)
                packet_queued_.fetch_add(1, std::memory_order_release);
        }
        if (queued) {
            ++rx_seq_;
            rx_cv_.notify_all();
        }
        if (!queued && tuning_.trace)
            std::fprintf(stderr, "[local_mp] trace inst=%u queue full, "
                         "frame dropped\n", static_cast<unsigned>(instance_));
    }

    // Which link a client comes over, for LateMask: a join request names
    // the client's MAC (the host's association response then names its
    // AID, NoteAssocResponse), and every reply names its AID.
    void NoteOrigin(const LocalMpFrame& frame) {
        const bool online = IsOnlineAddr(frame.from);
        const uint32_t low_type = frame.type & 0xFFFFu;
        if (low_type == 2u) {
            const uint32_t aid = frame.type >> 16u;
            if (aid != 0 && aid < 16) SetAidOnline(aid, online);
            return;
        }
        const std::vector<uint8_t>& p = frame.payload;
        if (low_type != 0u ||
            !IsJoinRequest(p.data(), static_cast<int>(p.size())))
            return;
        const uint8_t* mac = p.data() + 12 + 10;
        JoinOrigin* slot = &join_origin_[join_origin_next_];
        for (JoinOrigin& o : join_origin_)
            if (o.used && std::memcmp(o.mac, mac, 6) == 0) slot = &o;
        if (slot == &join_origin_[join_origin_next_])
            join_origin_next_ = (join_origin_next_ + 1) % kJoinOrigins;
        std::memcpy(slot->mac, mac, 6);
        slot->online = online;
        slot->used = true;
    }

    void SetAidOnline(uint32_t aid, bool online) {
        const uint16_t bit = static_cast<uint16_t>(1u << aid);
        late_aid_known_ |= bit;
        if (online)
            late_aid_online_ |= bit;
        else
            late_aid_online_ &= static_cast<uint16_t>(~bit);
    }

    // Payload = melonDS TX header (12 bytes: [8] rate, [9] channel,
    // [10..11] length) + 802.11 frame. Beacons and MP traffic are skipped:
    // this is for the auth/assoc handshake.
    // MP cmds (type 1) and replies (type 2): length, a hash of everything
    // past the 802.11 header and its first 48 bytes, to tell frames that
    // carry game data from empty ones and repeats.
    void TraceMp(const char* what, uint32_t type, const uint8_t* p, int len) {
        const int body = 12 + 24;
        uint32_t h = 2166136261u;
        for (int i = body; i < len; ++i) h = (h ^ p[i]) * 16777619u;
        char hex[2 * 48 + 1] = "";
        int n = 0;
        for (int i = body; i < len && i < body + 48; ++i)
            n += std::snprintf(hex + n, sizeof(hex) - n, "%02x", p[i]);
        const double guest_ms =
            static_cast<double>(scheduler_system_timestamp()) / 33513.982;
        std::fprintf(stderr,
            "[local_mp] mptrace inst=%u g=%.3f %s type=%u aid=%u len=%d "
            "seq=%u hash=%08x body=%s\n",
            static_cast<unsigned>(instance_), guest_ms, what,
            static_cast<unsigned>(type & 0xFFFFu),
            static_cast<unsigned>(type >> 16), len,
            len >= body ? static_cast<unsigned>((p[34] | (p[35] << 8)) >> 4)
                        : 0u,
            h, hex);
    }

    void TraceFrame(const char* what, uint32_t type, const uint8_t* p,
                    int len) {
        if (((type & 0xFFFFu) == 1u || (type & 0xFFFFu) == 2u) && p &&
            (what[0] == 't' || std::strcmp(what, "rx-take") == 0)) {
            TraceMp(what, type, p, len);
            return;
        }
        if ((type & 0xFFFFu) != 0u || len < 12 + 24 || !p) return;
        const unsigned fc = p[12] | (p[13] << 8);
        if ((fc & 0x000C) != 0) return;   // management frames only
        if ((fc & 0x00F0) == 0x0080) return;  // not beacons
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const auto mac = [p](int o) {
            static char buf[2][18];
            static int slot = 0;
            char* b = buf[slot++ & 1];
            std::snprintf(b, 18, "%02x:%02x:%02x:%02x:%02x:%02x", p[o],
                          p[o + 1], p[o + 2], p[o + 3], p[o + 4], p[o + 5]);
            return b;
        };
        const char* a1 = mac(12 + 4);
        const char* a2 = mac(12 + 10);
        char body[32] = "";
        if (len >= 12 + 24 + 6) {
            std::snprintf(body, sizeof(body), " body=%04x,%04x,%04x",
                          p[36] | (p[37] << 8), p[38] | (p[39] << 8),
                          p[40] | (p[41] << 8));
        }
        // Guest time too: the game's own handshake timeouts run on it,
        // and a slow host stretches wall time against it.
        const double guest_ms =
            static_cast<double>(scheduler_system_timestamp()) / 33513.982;
        std::fprintf(stderr,
            "[local_mp] trace inst=%u t=%.1f g=%.3f %s fc=%04x chan=%u "
            "seq=%u to=%s from=%s%s\n",
            static_cast<unsigned>(instance_), ms, guest_ms, what, fc,
            static_cast<unsigned>(p[9]),
            static_cast<unsigned>((p[34] | (p[35] << 8)) >> 4), a1, a2,
            body);
    }

    // NDS_LOCAL_MP_STATS=1: one line per second of per-second deltas, only
    // while traffic flows.
    void MaybeLogStats() {
        if (!tuning_.stats_log || !LinkOpen()) return;
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = now - stats_log_last_;
        if (elapsed < std::chrono::seconds(1)) return;
        NdsLocalMpStats cur{};
        SnapshotStats(&cur);
        const NdsLocalMpStats& p = stats_log_prev_;
        const double secs =
            std::chrono::duration<double>(elapsed).count();
        const auto rate = [secs](uint64_t a, uint64_t b) {
            return static_cast<double>(a - b) / secs;
        };
        if (cur.frames_received != p.frames_received ||
            cur.sent_by_type[1] != p.sent_by_type[1] ||
            cur.sent_by_type[2] != p.sent_by_type[2]) {
            char hist[2][64];
            for (int h = 0; h < 2; ++h) {
                const uint64_t* c =
                    h ? cur.turnaround_ms : cur.reply_latency_ms;
                const uint64_t* q = h ? p.turnaround_ms : p.reply_latency_ms;
                int n = 0;
                for (int i = 0; i < 7; ++i) {
                    n += std::snprintf(hist[h] + n, sizeof(hist[h]) - n,
                                       "%s%llu", i ? "/" : "",
                                       static_cast<unsigned long long>(
                                           c[i] - q[i]));
                }
            }
            std::fprintf(stderr,
                "[local_mp] stats inst=%u "
                "tx/s pkt=%.0f cmd=%.0f reply=%.0f ack=%.0f kB=%.1f "
                "wire_kB=%.1f | "
                "rx/s pkt=%.0f cmd=%.0f reply=%.0f ack=%.0f kB=%.1f "
                "wire_kB=%.1f | "
                "host replies calls=%.0f timeouts=%.0f wait_ms=%.1f "
                "late=%.0f ack_only=%.0f trimmed=%.0f stale=%.0f "
                "gap_waits=%.0f | "
                "client host-wait calls=%.0f timeouts=%.0f wait_ms=%.1f | "
                "lab_drops=%.0f held=%zu | "
                "rel retx=%.0f fast=%.0f recovered=%.0f redundancy=%llu "
                "redundant_kB=%.1f dup=%.0f reorder=%.0f gap_skips=%.0f "
                "give_ups=%.0f waiting=%llu peers=%llu | "
                "reply_lat_ms[<1/2/4/8/16/32/32+]=%s turnaround=%s | "
                "clock guest_ms/s=%.0f reply_age_max_ms=%.1f "
                "host_backlog_max=%zu ahead_of_host_ms=%.1f "
                "quiet_skips=%u dry_polls=%llu catchup_drops=%u\n",
                static_cast<unsigned>(instance_),
                rate(cur.sent_by_type[0], p.sent_by_type[0]),
                rate(cur.sent_by_type[1], p.sent_by_type[1]),
                rate(cur.sent_by_type[2], p.sent_by_type[2]),
                rate(cur.sent_by_type[3], p.sent_by_type[3]),
                rate(cur.bytes_sent, p.bytes_sent) / 1024.0,
                rate(cur.wire_bytes_sent, p.wire_bytes_sent) / 1024.0,
                rate(cur.received_by_type[0], p.received_by_type[0]),
                rate(cur.received_by_type[1], p.received_by_type[1]),
                rate(cur.received_by_type[2], p.received_by_type[2]),
                rate(cur.received_by_type[3], p.received_by_type[3]),
                rate(cur.bytes_received, p.bytes_received) / 1024.0,
                rate(cur.wire_bytes_received, p.wire_bytes_received) / 1024.0,
                rate(cur.recv_replies_calls, p.recv_replies_calls),
                rate(cur.recv_replies_timeouts, p.recv_replies_timeouts),
                rate(cur.recv_replies_wait_us, p.recv_replies_wait_us) /
                    1000.0,
                rate(cur.late_replies, p.late_replies),
                rate(cur.late_ack_only, p.late_ack_only),
                rate(cur.late_trimmed, p.late_trimmed),
                rate(cur.stale_reply_drops, p.stale_reply_drops),
                rate(cur.late_gap_waits, p.late_gap_waits),
                rate(cur.recv_host_calls, p.recv_host_calls),
                rate(cur.recv_host_timeouts, p.recv_host_timeouts),
                rate(cur.recv_host_wait_us, p.recv_host_wait_us) / 1000.0,
                rate(cur.injected_drops, p.injected_drops),
                delayed_.size(),
                rate(cur.rel_retransmits, p.rel_retransmits),
                rate(cur.rel_fast_retransmits, p.rel_fast_retransmits),
                rate(cur.rel_recovered, p.rel_recovered),
                static_cast<unsigned long long>(cur.rel_redundancy),
                rate(cur.rel_redundant_bytes, p.rel_redundant_bytes) /
                    1024.0,
                rate(cur.rel_duplicates, p.rel_duplicates),
                rate(cur.rel_reordered, p.rel_reordered),
                rate(cur.rel_gap_skips, p.rel_gap_skips),
                rate(cur.rel_give_ups, p.rel_give_ups),
                static_cast<unsigned long long>(cur.rel_held),
                static_cast<unsigned long long>(cur.peers), hist[0],
                hist[1],
                diag_tx_ts_prev_ && diag_tx_ts_ >= diag_tx_ts_prev_
                    ? static_cast<double>(diag_tx_ts_ - diag_tx_ts_prev_) /
                          1000.0 / secs
                    : 0.0,
                static_cast<double>(diag_reply_age_max_us_) / 1000.0,
                diag_backlog_max_,
                last_host_cmd_ts_ ? (static_cast<double>(diag_tx_ts_) -
                                 static_cast<double>(last_host_cmd_ts_)) / 1000.0
                              : 0.0,
                diag_quiet_skips_,
                static_cast<unsigned long long>(diag_host_dry_polls_.load(
                    std::memory_order_relaxed)),
                diag_catchup_drops_);
        }
        diag_catchup_drops_ = 0;
        diag_quiet_skips_ = 0;
        diag_host_dry_polls_.store(0, std::memory_order_relaxed);
        diag_tx_ts_prev_ = diag_tx_ts_;
        diag_reply_age_max_us_ = 0;
        diag_backlog_max_ = 0;
        stats_log_prev_ = cur;
        stats_log_last_ = now;
    }

    // What this instance advertises as an MP host: one line when it starts
    // beaconing, when the game info changes (at most every
    // kBeaconLogInterval) and when the beacons stop.
    void ObserveBeacon(const uint8_t* data, size_t len) {
        mpnet::GameInfo info;
        if (!mpnet::ParseBeaconGameInfo(data, len, &info)) return;
        std::lock_guard<std::mutex> lock(beacon_mutex_);
        own_beacon_.assign(data, data + len);
        const auto now = std::chrono::steady_clock::now();
        switch (beacon_watch_.OnBeacon(info, now)) {
        case mpnet::BeaconWatch::Event::kStarted:
            LogBeacon("started", now);
            DecodeHost();
            break;
        case mpnet::BeaconWatch::Event::kChanged:
            // Raw changes only with NDS_LOCAL_MP_TRACE: games put counters
            // in their user game info.
            ++beacon_unlogged_;
            if (tuning_.trace && now - beacon_logged_at_ >= kBeaconLogInterval)
                LogBeacon("changed", now);
            DecodeHost();
            break;
        default:
            break;
        }
        if (host_valid_ && host_info_.tag) nds_netplay_chat_note_tag_mode();
    }

    // The title's view of the current beacon; one line whenever it changes.
    void DecodeHost() {
        const NdsNetplayHostDecoder decode =
            g_netplay_host_decoder.load(std::memory_order_acquire);
        if (!decode) return;
        const mpnet::GameInfo& g = beacon_watch_.info();
        NdsNetplayHostInfo info;
        const bool valid =
            decode(g.ggid, g.attribute, g.user, g.user_len, &info);
        const bool same = valid == host_valid_ &&
            (!valid || (info.accepting == host_info_.accepting &&
                        info.free_slots == host_info_.free_slots &&
                        info.tag == host_info_.tag &&
                        std::strcmp(info.host_name,
                                    host_info_.host_name) == 0));
        const bool was_valid = host_valid_;
        host_valid_ = valid;
        if (valid) host_info_ = info;
        if (same) return;
        if (!valid) {
            std::fprintf(stderr, "[netplay] host closed inst=%u "
                         "(beacon not understood)\n",
                         static_cast<unsigned>(instance_));
            return;
        }
        std::fprintf(stderr,
            "[netplay] host %s inst=%u accepting=%d free_slots=%d "
            "tag=%d name=\"%s\"\n",
            was_valid ? "changed" : "open",
            static_cast<unsigned>(instance_), info.accepting ? 1 : 0,
            info.free_slots, info.tag ? 1 : 0, info.host_name);
    }

    void LogBeacon(const char* what,
                   std::chrono::steady_clock::time_point now) {
        const mpnet::GameInfo& g = beacon_watch_.info();
        char user[mpnet::kMaxUserGameInfo * 2 + 1] = "";
        for (unsigned i = 0; i < g.user_len; ++i)
            std::snprintf(user + i * 2, 3, "%02x", g.user[i]);
        char skipped[48] = "";
        if (beacon_unlogged_ > 1)
            std::snprintf(skipped, sizeof(skipped), " (%u changes)",
                          beacon_unlogged_);
        std::fprintf(stderr,
            "[local_mp] host beacon inst=%u %s%s ggid=%08x tgid=%04x "
            "attr=%02x%s%s interval=%u parent_max=%u child_max=%u "
            "user[%u]=%s\n",
            static_cast<unsigned>(instance_), what, skipped,
            static_cast<unsigned>(g.ggid), static_cast<unsigned>(g.tgid),
            static_cast<unsigned>(g.attribute),
            (g.attribute & mpnet::kAttrEntry) ? " entry" : "",
            (g.attribute & mpnet::kAttrMultiboot) ? " mb" : "",
            static_cast<unsigned>(g.beacon_interval),
            static_cast<unsigned>(g.parent_max_size),
            static_cast<unsigned>(g.child_max_size),
            static_cast<unsigned>(g.user_len), user);
        beacon_logged_at_ = now;
        beacon_unlogged_ = 0;
    }

    static constexpr std::chrono::milliseconds kBeaconLogInterval{250};

    struct PeerInfo {
        mpnet::PeerAddr addr;
        std::chrono::steady_clock::time_point last_heard;
    };

    bool enabled_ = false;
    uint32_t instance_ = 0;
    uint16_t base_port_ = 26710;
    LocalMpTuning tuning_{};
    std::minstd_rand rng_{};
    std::deque<DelayedFrame> delayed_;
    std::chrono::steady_clock::time_point last_release_{};
    LocalMpFrameQueue packet_queue_{kQueueCapacity};
    LocalMpFrameQueue reply_queue_{kQueueCapacity};
    // Stats-line clock diagnostics (emulation thread): this instance's
    // latest guest timestamp sent and at the previous stats line, the
    // oldest client reply the host sorted (host guest time minus the
    // reply's), the deepest host-frame backlog a client took from, and
    // the latest host MP cmd stamp the client took.
    uint64_t diag_tx_ts_ = 0;
    uint64_t diag_tx_ts_prev_ = 0;
    int64_t diag_reply_age_max_us_ = 0;
    size_t diag_backlog_max_ = 0;
    // The newest host MP cmd stamp this client took; its replies carry it
    // while its host is Decoupled (SendGeneric).
    uint64_t last_host_cmd_ts_ = 0;
    uint64_t last_host_cmd_taken_ = 0;  // guest cycles when it was taken
    uint32_t diag_catchup_drops_ = 0;  // exchanges CatchUpLocked skipped
    uint32_t diag_quiet_skips_ = 0;  // RecvRepliesLate waits cut by quiet
    // RecvHostPacket's lock-free empty returns (decoupled host only).
    std::atomic<uint64_t> diag_host_dry_polls_{0};
    // The host of the last MP cmd is Decoupled: don't wait for it (Deliver).
    std::atomic<bool> host_async_{false};
    // last_host_frame_wall_ as steady_clock ns, for the lock-free path.
    std::atomic<int64_t> last_host_frame_ns_{0};
    // Frames in packet_queue_, for RecvHostPacket's lock-free empty check.
    std::atomic<uint32_t> packet_queued_{0};
    std::deque<LocalMpFrame> late_queue_[16];
    std::chrono::steady_clock::time_point late_seen_[16]{};
    std::chrono::steady_clock::time_point late_polled_since_[16]{};
    uint16_t late_last_mask_ = 0;
    // QuietMask: when each AID's last reply arrived (Deliver, net thread,
    // mutex_ held), and when the host started polling it (NotePolled).
    std::chrono::steady_clock::time_point reply_heard_[16]{};
    std::chrono::steady_clock::time_point poll_since_[16]{};
    uint16_t poll_last_mask_ = 0;
    std::chrono::steady_clock::time_point last_host_frame_wall_{};
    uint8_t late_client_mac_[16][6]{};
    uint8_t late_bssid_[6]{};
    uint8_t late_channel_ = 0;
    uint16_t late_known_macs_ = 0;
    uint16_t late_reply_seq_[16]{};
    uint32_t late_node_[16]{};  // node each AID's replies come from
    uint16_t late_ack_only_ = 0;
    uint16_t late_mask_used_ = 0;  // LateMask of the last RecvReplies
    // Per AID: which link the client is on, once known (NoteOrigin).
    uint16_t late_aid_known_ = 0;
    uint16_t late_aid_online_ = 0;
    struct JoinOrigin {
        uint8_t mac[6]{};
        bool online = false;
        bool used = false;
    };
    static constexpr size_t kJoinOrigins = 16;
    JoinOrigin join_origin_[kJoinOrigins];
    size_t join_origin_next_ = 0;
    // Network thread (NetLoop). Everything here that it and the emulation
    // thread both use is under mutex_; the guest waits for frames on
    // rx_cv_, and rx_seq_ counts what wakes it (a queued frame, a link
    // closed or replaced).
    static constexpr std::chrono::milliseconds kNetPollInterval{1};
    std::mutex mutex_;
    std::condition_variable rx_cv_;
    uint64_t rx_seq_ = 0;
    std::thread net_thread_;
    bool stop_ = false;
    // Read from any thread without mutex_ (TraceEnabled, InhibitPowerDown).
    std::atomic<bool> link_open_{false};
    std::atomic<bool> stay_awake_{false};
    uint8_t bssid_[6]{};
    bool has_bssid_ = false;
    bool title_due_ = false;
    std::unique_ptr<mpnet::MpLink> link_;
    LocalMpTuning base_tuning_;  // as configured; tuning_ is what Begin chose
    uint32_t online_epoch_ = 0;
    mpnet::Reliable rel_;
    std::map<uint32_t, PeerInfo> peers_;
    std::chrono::steady_clock::time_point last_hello_{};
    // Beacon watch: written on the emulation thread, polled from the
    // frontend thread.
    std::mutex beacon_mutex_;
    mpnet::BeaconWatch beacon_watch_;
    std::chrono::steady_clock::time_point beacon_logged_at_{};
    unsigned beacon_unlogged_ = 0;
    bool host_valid_ = false;
    NdsNetplayHostInfo host_info_;
    std::vector<uint8_t> own_beacon_;  // under beacon_mutex_
    // Lobby beacons. The list and the join request are set and taken by the
    // lobby thread, under replay_mutex_; the rest is the emulation thread's.
    struct ReplayBeacon {
        std::vector<uint8_t> frame;
        std::chrono::steady_clock::time_point last_given{};
    };
    struct HeldFrame {
        std::chrono::steady_clock::time_point at;
        LocalMpFrame frame;
    };
    // A scanning DS listens to each channel for a few tens of ms; hand a
    // host's beacon over about that often while the guest is on its channel.
    static constexpr std::chrono::milliseconds kReplayInterval{20};
    static constexpr size_t kMaxHeld = 4;
    static constexpr std::chrono::seconds kHeldLifetime{10};
    std::mutex replay_mutex_;
    std::vector<ReplayBeacon> replay_;
    bool join_request_ = false;
    uint8_t join_bssid_[6]{};
    std::deque<HeldFrame> held_;
    bool online_link_ = false;
    std::atomic<int> rx_channel_{-1};
    // Always-on wait/traffic counters (see NdsLocalMpStats in wifi_net.h).
    // Relaxed atomics: written on the emulation and network threads, read from
    // the debug-server thread.
    std::atomic<uint64_t> stats_frames_sent_{0};
    std::atomic<uint64_t> stats_frames_received_{0};
    std::atomic<uint64_t> stats_recv_replies_calls_{0};
    std::atomic<uint64_t> stats_recv_replies_timeouts_{0};
    std::atomic<uint64_t> stats_recv_replies_wait_us_{0};
    std::atomic<uint64_t> stats_recv_host_calls_{0};
    std::atomic<uint64_t> stats_recv_host_timeouts_{0};
    std::atomic<uint64_t> stats_recv_host_wait_us_{0};
    std::atomic<uint64_t> stats_stale_reply_drops_{0};
    std::atomic<uint64_t> stats_late_replies_{0};
    std::atomic<uint64_t> stats_late_ack_only_{0};
    std::atomic<uint64_t> stats_late_trimmed_{0};
    std::atomic<uint64_t> stats_late_gap_waits_{0};
    std::atomic<uint64_t> stats_injected_drops_{0};
    std::atomic<uint64_t> stats_bytes_sent_{0};
    std::atomic<uint64_t> stats_bytes_received_{0};
    std::atomic<uint64_t> stats_wire_bytes_sent_{0};      // datagrams, all peers
    std::atomic<uint64_t> stats_wire_bytes_received_{0};
    std::mutex title_mutex_;
    std::vector<uint8_t> title_rx_;
    std::chrono::steady_clock::time_point title_rx_at_;
    std::atomic<uint64_t> stats_sent_by_type_[4] = {};
    std::atomic<uint64_t> stats_received_by_type_[4] = {};
    std::atomic<uint64_t> stats_reply_latency_[7] = {};
    std::atomic<uint64_t> stats_turnaround_[7] = {};
    std::atomic<uint64_t> stats_rel_retransmits_{0};
    std::atomic<uint64_t> stats_rel_duplicates_{0};
    std::atomic<uint64_t> stats_rel_reordered_{0};
    std::atomic<uint64_t> stats_rel_gap_skips_{0};
    std::atomic<uint64_t> stats_rel_give_ups_{0};
    std::atomic<uint64_t> stats_rel_held_{0};
    std::atomic<uint64_t> stats_rel_fast_retransmits_{0};
    std::atomic<uint64_t> stats_rel_recovered_{0};
    std::atomic<uint64_t> stats_rel_redundant_bytes_{0};
    std::atomic<uint64_t> stats_rel_redundancy_{0};
    std::atomic<uint64_t> stats_peers_{0};
    std::chrono::steady_clock::time_point last_cmd_send_wall_{};
    std::chrono::steady_clock::time_point last_cmd_recv_wall_{};
    std::chrono::steady_clock::time_point stats_log_last_{};
    NdsLocalMpStats stats_log_prev_{};
};

class LocalWfcPeerBridge {
public:
    void Configure(uint32_t instance) {
        enabled_ = instance < kMaxInstances;
        instance_ = instance;
    }

    void Begin() {
        if (!enabled_) return;
#ifdef _WIN32
        if (socket_ != INVALID_SOCKET) return;

        socket_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == INVALID_SOCKET) {
            melonDS::Platform::Log(melonDS::Platform::Error,
                "[wfc_peer] socket failed: %d\n", WSAGetLastError());
            return;
        }

        BOOL reset_enabled = FALSE;
        DWORD bytes_returned = 0;
        WSAIoctl(socket_, SIO_UDP_CONNRESET, &reset_enabled,
                 sizeof(reset_enabled), nullptr, 0, &bytes_returned,
                 nullptr, nullptr);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(kBasePort + instance_));
        if (::bind(socket_, reinterpret_cast<sockaddr*>(&addr),
                   sizeof(addr)) == SOCKET_ERROR) {
            melonDS::Platform::Log(melonDS::Platform::Error,
                "[wfc_peer] bind 127.0.0.1:%u failed: %d\n",
                static_cast<unsigned>(kBasePort + instance_),
                WSAGetLastError());
            CloseSocket();
            return;
        }

        u_long nonblocking = 1;
        if (ioctlsocket(socket_, FIONBIO, &nonblocking) == SOCKET_ERROR) {
            melonDS::Platform::Log(melonDS::Platform::Error,
                "[wfc_peer] nonblocking setup failed: %d\n", WSAGetLastError());
            CloseSocket();
            return;
        }

        melonDS::Platform::Log(melonDS::Platform::Info,
            "[wfc_peer] enabled instance=%u port=%u\n",
            static_cast<unsigned>(instance_),
            static_cast<unsigned>(kBasePort + instance_));
#else
        melonDS::Platform::Log(melonDS::Platform::Warn,
            "[wfc_peer] localhost UDP transport is currently Windows-only\n");
#endif
    }

    void End() {
#ifdef _WIN32
        CloseSocket();
#endif
    }

    bool ForwardIfPeerFrame(const uint8_t* data, int len) {
        if (!enabled_ || !data) return false;
        uint32_t target = 0;
        if (!IsPeerFrame(data, len, &target)) return false;
#ifdef _WIN32
        if (socket_ == INVALID_SOCKET) return false;
        if (len <= 0 || static_cast<size_t>(len) > kMaxFrameBytes) return true;

        std::vector<uint8_t> datagram;
        datagram.reserve(kHeaderBytes + static_cast<size_t>(len));
        WriteLe32(&datagram, kMagic);
        WriteLe32(&datagram, instance_);
        WriteLe32(&datagram, static_cast<uint32_t>(len));
        datagram.insert(datagram.end(), data, data + len);
        // The sender routed this frame to its local gateway MAC. The receiving
        // WifiAP filters on Ethernet destination before the IP stack sees the
        // packet, so make the localhost-carried copy a broadcast Ethernet
        // frame while leaving the IP/UDP payload untouched.
        for (size_t i = 0; i < 6u; ++i) datagram[kHeaderBytes + i] = 0xFFu;

        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        peer.sin_port = htons(static_cast<uint16_t>(kBasePort + target));
        if (::sendto(socket_, reinterpret_cast<const char*>(datagram.data()),
                     static_cast<int>(datagram.size()), 0,
                     reinterpret_cast<sockaddr*>(&peer),
                     sizeof(peer)) == SOCKET_ERROR) {
            if (send_error_log_counter_ < 8u) {
                ++send_error_log_counter_;
                melonDS::Platform::Log(melonDS::Platform::Warn,
                    "[wfc_peer] sendto 127.0.0.1:%u failed: %d\n",
                    static_cast<unsigned>(kBasePort + target),
                    WSAGetLastError());
            }
        }
#endif
        return true;
    }

    void DrainTo(BoundedPacketQueue* rx_queue,
                 std::atomic<uint32_t>* rx_drop_counter) {
#ifdef _WIN32
        if (!enabled_ || socket_ == INVALID_SOCKET || !rx_queue) return;
        for (;;) {
            uint8_t datagram[kHeaderBytes + kMaxFrameBytes];
            sockaddr_in from{};
            int from_len = sizeof(from);
            const int got = ::recvfrom(
                socket_, reinterpret_cast<char*>(datagram), sizeof(datagram),
                0, reinterpret_cast<sockaddr*>(&from), &from_len);
            if (got == SOCKET_ERROR) {
                const int err = WSAGetLastError();
                if (err != WSAEWOULDBLOCK && err != WSAECONNRESET) {
                    melonDS::Platform::Log(melonDS::Platform::Warn,
                        "[wfc_peer] recvfrom failed: %d\n", err);
                }
                return;
            }
            if (got < static_cast<int>(kHeaderBytes)) continue;
            if (ReadLe32(datagram) != kMagic) continue;
            const uint32_t sender = ReadLe32(datagram + 4u);
            const uint32_t len = ReadLe32(datagram + 8u);
            if (sender == instance_ || sender >= kMaxInstances) continue;
            if (len > kMaxFrameBytes) continue;
            if (kHeaderBytes + len != static_cast<uint32_t>(got)) continue;

            std::vector<uint8_t> packet(datagram + kHeaderBytes,
                                        datagram + kHeaderBytes + len);
            if (!rx_queue->TryPush(std::move(packet)) && rx_drop_counter) {
                rx_drop_counter->fetch_add(1, std::memory_order_relaxed);
            }
        }
#else
        (void)rx_queue;
        (void)rx_drop_counter;
#endif
    }

private:
    static constexpr uint32_t kMagic = 0x50434657u;
    static constexpr uint32_t kMaxInstances = 16;
    static constexpr uint32_t kHeaderBytes = 12;
    static constexpr size_t kMaxFrameBytes = kWifiNetMaxPacketBytes;
    static constexpr uint16_t kBasePort = 27610;

    bool IsPeerFrame(const uint8_t* data, int len, uint32_t* target) const {
        if (len < 14 + 20) return false;
        if (ReadNet16(data + 12u) != 0x0800u) return false;
        const size_t ip = 14u;
        const uint8_t version = static_cast<uint8_t>(data[ip] >> 4u);
        const size_t ihl = static_cast<size_t>(data[ip] & 0x0Fu) * 4u;
        if (version != 4u || ihl < 20u ||
            static_cast<size_t>(len) < ip + ihl) {
            return false;
        }
        const uint32_t dst = ReadNet32(data + ip + 16u);
        if ((dst & 0xFFFF00FFu) != 0x0A400010u) return false;
        const uint32_t peer = (dst >> 8u) & 0xFFu;
        if (peer >= kMaxInstances || peer == instance_) return false;
        if (target) *target = peer;
        return true;
    }

#ifdef _WIN32
    void CloseSocket() {
        if (socket_ == INVALID_SOCKET) return;
        closesocket(socket_);
        socket_ = INVALID_SOCKET;
    }
#endif

    bool enabled_ = false;
    uint32_t instance_ = 0;
    uint32_t send_error_log_counter_ = 0;
#ifdef _WIN32
    SOCKET socket_ = INVALID_SOCKET;
#endif
};

struct WifiBridgeState {
    melonDS::NDS nds;
    std::unique_ptr<melonDS::Wifi> wifi;
    melonDS::Net net;
    bool net_instance_registered = false;

    // Non-owning: live socket/adapter backends are owned by `net` and called
    // only from the worker thread. Slirp also keeps the concrete pointer below
    // so its extra poll-error counters remain observable.
    melonDS::NetDriver* live_driver = nullptr;

    // Non-owning: `net` (above) owns the actual melonDS::NetDriver via
    // unique_ptr. Kept separately because PollHostSockets() is not part
    // of the NetDriver virtual interface (NetDriver.h is not a file this
    // pass owns/may extend), so reaching it needs the concrete type.
    // Valid for exactly as long as `net`'s driver is set, which is from
    // the end of nds_wifi3d_attach() until this struct's destructor runs
    // (net's own destruction happens after StopWorker() below, so the
    // worker thread never dereferences this after it goes stale).
    melonDS::Net_Slirp* slirp_driver = nullptr;

    // Wiimmfi M8: mirrors slirp_driver above, but for the replay backend
    // (net/net_replay.h) -- mutually exclusive with slirp_driver (attach()
    // constructs exactly one of the two, per NdsWifiNetworkConfig::backend).
    // Non-owning for the same reason: `net` owns the concrete NetDriver via
    // unique_ptr; this is only kept separately because SetCurrentCycle/
    // SetCurrentPCs and the mismatch-query accessors are not part of the
    // NetDriver virtual interface, so reaching them needs the concrete
    // type. Never a worker-thread concern: unlike slirp_driver, this is
    // touched ONLY from the emulation thread (replay never starts a worker
    // thread at all -- see nds_wifi3d_attach()).
    melonDS::NetReplay* replay_driver = nullptr;

    // Wiimmfi M8: live packet capture, independent of which backend is
    // active (see NdsWifiNetworkConfig::capture_out_path). No-op (is_open()
    // == false) unless a capture_out_path was configured and its Open()
    // call actually succeeded.
    NdsNetCaptureWriter capture_writer;
    LocalMpTransport local_mp;
    LocalWfcPeerBridge local_wfc_peer;
    // Emulation thread only (Net_SendPacket).
    NdsWfcLocalServer wfc_server;

    NdsWifiNetworkState network_state;

    BoundedPacketQueue tx_queue{kWifiNetTxQueueCapacity};  // guest -> host
    BoundedPacketQueue rx_queue{kWifiNetRxQueueCapacity};  // host -> guest

    std::mutex guest_mac_mutex;
    std::array<uint8_t, 6> guest_mac{};
    bool guest_mac_known = false;
    uint32_t guest_ipv4 = 0;
    bool guest_ipv4_known = false;

    // Incremented (worker thread) whenever rx_queue.TryPush fails.
    // net_ring_push is not thread-safe (see the design comment above), so
    // the actual ring write happens on the emulation thread's next
    // Net_RecvPacket call, which drains this counter via exchange(0).
    std::atomic<uint32_t> rx_dropped_since_last_report{0};
    // Pcap frames that match this guest but exceed the emulated RX buffer
    // limit use the same emulation-thread rendezvous, with a distinct aux.
    // Oversized unrelated LAN frames are rejected before this counter.
    std::atomic<uint32_t> pcap_rx_oversize_since_last_report{0};

    std::atomic<bool> worker_stop{false};
    std::mutex wake_mutex;
    std::condition_variable wake_cv;
    bool wake_pending = false;
    melonDS::Platform::Thread* worker_thread = nullptr;

    void StopWorker() {
        if (!worker_thread) return;
        worker_stop.store(true, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(wake_mutex);
            wake_pending = true;
        }
        wake_cv.notify_all();
        // Blocks until the worker thread's loop observes worker_stop and
        // returns -- bounded by the loop's own idle-wait granularity
        // (a few milliseconds, see WifiWorkerThreadMain), never by a
        // host-socket wait: PollHostSockets()'s poll() is unconditionally
        // non-blocking (patch 0002's clamp, retained in PollHostSockets),
        // so the worker is never stuck inside a long syscall when this
        // runs.
        melonDS::Platform::Thread_Wait(worker_thread);
        melonDS::Platform::Thread_Free(worker_thread);
        worker_thread = nullptr;
        melonDS::Platform::Log(melonDS::Platform::Info,
            "[wifi_net] host network worker thread stopped\n");
    }

    // Destructor body runs BEFORE member destruction (net, wifi, nds are
    // destroyed after this returns) -- see the design comment above for
    // why that ordering is exactly what makes shutdown safe.
    ~WifiBridgeState() { StopWorker(); }
};

std::unique_ptr<WifiBridgeState> g_bridge;

bool CurrentBssid(uint8_t out[6]) {
    if (!g_bridge || !g_bridge->wifi) return false;
    std::memcpy(out, g_bridge->wifi->GetBSSID(), 6);
    for (int i = 0; i < 6; ++i)
        if (out[i] != 0) return true;
    return false;
}

void LearnGuestMacFromTx(WifiBridgeState* state, const uint8_t* data,
                         int len) {
    if (!state || !data || len < 12) return;
    std::lock_guard<std::mutex> lock(state->guest_mac_mutex);
    for (size_t i = 0; i < state->guest_mac.size(); ++i)
        state->guest_mac[i] = data[6u + i];
    state->guest_mac_known = true;
}

#if defined(NDS_ENABLE_PCAP_BACKEND)
void LearnGuestIpv4FromTx(WifiBridgeState* state, const uint8_t* data,
                          int len) {
    if (!state || !data || len < 14) return;
    uint32_t ip = 0;
    const uint16_t ethertype = ReadBe16(data + 12u);
    if (ethertype == 0x0800u && len >= 14 + 20) {
        const size_t ipv4 = 14u;
        const uint8_t version = static_cast<uint8_t>(data[ipv4] >> 4u);
        const size_t ihl = static_cast<size_t>(data[ipv4] & 0x0Fu) * 4u;
        if (version == 4u && ihl >= 20u &&
            static_cast<size_t>(len) >= ipv4 + ihl) {
            ip = ReadBe32(data + ipv4 + 12u);
        }
    } else if (ethertype == 0x0806u && len >= 14 + 28) {
        const size_t arp = 14u;
        if (ReadBe16(data + arp + 0u) == 1u &&
            ReadBe16(data + arp + 2u) == 0x0800u &&
            data[arp + 4u] == 6u && data[arp + 5u] == 4u) {
            ip = ReadBe32(data + arp + 14u);
        }
    }
    if (ip == 0u || ip == 0xFFFFFFFFu) return;
    std::lock_guard<std::mutex> lock(state->guest_mac_mutex);
    state->guest_ipv4 = ip;
    state->guest_ipv4_known = true;
}

bool ShouldAcceptPcapRxFrame(WifiBridgeState* state, const uint8_t* data,
                             int len) {
    if (!state || !data || len < 14) return false;

    std::array<uint8_t, 6> guest_mac{};
    bool guest_mac_known = false;
    uint32_t guest_ipv4 = 0;
    bool guest_ipv4_known = false;
    {
        std::lock_guard<std::mutex> lock(state->guest_mac_mutex);
        guest_mac = state->guest_mac;
        guest_mac_known = state->guest_mac_known;
        guest_ipv4 = state->guest_ipv4;
        guest_ipv4_known = state->guest_ipv4_known;
    }

    const uint8_t* dst = data;
    const uint8_t* src = data + 6u;
    if (guest_mac_known && MacEqual(src, guest_mac)) return false;
    if (guest_mac_known && MacEqual(dst, guest_mac)) {
        return IsPcapGuestUnicastFrame(data, len, guest_mac, guest_mac_known,
                                       guest_ipv4, guest_ipv4_known);
    }
    if (IsBroadcastMac(dst)) {
        return IsPcapRequiredBroadcastFrame(
            data, len, guest_mac, guest_mac_known,
            guest_ipv4, guest_ipv4_known);
    }
    if (dst[0] & 1u) return false;
    return false;
}
#endif

// The worker thread's whole life: drain outbound packets to the driver,
// poll host sockets (non-blocking), wait briefly, repeat. Every access to
// state->slirp_driver here is safe by construction: this function is the
// ONLY caller of SendPacket()/PollHostSockets() on the concrete driver
// (see the class comments), and it never runs before the driver is
// constructed (the thread is created after slirp_driver is set, in
// nds_wifi3d_attach()) nor after it is destroyed (StopWorker() joins this
// thread before WifiBridgeState's members, including the driver, are torn
// down).
void WifiWorkerThreadMain(WifiBridgeState* state) {
    melonDS::Platform::Log(melonDS::Platform::Info,
        "[wifi_net] host network worker thread started\n");
    std::vector<uint8_t> pkt;
    while (!state->worker_stop.load(std::memory_order_relaxed)) {
        while (state->tx_queue.TryPop(&pkt)) {
            if (state->live_driver)
                state->live_driver->SendPacket(
                    pkt.data(), static_cast<int>(pkt.size()));
        }
        if (state->slirp_driver)
            state->slirp_driver->PollHostSockets();
        else if (state->live_driver)
            state->live_driver->RecvCheck();
        state->local_wfc_peer.DrainTo(&state->rx_queue,
                                      &state->rx_dropped_since_last_report);

        std::unique_lock<std::mutex> lock(state->wake_mutex);
        state->wake_cv.wait_for(
            lock, std::chrono::milliseconds(2),
            [state] {
                return state->wake_pending ||
                       state->worker_stop.load(std::memory_order_relaxed);
            });
        state->wake_pending = false;
    }
    melonDS::Platform::Log(melonDS::Platform::Info,
        "[wifi_net] host network worker thread loop exiting\n");
}

}  // namespace

namespace melonDS::Platform {

int Net_SendPacket(u8* data, int len, void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;
    if (len <= 0) return 0;
    // network.enabled=false: no backend was attached at all (see
    // nds_wifi3d_attach()) -- absorb the packet silently rather than
    // queueing it for a worker thread that will never exist to drain it.
    // Wiimmfi M8: a replay backend attaches replay_driver instead of a live
    // backend, so "no backend at all" must check both.
    if (!g_bridge->live_driver && !g_bridge->replay_driver) return len;
    if (static_cast<size_t>(len) > kWifiNetMaxPacketBytes) {
        // Net_Slirp::SendPacket would reject this anyway; fail fast on
        // the emulation thread instead of spending queue capacity on a
        // packet the worker thread would just drop.
        net_ring_push(NDS_NET_EVENT_BACKEND_DROP, /*direction=*/0, 0, 0,
                      nullptr, nullptr, 0, 0, 0, 0,
                      static_cast<uint16_t>(len), /*aux=*/2u);
        return 0;
    }
    LearnGuestMacFromTx(g_bridge.get(), data, len);
#if defined(NDS_ENABLE_PCAP_BACKEND)
    if (g_network_config.backend == NdsNetBackendKind::Pcap)
        LearnGuestIpv4FromTx(g_bridge.get(), data, len);
#endif
    // Passive protocol classification (Wiimmfi M3 task 1): read-only decode
    // of the exact bytes about to be queued -- never alters what gets sent.
    // See net_classify.h for the full design note. This is the guest->host
    // (TX/egress) side of the bridge/backend boundary named in the task.
    net_classify_ethernet_frame(data, static_cast<size_t>(len), /*direction=*/0);

    // Wiimmfi M8: live capture, independent of which backend is active.
    if (g_bridge->capture_writer.is_open()) {
        g_bridge->capture_writer.Write(scheduler_system_timestamp(),
                                        kNdsNetCaptureDirTx, data,
                                        static_cast<size_t>(len));
    }

    if (g_bridge->local_wfc_peer.ForwardIfPeerFrame(data, len))
        return len;

    // provider = "built-in": Nintendo's servers answered here, on the
    // emulation thread; the answers join the frames from the backend.
    if (g_network_config.wfc_builtin_server && !g_bridge->replay_driver) {
        std::vector<std::vector<uint8_t>> replies;
        if (g_bridge->wfc_server.HandleTx(data, len, &replies)) {
            for (auto& reply : replies) {
                if (!g_bridge->rx_queue.TryPush(std::move(reply)))
                    net_ring_push(NDS_NET_EVENT_BACKEND_DROP, /*direction=*/1,
                                  0, 0, nullptr, nullptr, 0, 0, 0, 0, 0,
                                  /*aux=*/1u);
            }
            return len;
        }
    }

    if (g_bridge->replay_driver) {
        // Synchronous, in-memory comparison -- no host I/O, no queue, no
        // worker thread involved, so calling straight through on the
        // emulation thread is exactly as safe as calling any other pure
        // function here. See net_replay.h's class comment for the full
        // calling contract.
        g_bridge->replay_driver->SetCurrentCycle(scheduler_system_timestamp());
        g_bridge->replay_driver->SetCurrentPCs(scheduler_cpu_state(0).R[15],
                                                scheduler_cpu_state(1).R[15]);
        g_bridge->replay_driver->SendPacket(data, len);
        return len;
    }

    std::vector<uint8_t> pkt(data, data + len);
    if (!g_bridge->tx_queue.TryPush(std::move(pkt))) {
        // Detected on the emulation thread (this function's caller), so
        // the ring write is safe here directly -- see the design comment
        // above.
        net_ring_push(NDS_NET_EVENT_BACKEND_DROP, /*direction=*/0, 0, 0,
                      nullptr, nullptr, 0, 0, 0, 0,
                      static_cast<uint16_t>(len), /*aux=*/0u);
        return 0;
    }
    {
        std::lock_guard<std::mutex> lock(g_bridge->wake_mutex);
        g_bridge->wake_pending = true;
    }
    g_bridge->wake_cv.notify_all();
    return len;
}

int Net_RecvPacket(u8* data, void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;

    // Wiimmfi M8: give the replay driver the current guest cycle/PCs
    // before net.RecvPacket() below reaches its RecvCheck() -- see
    // net_replay.h's class comment for why this must happen on every call,
    // not just the first.
    if (g_bridge->replay_driver) {
        g_bridge->replay_driver->SetCurrentCycle(scheduler_system_timestamp());
        g_bridge->replay_driver->SetCurrentPCs(scheduler_cpu_state(0).R[15],
                                                scheduler_cpu_state(1).R[15]);
    }

    // The only place host-arrived packets become guest-visible: drain
    // every packet the worker thread queued since the last guest RX tick
    // into the vendored per-instance dispatch queue (Net::RXEnqueue --
    // the same entry point real melonDS's own frontend uses for this
    // exact callback, src/frontend/qt_sdl/main.cpp). This function is
    // reached only from Wifi::CheckRX(0)'s guest-cycle-scheduled poll
    // (via WifiAP::RecvPacket), so this drain is inherently quantized to
    // that tick, never to host wall-clock. (In replay mode, rx_queue is
    // never pushed to at all -- see nds_wifi3d_attach() -- so this loop is
    // a harmless no-op there; the replay driver's own due-frame delivery
    // happens inside net.RecvPacket() below, via RecvCheck().)
    std::vector<uint8_t> pkt;
    while (g_bridge->rx_queue.TryPop(&pkt)) {
        g_bridge->net.RXEnqueue(pkt.data(), static_cast<int>(pkt.size()));
    }

    // Surface any worker-thread rx_queue drops here -- net_ring_push must
    // run on the emulation thread (see the design comment above); this is
    // that rendezvous point.
    const uint32_t dropped = g_bridge->rx_dropped_since_last_report.exchange(
        0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < dropped; ++i) {
        net_ring_push(NDS_NET_EVENT_BACKEND_DROP, /*direction=*/1, 0, 0,
                      nullptr, nullptr, 0, 0, 0, 0, 0, /*aux=*/1u);
    }
    const uint32_t oversized =
        g_bridge->pcap_rx_oversize_since_last_report.exchange(
            0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < oversized; ++i) {
        net_ring_push(NDS_NET_EVENT_BACKEND_DROP, /*direction=*/1, 0, 0,
                      nullptr, nullptr, 0, 0, 0, 0,
                      static_cast<uint16_t>(kWifiNetMaxPacketBytes),
                      /*aux=*/3u);
    }

    // ndsrecomp: PollHostSockets() (worker thread, see Net_Slirp.h's
    // TakePollErrorCount() doc comment) records genuine host-socket
    // poll() failures via an atomic counter rather than silently
    // discarding them -- the return value used to feed straight into
    // slirp_pollfds_poll's boolean `error` flag and nowhere else.
    // Surface it here, the same rendezvous point already used for
    // rx_queue drops above, and for the identical reason (net_ring_push
    // must run on the emulation thread).
    if (g_bridge->slirp_driver) {
        const uint32_t poll_errors =
            g_bridge->slirp_driver->TakePollErrorCount();
        if (poll_errors) {
            net_ring_push(NDS_NET_EVENT_BACKEND_ERROR, /*direction=*/1, 0,
                          static_cast<uint32_t>(
                              g_bridge->slirp_driver->LastPollError()),
                          nullptr, nullptr, 0, 0, 0, 0, 0,
                          /*aux=*/poll_errors);
        }
    }

    const int recv_len = g_bridge->net.RecvPacket(data, kNetInstance);
    // Passive protocol classification (Wiimmfi M3 task 1), symmetric to the
    // TX hook above: read-only decode of the exact bytes just delivered to
    // the guest, after RecvPacket has already filled `data` -- this is the
    // host->guest (RX/ingress) side of the bridge/backend boundary.
    if (recv_len > 0) {
        net_classify_ethernet_frame(data, static_cast<size_t>(recv_len),
                                    /*direction=*/1);
        // Wiimmfi M8: live capture, independent of which backend is active.
        if (g_bridge->capture_writer.is_open()) {
            g_bridge->capture_writer.Write(scheduler_system_timestamp(),
                                            kNdsNetCaptureDirRx, data,
                                            static_cast<size_t>(recv_len));
        }
    }
    return recv_len;
}

void MP_Begin(void* userdata) {
    (void)userdata;
    g_savestate_network_guard.SetWifiDeviceActive(true);
    g_local_mp_radio_on.store(true);
    if (g_bridge) g_bridge->local_mp.Begin();
}

void MP_End(void* userdata) {
    (void)userdata;
    if (g_bridge) g_bridge->local_mp.End();
    if (g_local_mp_radio_on.exchange(false))
        std::fprintf(stderr, "[local_mp] radio off\n");
    g_savestate_network_guard.SetWifiDeviceActive(false);
}

int MP_SendPacket(u8* data, int len, u64 timestamp, void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;
    return g_bridge->local_mp.SendPacket(data, len, timestamp);
}

int MP_RecvPacket(u8* data, u64* timestamp, void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;
    return g_bridge->local_mp.RecvPacket(data, timestamp);
}

int MP_SendCmd(u8* data, int len, u64 timestamp, void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;
    return g_bridge->local_mp.SendCmd(data, len, timestamp);
}

int MP_SendReply(u8* data, int len, u64 timestamp, u16 aid,
                 void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;
    return g_bridge->local_mp.SendReply(data, len, timestamp, aid);
}

int MP_SendAck(u8* data, int len, u64 timestamp, void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;
    return g_bridge->local_mp.SendAck(data, len, timestamp);
}

int MP_RecvHostPacket(u8* data, u64* timestamp, void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;
    return g_bridge->local_mp.RecvHostPacket(data, timestamp);
}

u16 MP_RecvReplies(u8* data, u64 timestamp, u16 aidmask, void* userdata) {
    (void)userdata;
    if (!g_bridge) return 0;
    return g_bridge->local_mp.RecvReplies(data, timestamp, aidmask);
}

}  // namespace melonDS::Platform

// ── process-wide Winsock lifecycle ──────────────────────────────────────
// See wifi_net.h's declaration comment for the full rationale (fixes
// main.cpp's boot()-starts-a-Winsock-using-worker-thread-before-anyone-
// called-WSAStartup bug). WSAStartup is reference-counted by the OS, so
// this pair coexisting with debug_server.cpp's own pre-existing
// WSAStartup/WSACleanup calls is intentional and harmless -- each success
// increments a per-process count that the matching cleanup call
// decrements; Winsock itself only tears down once the count reaches zero.

bool nds_net_platform_init() {
#ifdef _WIN32
    WSADATA wsa;
    const int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (rc != 0) {
        std::fprintf(stderr,
            "[wifi_net] WSAStartup failed (error %d) -- host networking is "
            "unavailable this run\n", rc);
        return false;
    }
    std::fprintf(stderr,
        "[wifi_net] Winsock initialized (WSAStartup 2.2) before boot()\n");
    return true;
#else
    return true;
#endif
}

void nds_net_platform_shutdown() {
#ifdef _WIN32
    WSACleanup();
#endif
}

// ── device-model attach seam ────────────────────────────────────────────

melonDS::Wifi* nds_wifi3d_attach() {
    if (g_bridge) return g_bridge->wifi.get();

    g_savestate_network_guard.BeginAttach();
    nds_savestate_set_eligibility_hook(wifi_savestate_eligibility_hook,
                                       nullptr);
    g_bridge = std::make_unique<WifiBridgeState>();
    g_bridge->network_state.attached = true;
    g_bridge->network_state.network_enabled = g_network_config.enabled;
    g_bridge->network_state.backend = g_network_config.backend;
    g_bridge->network_state.wfc_enabled = g_network_config.wfc_enabled;
    g_bridge->network_state.wfc_dns_ipv4 = g_network_config.wfc_dns_ipv4;
    g_bridge->network_state.pcap_adapter_requested =
        g_network_config.pcap_adapter;
    {
        LocalMpTuning tuning;
        tuning.delay_ms = g_network_config.local_wireless_delay_ms;
        tuning.jitter_ms = g_network_config.local_wireless_jitter_ms;
        tuning.loss_pct = g_network_config.local_wireless_loss_pct;
        tuning.late_replies = g_network_config.local_wireless_late_replies;
        tuning.reply_budget_us =
            g_network_config.local_wireless_reply_budget_us;
        tuning.stats_log = g_network_config.local_wireless_stats_log;
        tuning.trace = g_network_config.local_wireless_trace;
        tuning.stay_awake = g_network_config.local_wireless_stay_awake;
        tuning.lan = g_network_config.local_wireless_lan;
        for (const std::string& text :
             g_network_config.local_wireless_peers) {
            mpnet::PeerAddr addr;
            std::string error;
            if (mpnet::ParsePeerAddress(
                    text, g_network_config.local_wireless_base_port, &addr,
                    &error))
                tuning.peers.push_back(addr);
            else
                std::fprintf(stderr, "[local_mp] %s, ignored\n",
                             error.c_str());
        }
        g_bridge->local_mp.Configure(
            g_network_config.local_wireless_enabled,
            g_network_config.local_wireless_instance,
            g_network_config.local_wireless_base_port, tuning);
    }
    g_bridge->local_wfc_peer.Configure(
        g_network_config.slirp_virtual_network_instance);
    if (g_network_config.local_wireless_enabled) {
        melonDS::Platform::Log(melonDS::Platform::Info,
            "[local_mp] configured instance=%u base_port=%u\n",
            static_cast<unsigned>(g_network_config.local_wireless_instance),
            static_cast<unsigned>(g_network_config.local_wireless_base_port));
    }
    g_bridge->nds.SPI.SetFirmwareSource(nds_firmware_bytes(),
                                         nds_firmware_size());

    g_bridge->net.RegisterInstance(kNetInstance);
    g_bridge->net_instance_registered = true;

    // network.enabled=false (--network off): the guest-visible Wi-Fi
    // device model above is still fully constructed (the hardware exists
    // and the guest can still scan/associate with the virtual AP), but no
    // host networking backend is attached at all -- slirp_driver/
    // worker_thread stay null, and Net_SendPacket/Net_RecvPacket below
    // become unconditional no-ops the moment they see that. This is the
    // "no host networking backend" mode named in the task, distinct from
    // wfc_enabled=false (which just means "use upstream melonDS's own
    // local-getaddrinfo DNS synthesis instead of a configured WFC
    // provider" -- a fully-networked default).
    if (g_network_config.enabled) {
        // Wiimmfi M8: live capture, independent of which backend gets
        // attached below -- open it first so even the very first frame
        // either backend produces is captured.
        if (!g_network_config.capture_out_path.empty()) {
            const bool opened = g_bridge->capture_writer.Open(
                g_network_config.capture_out_path,
                g_network_config.capture_sanitize,
                g_network_config.capture_write_pcap,
                g_network_config.capture_scenario_tag,
                g_network_config.rom_sha1);
            melonDS::Platform::Log(
                opened ? melonDS::Platform::Info : melonDS::Platform::Error,
                "[wifi_net] capture-out %s '%s' (sanitize=%d, pcap=%d)\n",
                opened ? "opened" : "FAILED to open",
                g_network_config.capture_out_path.c_str(),
                g_network_config.capture_sanitize ? 1 : 0,
                g_network_config.capture_write_pcap ? 1 : 0);
        }

        if (g_network_config.backend == NdsNetBackendKind::Replay) {
            // Wiimmfi M8: host Internet is disabled entirely for this
            // backend -- no sockets, no libslirp, no worker thread (see
            // below). `replay_records` was already loaded and fully
            // validated by main.cpp's CLI handling (NdsNetCaptureReader::
            // ReadAll), so this constructor never itself parses a file.
            auto replay = std::make_unique<melonDS::NetReplay>(
                std::move(g_network_config.replay_records),
                [](const melonDS::u8* data, int len) noexcept {
                    if (!g_bridge || len <= 0) return;
                    // Synchronous: RecvCheck() (which invokes this
                    // callback) is itself only ever called from
                    // Net::RecvPacket on the emulation thread, at a guest
                    // RX tick -- see Net_RecvPacket above -- so enqueueing
                    // straight into the Dispatcher here needs no cross-
                    // thread queue at all (unlike the live slirp path's
                    // worker-thread callback, which DOES need the
                    // rx_queue hop below).
                    g_bridge->net.RXEnqueue(data, len);
                },
                g_network_config.replay_sanitized);
            g_bridge->replay_driver = replay.get();
            const uint64_t tx_total = g_bridge->replay_driver->TxTotalCount();
            const uint64_t rx_total = g_bridge->replay_driver->RxTotalCount();
            g_bridge->net.SetDriver(std::move(replay));
            melonDS::Platform::Log(melonDS::Platform::Info,
                "[wifi_net] network backend attached: REPLAY (%llu TX, "
                "%llu RX recorded frame(s); host networking fully "
                "disabled)\n",
                (unsigned long long)tx_total, (unsigned long long)rx_total);
        } else if (g_network_config.backend == NdsNetBackendKind::Pcap) {
#if defined(NDS_ENABLE_PCAP_BACKEND)
            auto pcap_lib = melonDS::LibPCap::New();
            if (!pcap_lib) {
                std::fprintf(stderr,
                    "[wifi_net] --network-backend pcap requested, but no "
                    "Npcap/WinPcap runtime library could be loaded\n");
                std::exit(2);
            }

            std::vector<melonDS::AdapterData> adapters =
                pcap_lib->GetAdapters();
            std::string pcap_rejection_reason;
            const melonDS::AdapterData* selected =
                ChoosePcapAdapter(adapters, g_network_config.pcap_adapter,
                                  &pcap_rejection_reason);
            if (!selected) {
                std::fprintf(stderr,
                    "[wifi_net] --network-backend pcap could not select an "
                    "adapter%s%s%s: %s. Single-client WFC menu probes should "
                    "use --network-backend slirp; pcap requires a real LAN "
                    "adapter with DHCP reachability.\n",
                    g_network_config.pcap_adapter.empty() ? "" :
                        " matching '",
                    g_network_config.pcap_adapter.empty() ? "" :
                        g_network_config.pcap_adapter.c_str(),
                    g_network_config.pcap_adapter.empty() ? "" : "'",
                    pcap_rejection_reason.empty() ? "no suitable adapter" :
                        pcap_rejection_reason.c_str());
                LogPcapAdapters(adapters);
                std::exit(2);
            }

            auto pcap = pcap_lib->Open(*selected,
                [](const melonDS::u8* data, int len) noexcept {
                    if (!g_bridge || len <= 0) return;
                    if (!ShouldAcceptPcapRxFrame(g_bridge.get(), data, len))
                        return;
                    if (static_cast<size_t>(len) > kWifiNetMaxPacketBytes) {
                        g_bridge->pcap_rx_oversize_since_last_report.fetch_add(
                            1, std::memory_order_relaxed);
                        return;
                    }
                    std::vector<uint8_t> pkt(
                        data, data + static_cast<size_t>(len));
                    if (g_network_config.wfc_enabled &&
                        g_network_config.wfc_dns_ipv4 != 0u) {
                        RewriteDhcpDnsOption(&pkt,
                                             g_network_config.wfc_dns_ipv4);
                    }
                    if (!g_bridge->rx_queue.TryPush(std::move(pkt))) {
                        g_bridge->rx_dropped_since_last_report.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                });
            if (!pcap) {
                std::fprintf(stderr,
                    "[wifi_net] --network-backend pcap failed to open "
                    "adapter '%s'\n", selected->DeviceName);
                std::exit(2);
            }

            g_bridge->live_driver = pcap.get();
            g_bridge->net.SetDriver(std::move(pcap));
            g_bridge->network_state.live_backend_active = true;
            g_bridge->network_state.pcap_adapter_selected = true;
            g_bridge->network_state.pcap_device_name = selected->DeviceName;
            g_bridge->network_state.pcap_friendly_name =
                selected->FriendlyName;
            g_bridge->network_state.pcap_description =
                selected->Description;
            g_bridge->network_state.pcap_ipv4 =
                PcapAdapterIpv4String(*selected);
            melonDS::Platform::Log(melonDS::Platform::Info,
                "[wifi_net] network backend attached: PCAP device='%s' "
                "friendly='%s' ipv4=%s%s\n",
                selected->DeviceName, selected->FriendlyName,
                PcapAdapterIpv4String(*selected).c_str(),
                (g_network_config.wfc_enabled &&
                 g_network_config.wfc_dns_ipv4 != 0u)
                    ? " dhcp_dns_override=yes"
                    : " dhcp_dns_override=no");
#else
            std::fprintf(stderr,
                "[wifi_net] internal error: pcap backend selected in a build "
                "without NDS_ENABLE_PCAP_BACKEND\n");
            std::exit(2);
#endif
        } else {
            // Wiimmfi M4: when a WFC provider is configured, this overrides
            // the DHCP-advertised DNS server address so the guest's own DNS
            // queries are genuinely NAT-forwarded to that real address
            // instead of answered locally -- see the constructor's doc
            // comment in Net_Slirp.h and
            // patches/0006-net-slirp-configurable-nameserver.patch. 0 (the
            // default, wfc_enabled=false) preserves upstream's own behavior
            // exactly, which is how "ordinary DNS" is proven end-to-end
            // without this project's provider config at all.
            const melonDS::u32 nameserver_override =
                (g_network_config.wfc_enabled && g_network_config.wfc_dns_ipv4)
                    ? static_cast<melonDS::u32>(g_network_config.wfc_dns_ipv4)
                    : 0u;
            const melonDS::u32 virtual_subnet =
                0x0A400000u |
                ((g_network_config.slirp_virtual_network_instance & 0xFFu)
                 << 8u);

            // The libslirp send_packet callback: fires only from inside
            // Net_Slirp::PollHostSockets() or Net_Slirp::SendPacket()'s DNS
            // synthesis (HandleDNSFrame) -- both exclusively worker-thread
            // calls once the thread below is running (and, transiently during
            // this very construction, only from this thread, before the
            // worker starts). Never touches guest state directly: it only
            // ever hands the packet to the bounded rx_queue, which the
            // emulation thread later drains in Net_RecvPacket above.
            auto slirp = std::make_unique<melonDS::Net_Slirp>(
                [](const melonDS::u8* data, int len) noexcept {
                    if (!g_bridge || len <= 0) return;
                    std::vector<uint8_t> pkt(
                        data, data + static_cast<size_t>(len));
                    if (!g_bridge->rx_queue.TryPush(std::move(pkt))) {
                        g_bridge->rx_dropped_since_last_report.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                },
                nameserver_override,
                virtual_subnet);
            g_bridge->slirp_driver = slirp.get();
            g_bridge->live_driver = slirp.get();
            g_bridge->net.SetDriver(std::move(slirp));
            g_bridge->network_state.live_backend_active = true;
            g_bridge->local_wfc_peer.Begin();

            melonDS::Platform::Log(melonDS::Platform::Info,
                "[wifi_net] network backend attached (wfc_enabled=%d, "
                "nameserver_override=%s, slirp_subnet=10.64.%u.0/24)\n",
                g_network_config.wfc_enabled ? 1 : 0,
                nameserver_override ? "yes" : "no (upstream default)",
                static_cast<unsigned>(
                    g_network_config.slirp_virtual_network_instance & 0xFFu));
        }
    } else {
        melonDS::Platform::Log(melonDS::Platform::Info,
            "[wifi_net] network disabled (--network off): Wi-Fi device is "
            "live but no host networking backend is attached\n");
    }

    g_bridge->wifi = std::make_unique<melonDS::Wifi>(g_bridge->nds);

    // Start the host networking worker thread last, once live_driver and
    // wifi are both fully constructed -- std::thread's own construction
    // establishes a happens-before edge, so the new thread is guaranteed
    // to observe every write above. Skipped entirely when no backend was
    // attached above, AND skipped for the replay backend (Wiimmfi M8):
    // replay never touches a host socket or adapter, so there is nothing
    // for a background thread to poll -- see net_replay.h's class comment.
    if (g_bridge->live_driver) {
        g_bridge->worker_thread = melonDS::Platform::Thread_Create(
            [state = g_bridge.get()] { WifiWorkerThreadMain(state); });
        g_bridge->network_state.worker_active =
            g_bridge->worker_thread != nullptr;
    }

    g_savestate_network_guard.SetBackendState(
        g_network_config.enabled,
        g_bridge->live_driver != nullptr || g_bridge->replay_driver != nullptr);
    g_savestate_network_guard.FinishAttach();
    return g_bridge->wifi.get();
}

bool nds_wifi_network_state(NdsWifiNetworkState* out) {
    if (!out || !g_bridge) return false;
    *out = g_bridge->network_state;
    out->live_backend_active = g_bridge->live_driver != nullptr;
    out->replay_backend_active = g_bridge->replay_driver != nullptr;
    out->worker_active = g_bridge->worker_thread != nullptr;
    return true;
}

bool nds_wifi_replay_status(NdsNetReplayStatus* out) {
    if (!out || !g_bridge || !g_bridge->replay_driver) return false;
    melonDS::NetReplay* r = g_bridge->replay_driver;
    out->active = true;
    out->mismatch = r->HasMismatch();
    out->tx_matched = r->TxMatchedCount();
    out->tx_total = r->TxTotalCount();
    out->rx_delivered = r->RxDeliveredCount();
    out->rx_total = r->RxTotalCount();
    if (out->mismatch) {
        const melonDS::NdsNetReplayMismatch& m = r->Mismatch();
        out->mismatch_tx_frame_index = m.tx_frame_index;
        out->mismatch_guest_cycle = m.guest_cycle;
        out->mismatch_arm9_pc = m.arm9_pc;
        out->mismatch_arm7_pc = m.arm7_pc;
        out->mismatch_reason = m.reason;
    }
    return true;
}

void nds_wifi_configure_network(const NdsWifiNetworkConfig& config) {
    g_network_config = config;
}

// Guest bus write, declared in recompiler/armv4t/runtime_arm.h (defined in
// bus.cpp); declared locally so this bridge file does not need the whole
// recompiler runtime header for one call.
extern "C" void bus_write_u32_slow(uint32_t addr, uint32_t val);

void nds_wifi_on_client_associated() {
    const uint32_t addr = g_network_config.wfc_clear_crt_errno_addr;
    if (!addr) return;
    // See NdsWifiNetworkConfig::wfc_clear_crt_errno_addr (wifi_net.h) for
    // the full rationale: the DWC connection-test thread reads a stale
    // CRT errno left at ERANGE by an earlier overflowing strtol and fails
    // every reconnect with in-game error 52200 (beads-lqa.8). Association
    // time is strictly before any of that session's parses, so clearing
    // here restores the boot-fresh state the SDK code assumes.
    uint32_t prev = 0;
    for (int i = 0; i < 4; ++i)
        prev |= static_cast<uint32_t>(bus_debug_read8(9, addr + i)) << (i * 8);
    if (prev == 0) return;
    bus_write_u32_slow(addr, 0);
    melonDS::Platform::Log(melonDS::Platform::Info,
        "[wifi_net] cleared guest CRT errno at %08X on association "
        "(was %u; stale-ERANGE 52200 workaround, beads-lqa.8)\n",
        addr, prev);
}

void nds_wifi_on_client_state_changed(uint32_t status) {
    g_savestate_network_guard.SetAssociationStatus(status);
}

void nds_wifi_on_local_mp_disconnected() {
    g_savestate_network_guard.ClearLocalMpPeer();
}

bool nds_wifi_savestate_allowed(std::string* error) {
    return g_savestate_network_guard.AllowSavestate(error);
}

NdsSavestateNetworkEligibility nds_wifi_savestate_eligibility() {
    return g_savestate_network_guard.Evaluate();
}

bool nds_wifi_inhibit_power_down() {
    return g_bridge && g_bridge->local_mp.InhibitPowerDown();
}

bool nds_wifi_local_mp_radio_on() { return g_local_mp_radio_on.load(); }

void nds_netplay_set_host_decoder(NdsNetplayHostDecoder decoder) {
    g_netplay_host_decoder.store(decoder, std::memory_order_release);
}

bool nds_netplay_host_info(NdsNetplayHostInfo* out) {
    return g_bridge && g_bridge->local_mp.HostInfo(out);
}

void nds_netplay_set_title_message_source(NdsNetplayTitleMessageSource source) {
    g_netplay_title_source.store(source, std::memory_order_release);
}

bool nds_netplay_title_message(std::vector<uint8_t>* out) {
    return g_bridge && g_bridge->local_mp.TitleMessage(out);
}

void nds_wifi_frame_tick() {
    if (g_bridge) g_bridge->local_mp.FrameTick();
}

bool nds_wifi_local_mp_trace_enabled() {
    return g_bridge && g_bridge->local_mp.TraceEnabled();
}

uint16_t nds_wifi_local_mp_take_ack_only() {
    return g_bridge ? g_bridge->local_mp.TakeLateAckOnly() : 0;
}

bool nds_wifi_local_mp_own_beacon(std::vector<uint8_t>* out) {
    return g_bridge && g_bridge->local_mp.OwnBeacon(out);
}

void nds_wifi_local_mp_set_replay_beacons(
    std::vector<std::vector<uint8_t>> frames) {
    if (g_bridge) g_bridge->local_mp.SetReplayBeacons(std::move(frames));
}

bool nds_wifi_local_mp_take_join_request(uint8_t bssid[6]) {
    return g_bridge && g_bridge->local_mp.TakeJoinRequest(bssid);
}

void nds_wifi_local_mp_note_rx_channel(int channel) {
    if (g_bridge) g_bridge->local_mp.NoteRxChannel(channel);
}

bool nds_wifi_local_mp_stats(NdsLocalMpStats* out) {
    if (!g_bridge) return false;
    g_bridge->local_mp.SnapshotStats(out);
    return true;
}

void nds_wifi3d_detach() {
    if (!g_bridge) return;
    g_savestate_network_guard.BeginDetach();
    if (g_bridge->net_instance_registered)
        g_bridge->net.UnregisterInstance(kNetInstance);
    // ~WifiBridgeState() stops and joins the worker thread (StopWorker())
    // before net/wifi -- and therefore the Net_Slirp driver and its
    // libslirp Ctx -- are destroyed. See the design comment above.
    g_bridge.reset();
    g_savestate_network_guard.FinishDetach();
}

// ── bus-facing implementation of wifi.h (retired wifi.cpp's role) ──────

namespace {

constexpr uint32_t kWifiBase = 0x04800000u;
constexpr uint32_t kWifiEnd  = 0x04810000u;

// Wi-Fi is ARM7-only hardware (nds_wifi_address below gates cpu==7), so
// every path that reaches the vendored Wifi object through a bus access is
// driven by the live ARM7 timeline. Mirrors the retired wifi.cpp's
// active_system_timestamp(): g_runtime_cycles is the CURRENTLY LOADED
// CPU's live, mid-slice cycle counter (scheduler.cpp's run_slice), already
// in system(1x)/ARM7-clock units when that CPU is ARM7, or in the 2x/ARM9
// domain (needing >>1) when it is ARM9 -- defensive only, since the
// cpu==7 gate above every call site here means the ARM9 branch should
// never actually execute in practice.
uint64_t wifi_current_system_timestamp() {
    return g_nds_active == NDS_ARM9 ? (g_runtime_cycles >> g_nds_arm9_clock_shift)
                                      : g_runtime_cycles;
}

// Register-access ring hooks live here, in the bridge, rather than as a
// vendored patch to Wifi::Read/Write: nds_wifi_read/write (below) are
// ALREADY the single funnel every bus-level Wi-Fi access passes through
// (bus.cpp calls nothing else), so wrapping the call here captures every
// access uniformly, with the real before/after register value, without
// touching vendored source at all. Direction convention: 0 = guest->host
// (the guest is driving/writing the device, analogous to TX/egress), 1 =
// host->guest (the guest is observing/reading the device, analogous to
// RX/ingress) -- see the comment on NdsNetTraceEntry::direction.
uint16_t wifi_reg_read16(melonDS::Wifi* wifi, uint32_t addr) {
    g_bridge->nds.CurrentSystemTimestamp = wifi_current_system_timestamp();
    const uint16_t value = wifi->Read(addr);
    net_ring_push(NDS_NET_EVENT_WIFI_REG_READ, /*direction=*/1,
                  static_cast<uint16_t>(addr & 0xFFFFu), value,
                  nullptr, nullptr, 0, 0, 0, 0, 0, 0);
    return value;
}

void wifi_reg_write16(melonDS::Wifi* wifi, uint32_t addr, uint16_t value) {
    g_bridge->nds.CurrentSystemTimestamp = wifi_current_system_timestamp();
    net_ring_push(NDS_NET_EVENT_WIFI_REG_WRITE, /*direction=*/0,
                  static_cast<uint16_t>(addr & 0xFFFFu), value,
                  nullptr, nullptr, 0, 0, 0, 0, 0, 0);
    wifi->Write(addr, value);
}

}  // namespace

bool nds_wifi_address(int cpu, uint32_t addr) {
    return cpu == 7 && addr >= kWifiBase && addr < kWifiEnd;
}

void nds_wifi_reset() {
    g_savestate_network_guard.ResetGuestWifi();
    melonDS::Wifi* wifi = nds_wifi3d_attach();
    if (wifi) wifi->Reset();
}

void nds_wifi_load_firmware(const uint8_t* data, uint32_t size) {
    // Boot order (main.cpp:681-682): nds_io_reset() -- which calls
    // nds_wifi_reset() above -- runs BEFORE nds_io_load_firmware()
    // populates the firmware buffer. Real melonDS's Wifi::Reset() reads RF
    // chip type and the per-channel RF calibration table straight out of
    // an ALREADY-loaded firmware image (NDS.SPI.GetFirmware(),
    // Wifi.cpp:147-186); our first Reset() above therefore ran against an
    // empty view (SPI.h's defensive all-zero/DS-default fallback, not a
    // crash, but not the real calibration data either). Rebind the SPI
    // firmware view to the fresh buffer here and re-Reset() so the
    // guest-visible state once firmware/BIOS code starts executing
    // reflects the real firmware image. This is safe: nothing has touched
    // a Wi-Fi register yet at this point in boot (the BIOS/firmware
    // haven't started running), so a second full Reset() is not
    // observable as a guest-visible glitch -- it is strictly more correct
    // than the single early Reset() alone.
    melonDS::Wifi* wifi = nds_wifi3d_attach();
    if (!g_bridge) return;
    g_bridge->nds.SPI.SetFirmwareSource(data, size);
    if (wifi) wifi->Reset();
}

void nds_wifi_rebind_firmware(const uint8_t* data, uint32_t size) {
    if (!g_bridge) return;
    g_bridge->nds.SPI.SetFirmwareSource(data, size);
}

void nds_wifi_set_power_control(bool enabled, uint64_t timestamp) {
    melonDS::Wifi* wifi = nds_wifi3d_attach();
    if (!wifi || !g_bridge) return;
    g_bridge->nds.CurrentSystemTimestamp = timestamp;
    // Wifi::SetPowerCnt(u32 val) reads the raw POWCNT2 bit (val & (1<<1));
    // io.cpp's caller has already reduced the register to that one bit
    // (nds_wifi_set_power_control's `enabled` parameter), so synthesize a
    // value carrying just that bit rather than changing this function's
    // long-lived signature.
    wifi->SetPowerCnt(enabled ? 0x0002u : 0u);
}

uint64_t nds_wifi_next_event_time() {
    if (!g_bridge) return UINT64_MAX;
    return g_bridge->nds.HasPendingEvent() ? g_bridge->nds.PendingEventTime()
                                            : UINT64_MAX;
}

void nds_wifi_run_events(uint64_t timestamp) {
    if (!g_bridge || !g_bridge->wifi) return;
    // Past the null-bridge early-out, so an offline session pays nothing.
    // While powered on the Wi-Fi US timer schedules a deadline every 8 us,
    // which both does work here and fragments the 64-cycle rounds -- the two
    // costs were previously indistinguishable inside one devices_ns bucket.
    NdsEmuScope emu_region(NDS_EMU_WIFI);
    g_bridge->nds.CurrentSystemTimestamp = timestamp;
    // Drains every event due at or before this guest-cycle rendezvous,
    // exactly mirroring the retired wifi.cpp's
    // `while (g_power_on && g_timer_deadline <= timestamp)` loop: Wifi's
    // own USTimer reschedules itself periodically (Wifi.cpp:1934,
    // ScheduleTimer(false)) every call, and UpdatePowerOn's CancelEvent
    // naturally empties HasPendingEvent() when the device powers off, so
    // no separate "is it powered on" gate is needed here -- the schedule
    // state already encodes it.
    while (g_bridge->nds.HasPendingEvent() &&
           g_bridge->nds.PendingEventTime() <= timestamp) {
        g_bridge->nds.RunPendingEvent();
    }
}

uint16_t nds_wifi_debug_if() {
    // W_IF (0x010) has no read-side special case in Wifi::Read -- it falls
    // straight through to the generic `return IOPORT(addr&0xFFF);` at the
    // end, so calling Read() directly here is side-effect-free. This is a
    // diagnostic accessor for the IRQ trace ring (io.cpp's
    // nds_note_irq_accept), not a bus transaction, so it intentionally
    // bypasses nds_wifi_read's ARM7/POWCNT2 gating and does not push a
    // net_ring event -- logging it there would conflate driver-visible
    // register traffic with an internal trace-annotation read.
    if (!g_bridge || !g_bridge->wifi) return 0u;
    return g_bridge->wifi->Read(melonDS::Wifi::W_IF);
}

uint16_t nds_wifi_debug_ie() {
    if (!g_bridge || !g_bridge->wifi) return 0u;
    return g_bridge->wifi->Read(melonDS::Wifi::W_IE);
}

uint32_t nds_wifi_read(uint32_t addr, uint32_t width, bool powered) {
    // Bus-level semantics preserved exactly as documented in wifi.h and
    // implemented by the retired wifi.cpp: the ARM7-only aperture and the
    // POWCNT2 gate are enforced HERE, not inside the vendored
    // Wifi::Read/Write -- melonDS's own NDS.cpp enforces them at its
    // ARM7Read8/16/32 call sites (case 0x04800000), not inside the Wifi
    // class itself, so the bridge must keep doing exactly that.
    if (!powered || addr < kWifiBase || addr >= kWifiEnd) return 0u;
    melonDS::Wifi* wifi = nds_wifi3d_attach();
    if (!wifi) return 0u;
    if (width == 1u) {
        // The device is 16-bit; a byte read selects a byte out of the
        // aligned halfword the device actually returns.
        const uint16_t value = wifi_reg_read16(wifi, addr & ~1u);
        return (value >> ((addr & 1u) * 8u)) & 0xFFu;
    }
    if (width == 2u) return wifi_reg_read16(wifi, addr);
    if (width == 4u)
        // 32-bit accesses split into two halfwords, low word first.
        return static_cast<uint32_t>(wifi_reg_read16(wifi, addr)) |
               (static_cast<uint32_t>(wifi_reg_read16(wifi, addr + 2u)) << 16u);
    return 0u;
}

void nds_wifi_write(uint32_t addr, uint32_t value, uint32_t width, bool powered) {
    if (!powered || addr < kWifiBase || addr >= kWifiEnd) return;
    melonDS::Wifi* wifi = nds_wifi3d_attach();
    if (!wifi) return;
    if (width == 2u) {
        wifi_reg_write16(wifi, addr, static_cast<uint16_t>(value));
    } else if (width == 4u) {
        wifi_reg_write16(wifi, addr, static_cast<uint16_t>(value));
        wifi_reg_write16(wifi, addr + 2u, static_cast<uint16_t>(value >> 16u));
    }
    // ARM7 byte writes do not route to Wifi::Write in melonDS/NDS.cpp.
}
