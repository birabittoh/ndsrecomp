// sys/uio.h -- minimal <sys/uio.h> for the Switch build.
//
// devkitPro's newlib/libnx provide struct iovec in <sys/_iovec.h> but no
// <sys/uio.h>, which the vendored libslirp includes for the type alone (it
// does not call readv/writev). Forward to the real definition.
#pragma once

#include <sys/_iovec.h>
