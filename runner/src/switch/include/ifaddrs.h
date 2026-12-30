// ifaddrs.h -- minimal <ifaddrs.h> for the Switch build.
//
// devkitPro newlib has no getifaddrs(). LAN discovery (src/net/mp_link.cpp)
// and the online lobbies' link (libjuice) use it: runtime_stubs.c has one that
// lists the console's IPv4 connection.
#pragma once

#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ifaddrs {
    struct ifaddrs* ifa_next;
    char* ifa_name;
    unsigned int ifa_flags;
    struct sockaddr* ifa_addr;
    struct sockaddr* ifa_netmask;
};

int getifaddrs(struct ifaddrs** ifap);
void freeifaddrs(struct ifaddrs* ifa);

#ifdef __cplusplus
}
#endif
