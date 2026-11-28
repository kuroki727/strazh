#pragma once

#include "linux_support.h"

#include <sys/socket.h>
#include <cstdlib>

namespace strazh {

enum class PowerAction : char { none = 0, poweroff = 'P', reboot = 'R' };
inline constexpr char kPowerFdEnv[] = "STRAZH_POWER_FD";

inline PowerAction power_action(const std::string &verb) {
    if (verb == "shutdown" || verb == "poweroff")
        return PowerAction::poweroff;
    if (verb == "reboot")
        return PowerAction::reboot;
    return PowerAction::none;
}

inline Fd inherited_power_socket() {
    const char *value = std::getenv(kPowerFdEnv);
    if (!value)
        return {};
    char *end = nullptr;
    const long fd = std::strtol(value, &end, 10);
    unsetenv(kPowerFdEnv);
    if (fd < 3 || fd > INT_MAX || *end != '\0')
        return {};

    const int socket = static_cast<int>(fd);
    ucred peer{};
    socklen_t size = sizeof(peer);
    if (getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &peer, &size) < 0 || peer.pid != 1 ||
        peer.uid != 0)
        return {};
    Fd result(socket);
    if (fcntl(socket, F_SETFD, FD_CLOEXEC) < 0)
        throw std::runtime_error("cannot protect the PID 1 control descriptor");
    return result;
}

} // namespace strazh
