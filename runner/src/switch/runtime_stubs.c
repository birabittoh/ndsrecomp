// runtime_stubs.c -- newlib/libnx gaps the runner's vendored code expects.
//
// GPL-3.0-or-later; see ../../THIRD_PARTY_ATTRIBUTION.md.

#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>

unsigned int if_nametoindex(const char* ifname) {
    (void)ifname;
    return 0;
}

int getifaddrs(struct ifaddrs** ifap) {
    if (ifap) *ifap = 0;
    return -1;
}

void freeifaddrs(struct ifaddrs* ifa) { (void)ifa; }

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

#include <errno.h>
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
