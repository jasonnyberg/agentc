// This file is part of AgentC. SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/root1_channel.h"
#include "core/root1_resource_broker.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <iostream>

using namespace agentc::root1;

// Only the socket survives exec. Each batch is already queued when the
// parent sends its command, so one eventfd read must wake the whole batch.
int main(int argc, char** argv) try {
    if (argc != 2) return 1;
    const int socket = std::stoi(argv[1]);
    pollfd command{socket, POLLIN, 0};
    if (poll(&command, 1, 5000) != 1) return 2;
    std::vector<int> fds;
    const auto id = std::stoull(receivePacket(socket, fds));
    if (fds.size() != 2) return 2;
    for (int fd : fds) {
        if (fcntl(fd, F_GETFD) != FD_CLOEXEC) return 3;
    }
    auto slab = CoordinationSlab::createFromFd(fds[0], false);
    close(fds[0]);
    const int bell = fds[1];
    auto* slot = slab->findParticipantSlot(id);
    if (!slot) return 4;

    for (int batch = 0; batch < 2; ++batch) {
        if (batch) {
            std::vector<int> extra;
            if (poll(&command, 1, 5000) != 1 || receivePacket(socket, extra) != "next" || !extra.empty()) return 5;
        }
        pollfd doorbell{bell, POLLIN, 0};
        eventfd_t wakes = 0;
        if (poll(&doorbell, 1, 1000) != 1 || eventfd_read(bell, &wakes) != 0) return 6;
        std::string response = std::to_string(wakes);
        MailboxDescriptor descriptor;
        while (slot->mailbox.tryPop(descriptor)) {
            if (descriptor.eventKind != MailboxEventKind::Message ||
                descriptor.payloadKind != MailboxPayloadKind::InlineBytes) return 7;
            response += ":" + std::to_string(descriptor.correlationId) + ":";
            response.append(inlinePayload(descriptor));
        }
        sendPacket(socket, response);
    }
    // The final batch is a saturated recovery handoff. No broker object,
    // pointer or resource state crosses exec; return the actual token read.
    std::vector<int> extra;
    if (poll(&command, 1, 5000) != 1 || receivePacket(socket, extra) != "grant" || !extra.empty()) return 9;
    pollfd doorbell{bell, POLLIN, 0};
    eventfd_t wakes = 0;
    if (poll(&doorbell, 1, 1000) != 1 || eventfd_read(bell, &wakes) != 0) return 10;
    MailboxDescriptor d;
    for (size_t i = 0; i < kMailboxRingCapacity - 2; ++i) {
        if (!slot->mailbox.tryPop(d) || d.eventKind != MailboxEventKind::Message || d.sequence != i) return 11;
    }
    const ResourceKey key{1, 2, 3, 4, 5, 6};
    if (!slot->mailbox.tryPop(d) || d.eventKind != MailboxEventKind::OwnerDied || !(d.resource == key)) return 12;
    const auto owner = d.correlationId;
    const auto sequence = d.sequence;
    if (!slot->mailbox.tryPop(d) || d.eventKind != MailboxEventKind::OwnershipGranted || !(d.resource == key) ||
        !d.grantToken || d.sequence != sequence || !slot->mailbox.empty()) return 13;
    sendPacket(socket, std::to_string(owner) + ":" + std::to_string(d.grantToken));
    close(bell);
    close(socket);
    return 0;
} catch (const std::exception& error) {
    std::cerr << "root1_inbox_child: " << error.what() << '\n';
    return 8;
}
