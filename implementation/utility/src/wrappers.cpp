// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#if defined(__linux__)

#include <boost/stacktrace.hpp>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <arpa/inet.h>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "internal.hpp"

#include "logger_ext.hpp" // for VSOMEIP_FATAL

void react(int fd, const char* func, int _errno);

constexpr uint16_t MIN_PORT = 30490;
constexpr uint16_t MAX_PORT = 34998;
constexpr size_t MAX_LOGGED_PAYLOAD_BYTES = 64;

void check_source_port(int _fd, const void* _buf, ssize_t _len, const struct sockaddr* _src_addr, const socklen_t* _addrlen) {
    if (!_src_addr || !_addrlen) {
        return;
    }

    uint16_t its_port;
    char its_address[INET_ADDRSTRLEN] = {};
    if (_src_addr->sa_family == AF_INET && *_addrlen >= sizeof(sockaddr_in)) {
        const auto* its_v4 = reinterpret_cast<const sockaddr_in*>(_src_addr);
        its_port = ntohs(its_v4->sin_port);
        inet_ntop(AF_INET, &its_v4->sin_addr, its_address, sizeof(its_address));
    } else {
        return;
    }

    if (its_port >= MIN_PORT && its_port <= MAX_PORT) {
        return;
    }

    // logging must not clobber the errno seen by the caller
    const int its_errno = errno;
    std::stringstream its_payload;
    if (_buf) {
        const auto* its_bytes = static_cast<const uint8_t*>(_buf);
        const size_t its_logged = std::min(static_cast<size_t>(_len), MAX_LOGGED_PAYLOAD_BYTES);
        its_payload << std::hex << std::setfill('0');
        for (size_t i = 0; i < its_logged; ++i) {
            its_payload << std::setw(2) << static_cast<int>(its_bytes[i]) << ' ';
        }
    }
    VSOMEIP_ERROR << "recvfrom(" << _fd << "): source port " << its_port << " of " << its_address
                  << " is outside the configured remote port ranges, payload (" << std::dec << _len << " bytes"
                  << (static_cast<size_t>(_len) > MAX_LOGGED_PAYLOAD_BYTES ? ", truncated" : "") << "): " << its_payload.str();
    errno = its_errno;
}

/*
 * These definitions MUST remain in the global namespace.
 */
