// runtime_stubs.c -- newlib/libnx gaps the runner's vendored code expects.
//
// GPL-3.0-or-later; see ../../THIRD_PARTY_ATTRIBUTION.md.

#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

#include <switch.h>

unsigned int if_nametoindex(const char* ifname) {
    (void)ifname;
    return 0;
}

// The console's one connection, Wi-Fi or the dock's cable, from the network
// service.
struct one_interface {
    struct ifaddrs entry;  // first: freeifaddrs gets its address
    struct sockaddr_in address, netmask;
    char name[8];
};

int getifaddrs(struct ifaddrs** ifap) {
    u32 address = 0, netmask = 0, gateway, dns1, dns2;
    struct one_interface* found;
    Result rc;
    *ifap = 0;
    rc = nifmInitialize(NifmServiceType_User);
    if (R_SUCCEEDED(rc)) {
        rc = nifmGetCurrentIpConfigInfo(&address, &netmask, &gateway, &dns1,
                                        &dns2);
        nifmExit();
    }
    if (R_FAILED(rc) || !address) {
        errno = ENETDOWN;
        return -1;
    }
    found = calloc(1, sizeof(*found));
    if (!found) return -1;
    found->address.sin_family = found->netmask.sin_family = AF_INET;
    found->address.sin_addr.s_addr = address;  // both in network order
    found->netmask.sin_addr.s_addr = netmask;
    strcpy(found->name, "nx0");
    found->entry.ifa_name = found->name;
    found->entry.ifa_flags = IFF_UP | IFF_RUNNING | IFF_BROADCAST;
    found->entry.ifa_addr = (struct sockaddr*)&found->address;
    found->entry.ifa_netmask = (struct sockaddr*)&found->netmask;
    *ifap = &found->entry;
    return 0;
}

void freeifaddrs(struct ifaddrs* ifa) { free(ifa); }

int uname(struct utsname* name) {
    if (!name) return -1;
    memset(name, 0, sizeof(*name));
    snprintf(name->sysname, sizeof(name->sysname), "Horizon");
    snprintf(name->release, sizeof(name->release), "unknown");
    snprintf(name->version, sizeof(name->version), "Nintendo Switch");
    snprintf(name->machine, sizeof(name->machine), "aarch64");
    return 0;
}

// ── POSIX surface newlib does not implement on Horizon ────────────────────
// The runner only gets here on paths that are inert on Switch: log capture
// (no pipes), slirp's fork/exec child setup (never forked), and the host
// sysinfo probe. Refuse cleanly instead of failing the link.

#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

long sysconf(int name) {
#if defined(_SC_NPROCESSORS_ONLN)
    if (name == _SC_NPROCESSORS_ONLN) return 3;
#endif
#if defined(_SC_PHYS_PAGES)
    if (name == _SC_PHYS_PAGES) return 786432;
#endif
#if defined(_SC_PAGE_SIZE)
    if (name == _SC_PAGE_SIZE) return 4096;
#endif
    errno = ENOSYS;
    return -1;
}

int pipe(int fds[2]) {
    (void)fds;
    errno = ENOSYS;
    return -1;
}

pid_t setsid(void) {
    errno = ENOSYS;
    return (pid_t)-1;
}

int sigprocmask(int how, const sigset_t* set, sigset_t* oldset) {
    (void)how;
    (void)set;
    if (oldset) {
        sigemptyset(oldset);
    }
    return 0;
}
