// sys/utsname.h -- minimal <sys/utsname.h> for the Switch build.
//
// devkitPro newlib has no uname(); diagnostics only (src/host_info.cpp) uses
// it to label a report. Report the Horizon kernel name.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

int uname(struct utsname* name);

#ifdef __cplusplus
}
#endif