extern "C" {
/*
 * The real socket(2), renamed by GCC.
 */
int __real_socket(int domain, int type, int protocol) noexcept;

/*
 * Overrides socket(2) to set SOCK_CLOEXEC by default.
 */
int __wrap_socket(int domain, int type, int protocol) noexcept {
    return __real_socket(domain, type | SOCK_CLOEXEC, protocol);
}

/*
 * Overrides accept(2) to set SOCK_CLOEXEC by default.
 */
int __wrap_accept(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    return accept4(sockfd, addr, addrlen, SOCK_CLOEXEC);
}

/*
 * The real open(2), renamed by GCC.
 */
int __real_open(const char* pathname, int flags, mode_t mode);

/*
 * Overrides open(2) to set O_CLOEXEC by default.
 */
int __wrap_open(const char* pathname, int flags, mode_t mode) {
    return __real_open(pathname, flags | O_CLOEXEC, mode);
}

/*
 * The real close(2), renamed by GCC.
 */
int __real_close(int fd);

/*
 * Overrides close(2) to react on EBADF
 */
int __wrap_close(int fd) {
    int ret = __real_close(fd);
    if (ret == -1 && errno == EBADF) {
        react(fd, "close", errno);
    }

    return ret;
}

/*
 * The real recvfrom(2), renamed by GCC.
 */
ssize_t __real_recvfrom(int sockfd, void* buf, size_t len, int flags, struct sockaddr* src_addr, socklen_t* addrlen);

/*
 * Overrides recvfrom(2) to react on EBADF
 */
ssize_t __wrap_recvfrom(int sockfd, void* buf, size_t len, int flags, struct sockaddr* src_addr, socklen_t* addrlen) {
    // unexpectedly TCP on android uses recvfrom with a null source address.
    sockaddr_storage its_address{};
    auto its_sockaddr = src_addr ? reinterpret_cast<struct sockaddr*>(&its_address) : src_addr;
    auto its_addrcapacity = addrlen ? *addrlen : 0;

    ssize_t ret = __real_recvfrom(sockfd, buf, len, flags, its_sockaddr, addrlen);
    if (ret == -1 && errno == EBADF) {
        react(sockfd, "recvfrom", errno);
    } else if (ret >= 0 && src_addr) {
        auto writablecapacity = std::min(addrlen ? *addrlen : 0, its_addrcapacity);
        check_source_port(sockfd, buf, ret, its_sockaddr, reinterpret_cast<socklen_t*>(&writablecapacity));
        std::memcpy(src_addr, its_sockaddr, writablecapacity);
    }

    return ret;
}

/*
 * The real recvmsg(2), renamed by GCC.
 */
ssize_t __real_recvmsg(int sockfd, struct msghdr* msg, int flags);

/*
 * Overrides recvmsg(2) to react on EBADF
 */
ssize_t __wrap_recvmsg(int sockfd, struct msghdr* msg, int flags) {
    ssize_t ret = __real_recvmsg(sockfd, msg, flags);
    if (ret == -1 && errno == EBADF) {
        react(sockfd, "recvmsg", errno);
    }

    return ret;
}

/*
 * The real sendto(2), renamed by GCC.
 */
ssize_t __real_sendto(int sockfd, const void* buf, size_t len, int flags, const struct sockaddr* dest_addr, socklen_t addrlen);

/*
 * Overrides sendto(2) to react on EBADF
 */
ssize_t __wrap_sendto(int sockfd, const void* buf, size_t len, int flags, const struct sockaddr* dest_addr, socklen_t addrlen) {
    ssize_t ret = __real_sendto(sockfd, buf, len, flags, dest_addr, addrlen);
    if (ret == -1 && errno == EBADF) {
        react(sockfd, "sendto", errno);
    }

    return ret;
}

/*
 * The real sendmsg(2), renamed by GCC.
 */
ssize_t __real_sendmsg(int sockfd, const struct msghdr* msg, int flags);

/*
 * Overrides sendmsg(2) to react on EBADF
 */
ssize_t __wrap_sendmsg(int sockfd, const struct msghdr* msg, int flags) {
    ssize_t ret = __real_sendmsg(sockfd, msg, flags);
    if (ret == -1 && errno == EBADF) {
        react(sockfd, "sendmsg", errno);
    }

    return ret;
}

/*
 * The real epoll_wait(2), renamed by GCC.
 */
int __real_epoll_wait(int epfd, struct epoll_event* events, int maxevents, int timeout);

/*
 * Overrides epoll_wait(2) to react on EBADF and EINVAL
 */
int __wrap_epoll_wait(int epfd, struct epoll_event* events, int maxevents, int timeout) {
    int ret = __real_epoll_wait(epfd, events, maxevents, timeout);
    if (ret == -1 && (errno == EBADF || errno == EINVAL)) {
        react(epfd, "epoll_wait", errno);
    }

    return ret;
}

/*
 * The real epoll_pwait(2), renamed by GCC.
 */
int __real_epoll_pwait(int epfd, struct epoll_event* events, int maxevents, int timeout, const sigset_t* sigmask);

/*
 * Overrides epoll_pwait(2) to react on EBADF and EINVAL
 */
int __wrap_epoll_pwait(int epfd, struct epoll_event* events, int maxevents, int timeout, const sigset_t* sigmask) {
    int ret = __real_epoll_pwait(epfd, events, maxevents, timeout, sigmask);
    if (ret == -1 && (errno == EBADF || errno == EINVAL)) {
        react(epfd, "epoll_pwait", errno);
    }

    return ret;
}

} /* extern "C" */

void react(int fd, const char* func, int _errno) {
    // if this happens, there is a serious logical issue somewhere:
    // 1) application accidentally close'd a descriptor that belongs to libvsomeip
    // 2) libvsomeip itself double close'd a descriptor

    const int e = (_errno != 0) ? _errno : errno;

    char errno_buf[32];
    const char* errno_str;
    // EBADF and EINVAL are handled differently in order to keep compatibility.
    // Previous versions had a "EBADF" and `strerrorname_np` is GNU/Linux only.
    if (errno == EBADF) {
        errno_str = "EBADF";
    } else if (errno == EINVAL) {
        errno_str = "EINVAL";
    } else {
        snprintf(errno_buf, sizeof(errno_buf), "%d", e);
        errno_str = errno_buf;
    }

    std::string msg = std::string(func) + "(" + std::to_string(fd) + ") failed with errno " + std::string(errno_str) + ", descriptor leak!";

    VSOMEIP_FATAL << msg;
    std::cerr << "[libvsomeip] " << msg << "\n";

    const auto st = boost::stacktrace::stacktrace();
    for (const auto& frame : st) {
        VSOMEIP_FATAL << frame;
        std::cerr << frame;
    }

    VSOMEIP_TERMINATE(msg.c_str());
}

#endif
