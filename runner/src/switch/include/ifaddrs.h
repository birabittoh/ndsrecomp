// ifaddrs.h -- minimal <ifaddrs.h> for the Switch build.
//
// devkitPro newlib has no getifaddrs(). src/net/mp_link.cpp only uses it to
// find IPv4 broadcast subnets for LAN discovery; returning "no interfaces"
// leaves discovery to explicit addresses instead of failing the build.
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
