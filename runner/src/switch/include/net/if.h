// net/if.h -- wrap libnx's <net/if.h> for the Switch build.
//
// libnx declares the if_* name helpers only in a commented-out block. libslirp
// uses if_nametoindex() while parsing resolv.conf; declare it here and provide
// a stub in runtime_stubs.c. The interface index is irrelevant on Switch (the
// resolver file does not exist), so 0 is correct.
#pragma once

#include_next <net/if.h>

#ifdef __cplusplus
extern "C" {
#endif

unsigned int if_nametoindex(const char* ifname);

#ifdef __cplusplus
}
#endif
