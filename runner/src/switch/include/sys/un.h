// sys/un.h -- minimal <sys/un.h> for the Switch build.
//
// libnx's <sys/socket.h> defines AF_UNIX but no sockaddr_un. libslirp includes
// the header unconditionally and only uses the type for its (unused on
// Switch) unix-socket transport.
#pragma once

#include <sys/socket.h>

#ifndef SUN_PATH_MAX
#define SUN_PATH_MAX 108
#endif

struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[SUN_PATH_MAX];
};
