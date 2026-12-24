#pragma once

#include "httplib.h"

#ifdef __linux__
#    include <netinet/in.h>
#    include <random>
#    include <sys/socket.h>
#    include <unistd.h>
#endif

namespace nebula::platform {

/**
 * Binds `server` to a free port on 127.0.0.1 and returns it, or -1.
 *
 * Under WSL, Windows reaches the port through a relay that listens on the same
 * number. Windows reserves blocks of ports for itself (Hyper-V, containers) at
 * 49152 and up, and the relay cannot open those: a runtime there never answers
 * the app. The system's own choice can fall in one, so ports below are tried first.
 */
inline int bind_loopback_port(httplib::Server& server) {
#ifdef __linux__
    std::random_device random;
    std::uniform_int_distribution<int> ports(20000, 32767);
    for (int attempt = 0; attempt < 20; ++attempt) {
        const int port = ports(random);
        // Tried on a plain socket: httplib shares a port already in use
        // (SO_REUSEPORT), and a server whose bind failed cannot try again.
        const int probe = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (probe < 0)
            break;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const bool free = ::bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
        ::close(probe);
        if (free)
            return server.bind_to_port("127.0.0.1", port) ? port : -1;
    }
#endif
    return server.bind_to_any_port("127.0.0.1");
}

} // namespace nebula::platform
