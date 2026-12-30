// online_shims.c -- what the online lobbies' libraries miss on the Switch.
//
// GPL-3.0-or-later; see ../../THIRD_PARTY_ATTRIBUTION.md.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// libjuice's pipe() and poll() (CMakeLists.txt renames its calls). It wakes its
// own poll() through a pipe, which Horizon does not have: a pair of UDP sockets
// on the loopback interface stands in for one. pipe() itself keeps failing, as
// the log capture expects.
int nds_switch_pipe(int fds[2]) {
    const int reader = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const int writer = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in address;
    socklen_t size = sizeof(address);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (reader < 0 || writer < 0 ||
        bind(reader, (struct sockaddr*)&address, sizeof(address)) != 0 ||
        getsockname(reader, (struct sockaddr*)&address, &size) != 0 ||
        connect(writer, (struct sockaddr*)&address, size) != 0) {
        if (reader >= 0) close(reader);
        if (writer >= 0) close(writer);
        return -1;
    }
    fds[0] = reader;
    fds[1] = writer;
    return 0;
}

// Never long: a wake-up that gets lost costs 20 ms, not libjuice's minute. It
// takes an early return for a timeout and works out the next one again.
int nds_switch_poll(struct pollfd* fds, nfds_t count, int timeout_ms) {
    if (timeout_ms < 0 || timeout_ms > 20) timeout_ms = 20;
    return poll(fds, count, timeout_ms);
}

// In place of recomp-net's (src/auth/rnet_open_url.c), which starts a program.
int rnet_open_url(const char* url) {
    fprintf(stderr, "rnet_account: no browser on this console for %s\n",
            url ? url : "");
    return 0;
}
