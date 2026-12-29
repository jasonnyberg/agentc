// This file is part of AgentC. SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <sys/socket.h>
#include <unistd.h>

namespace agentc::root1 {

namespace channel_detail {
constexpr size_t kMaxBytes = 64 * 1024;
constexpr size_t kMaxFds = 2;
constexpr size_t kControlBytes = CMSG_SPACE(kMaxFds * sizeof(int));

inline void checkSocket(int socket) {
    int type = 0;
    socklen_t len = sizeof(type);
    if (getsockopt(socket, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_SEQPACKET) {
        throw std::runtime_error("Root1 channel requires SOCK_SEQPACKET");
    }
}
} // namespace channel_detail

// One nonblocking operation per record. The sender retains its descriptors.
inline void sendPacket(int socket, std::string_view payload, const std::vector<int>& fds = {}) {
    if (payload.empty() || payload.size() > channel_detail::kMaxBytes ||
        fds.size() > channel_detail::kMaxFds) {
        throw std::runtime_error("Root1 channel: invalid packet size or fd count");
    }
    channel_detail::checkSocket(socket);
    iovec io{const_cast<char*>(payload.data()), payload.size()};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) char control[channel_detail::kControlBytes]{};
    if (!fds.empty()) {
        const size_t bytes = fds.size() * sizeof(int);
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(bytes);
        cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(bytes);
        std::memcpy(CMSG_DATA(cmsg), fds.data(), bytes);
    }
    ssize_t sent;
    do {
        sent = sendmsg(socket, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    if (sent < 0) throw std::system_error(errno, std::generic_category(), "Root1 channel: sendmsg");
    if (static_cast<size_t>(sent) != payload.size()) throw std::runtime_error("Root1 channel: short send");
}

// Pass an empty vector; ownership of received rights transfers only on success.
inline std::string receivePacket(int socket, std::vector<int>& fds) {
    if (!fds.empty()) throw std::runtime_error("Root1 channel: fd output not empty");
    channel_detail::checkSocket(socket);
    // Allocate before recvmsg installs rights, including on truncated records.
    std::string payload(channel_detail::kMaxBytes, '\0');
    fds.reserve(channel_detail::kMaxFds);
    iovec io{payload.data(), payload.size()};
    alignas(cmsghdr) char control[channel_detail::kControlBytes]{};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    ssize_t size;
    do {
        size = recvmsg(socket, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    } while (size < 0 && errno == EINTR);
    if (size < 0) throw std::system_error(errno, std::generic_category(), "Root1 channel: recvmsg");

    bool invalid = (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0;
    for (auto* cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_len < CMSG_LEN(0)) {
            invalid = true;
            continue;
        }
        if (cmsg->cmsg_type != SCM_RIGHTS) {
            invalid = true;
#ifdef SCM_PIDFD
            // SO_PASSPIDFD also installs an fd; reject it but still close it.
            if (cmsg->cmsg_type != SCM_PIDFD) continue;
#else
            continue;
#endif
        }
        const size_t bytes = cmsg->cmsg_len - CMSG_LEN(0);
        if (!bytes || bytes % sizeof(int)) invalid = true;
        for (size_t i = 0; i < bytes / sizeof(int); ++i) {
            int fd;
            std::memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(fd));
            if (fds.size() == channel_detail::kMaxFds) {
                close(fd);
                invalid = true;
            } else {
                fds.push_back(fd);
            }
        }
    }
    if (size == 0 || invalid) {
        for (int fd : fds) close(fd);
        fds.clear();
        throw std::runtime_error(size == 0 ? "Root1 channel: EOF or empty packet" :
                                             "Root1 channel: malformed or truncated packet");
    }
    payload.resize(static_cast<size_t>(size));
    return payload;
}

} // namespace agentc::root1
