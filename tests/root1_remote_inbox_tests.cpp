// This file is part of AgentC. SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/root1_resource_broker.h"
#include "core/root1_channel.h"
#include <gtest/gtest.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <filesystem>

namespace {
using namespace agentc::root1;

struct Fd {
    int fd = -1;
    ~Fd() { if (fd >= 0) close(fd); }
};

struct SocketPair {
    int ends[2];
    SocketPair() {
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends) != 0) {
            throw std::runtime_error("socketpair failed");
        }
    }
    ~SocketPair() { for (int fd : ends) if (fd >= 0) close(fd); }
};

size_t openFdCount() {
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                         std::filesystem::directory_iterator());
}

TEST(Root1ResourceBrokerTest, RemoteInboxSurvivesExecAndLocalPoll) {
    Fd file{memfd_create("root1-test", MFD_CLOEXEC)};
    ASSERT_GE(file.fd, 0);
    auto slab = CoordinationSlab::createFromFd(file.fd, true);
    Root1ResourceBroker broker;
    const auto id = broker.registerRemoteParticipant(*slab);
    const auto local = broker.registerParticipant();
    // Keep a different destination stalled at capacity throughout both batches.
    auto stalledSlab = CoordinationSlab::createAnonymousForTests();
    const auto stalled = broker.registerRemoteParticipant(*stalledSlab);
    for (size_t i = 0; i < kMailboxRingCapacity; ++i) {
        ASSERT_TRUE(broker.sendMailboxMessage(stalled, "pending"));
    }
    EXPECT_FALSE(broker.sendMailboxMessage(stalled, "overflow"));
    const int bell = broker.participantEventFd(id);
    ASSERT_GE(bell, 0);
    ASSERT_TRUE(broker.hasParticipant(id));
    ASSERT_NE(slab->findParticipantSlot(id), nullptr);
    SocketPair pair;
    const auto arg = std::to_string(pair.ends[1]);
    const pid_t pid = fork();
    if (pid == 0) {
        if (fcntl(pair.ends[1], F_SETFD, 0) == 0) {
            execl(ROOT1_INBOX_CHILD, ROOT1_INBOX_CHILD, arg.c_str(), nullptr);
        }
        _exit(127);
    }
    ASSERT_GT(pid, 0);
    close(pair.ends[1]);
    pair.ends[1] = -1;
    struct ReapOnFailure {
        pid_t child;
        ~ReapOnFailure() {
            if (child > 0) {
                kill(child, SIGKILL);
                while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
            }
        }
    } reap{pid};

    uint64_t correlation = 9000000000ULL;
    for (size_t count : {size_t{3}, kMailboxRingCapacity}) {
        std::string expected = std::to_string(count);
        MailboxDescriptor message;
        message.eventKind = MailboxEventKind::Message;
        for (size_t i = 0; i < count; ++i) {
            message.correlationId = ++correlation;
            std::string payload(kMailboxInlineBytes, static_cast<char>(i + 1));
            payload[1] = '\0';
            ASSERT_TRUE(setInlinePayload(message, payload));
            ASSERT_TRUE(broker.sendMailboxDescriptor(id, message));
            expected += ":" + std::to_string(correlation) + ":" + payload;
        }
        if (count == kMailboxRingCapacity) {
            EXPECT_FALSE(broker.sendMailboxDescriptor(id, message));
            EXPECT_FALSE(broker.sendMailboxMessage(id, "overflow"));
        }
        ASSERT_TRUE(broker.sendMailboxMessage(local, "local"));
        EXPECT_EQ(broker.pollReadyParticipants(100), std::vector<ParticipantId>{local});
        EXPECT_TRUE(broker.drainMailbox(id).empty());
        EXPECT_TRUE(broker.drainMailboxDescriptors(id).empty());
        if (count == 3) {
            sendPacket(pair.ends[0], std::to_string(id), {file.fd, bell});
        } else {
            sendPacket(pair.ends[0], "next");
        }
        pollfd reply{pair.ends[0], POLLIN, 0};
        ASSERT_EQ(poll(&reply, 1, 5000), 1);
        std::vector<int> received;
        EXPECT_EQ(receivePacket(pair.ends[0], received), expected);
        EXPECT_TRUE(received.empty());
        EXPECT_TRUE(slab->findParticipantSlot(id)->mailbox.empty());
    }
    // Trigger owner recovery before allowing the independent reader to
    // drain the full batch. Its grant is live until the child is detached.
    ResourceState state;
    const ResourceKey key{1, 2, 3, 4, 5, 6};
    ASSERT_TRUE(broker.tryAcquire(state, local));
    ASSERT_TRUE(broker.registerLease(key, state, local, 10));
    ASSERT_TRUE(broker.authorizeRemoteResource(id, key, state));
    ASSERT_EQ(broker.acquireOrQueue(key, state, id), AcquireStatus::Queued);
    for (size_t i = 0; i < kMailboxRingCapacity - 2; ++i) {
        ASSERT_TRUE(broker.sendMailboxMessage(id, "busy", i));
    }
    EXPECT_FALSE(broker.sendMailboxMessage(id, "overflow"));
    ASSERT_EQ(broker.recoverParticipantLeases(local), std::vector<ResourceKey>{key});
    EXPECT_TRUE(slab->findParticipantSlot(id)->mailbox.full());
    EXPECT_TRUE(broker.pollReadyParticipants(0).empty());
    sendPacket(pair.ends[0], "grant");
    pollfd reply{pair.ends[0], POLLIN, 0};
    ASSERT_EQ(poll(&reply, 1, 5000), 1);
    std::vector<int> received;
    const auto response = receivePacket(pair.ends[0], received);
    ASSERT_TRUE(received.empty());
    const auto prefix = std::to_string(local) + ":";
    ASSERT_EQ(response.substr(0, prefix.size()), prefix);
    const auto token = std::stoull(response.substr(prefix.size()));
    EXPECT_TRUE(broker.hasRemoteGrant(key, id, token));
    ASSERT_EQ(broker.acquireOrQueue(key, state, local), AcquireStatus::Queued);
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    reap.child = -1;
    EXPECT_EQ(status, 0);
    EXPECT_TRUE(stalledSlab->findParticipantSlot(stalled)->mailbox.full());
    broker.detachRemoteParticipant(stalled);
    broker.detachRemoteParticipant(id);
    EXPECT_EQ(slab->findParticipantSlot(id), nullptr);
    EXPECT_FALSE(broker.hasRemoteGrant(key, id, token));
    EXPECT_EQ(state.owner(), local);
    auto descriptors = broker.drainMailboxDescriptors(local);
    ASSERT_GE(descriptors.size(), 2u);
    EXPECT_EQ(descriptors[descriptors.size() - 2].correlationId, id);
    EXPECT_EQ(descriptors.back().eventKind, MailboxEventKind::OwnershipGranted);
    EXPECT_TRUE(broker.release(key, state, local));
}

TEST(Root1RemoteInboxTest, DetachReclaimsOnlyRemoteSlotsAndFds) {
    auto slab = CoordinationSlab::createAnonymousForTests();
    Root1ResourceBroker broker;
    const auto local = broker.registerParticipantOnSlab(*slab);
    broker.detachRemoteParticipant(local);
    EXPECT_TRUE(broker.hasParticipant(local));
    std::vector<ParticipantId> ids;
    const auto before = openFdCount();
    for (size_t i = 1; i < kCoordinationParticipantSlots; ++i) {
        ids.push_back(broker.registerRemoteParticipant(*slab));
    }
    EXPECT_THROW(broker.registerRemoteParticipant(*slab), std::runtime_error);
    const auto id = ids.back();
    auto* slot = slab->findParticipantSlot(id);
    ASSERT_NE(slot, nullptr);
    const auto generation = slot->generation.load();
    ASSERT_TRUE(broker.sendMailboxMessage(id, "undelivered"));
    EXPECT_TRUE(broker.drainMailbox(id).empty());
    EXPECT_EQ(slot->mailbox.approximateSize(), 1u);
    broker.detachRemoteParticipant(id);
    EXPECT_FALSE(broker.hasParticipant(id));
    EXPECT_EQ(broker.participantEventFd(id), -1);
    EXPECT_FALSE(broker.sendMailboxMessage(id, "stale"));
    ids.back() = broker.registerRemoteParticipant(*slab);
    broker.detachRemoteParticipant(id);
    EXPECT_NE(ids.back(), id);
    EXPECT_EQ(slab->findParticipantSlot(ids.back()), slot);
    EXPECT_GT(slot->generation.load(), generation);
    EXPECT_TRUE(slot->mailbox.empty());
    for (auto remote : ids) broker.detachRemoteParticipant(remote);
    EXPECT_EQ(openFdCount(), before);
}

TEST(Root1RemoteInboxTest, InboxAloneCannotOwnResourcesOrPublications) {
    auto slab = CoordinationSlab::createAnonymousForTests();
    Root1ResourceBroker broker;
    const auto id = broker.registerRemoteParticipant(*slab);
    ResourceState state;
    EXPECT_FALSE(broker.tryAcquire(state, id));
    EXPECT_EQ(broker.acquireOrQueue({}, state, id), AcquireStatus::InvalidParticipant);
    EXPECT_FALSE(broker.registerLease({}, state, id, 1));
    EXPECT_EQ(broker.leasePublicationLayer(id, 1), 0u);
    EXPECT_FALSE(broker.attachParticipantPid(id, getpid()));
    EXPECT_FALSE(broker.reconstructParticipantFromSlab(*slab, id));
    MailboxDescriptor invalid;
    invalid.eventKind = MailboxEventKind::OwnershipGranted;
    EXPECT_FALSE(broker.sendMailboxDescriptor(id, invalid));
    invalid.eventKind = MailboxEventKind::Message;
    invalid.payloadKind = MailboxPayloadKind::PublishedSlab;
    EXPECT_FALSE(broker.sendMailboxDescriptor(id, invalid));
    invalid.payloadKind = MailboxPayloadKind::InlineBytes;
    invalid.inlineSize = kMailboxInlineBytes + 1;
    EXPECT_FALSE(broker.sendMailboxDescriptor(id, invalid));
    EXPECT_FALSE(broker.sendMailboxMessage(id, std::string(kMailboxInlineBytes + 1, 'a')));
    EXPECT_TRUE(slab->findParticipantSlot(id)->mailbox.empty());
    broker.detachRemoteParticipant(id);
}

TEST(Root1RemoteInboxTest, SaturatedDoorbellIsSignalledButPermanentFailureThrowsAfterPush) {
    auto slab = CoordinationSlab::createAnonymousForTests();
    Root1ResourceBroker broker;
    const auto id = broker.registerRemoteParticipant(*slab);
    int bell = broker.participantEventFd(id);
    ASSERT_EQ(eventfd_write(bell, UINT64_MAX - 1), 0);
    MailboxDescriptor message;
    message.eventKind = MailboxEventKind::Message;
    EXPECT_TRUE(broker.sendMailboxDescriptor(id, message));
    // Replace the owned descriptor with a read-only fd to force EBADF on write.
    Fd readOnly{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    ASSERT_EQ(dup3(readOnly.fd, bell, O_CLOEXEC), bell);
    EXPECT_THROW(broker.sendMailboxDescriptor(id, message), std::runtime_error);
    EXPECT_EQ(slab->findParticipantSlot(id)->mailbox.approximateSize(), 2u);
    broker.detachRemoteParticipant(id);
}

TEST(Root1RemoteInboxTest, FailedGrantNotificationFencesRecipientUntilDetach) {
    auto slab = CoordinationSlab::createAnonymousForTests();
    Root1ResourceBroker broker;
    ResourceState state;
    const ResourceKey key{1, 2, 3, 4, 5, 6};
    const auto local = broker.registerParticipant();
    const auto remote = broker.registerRemoteParticipant(*slab);
    ASSERT_TRUE(broker.authorizeRemoteResource(remote, key, state));
    ASSERT_TRUE(broker.tryAcquire(state, local));
    ASSERT_EQ(broker.acquireOrQueue(key, state, remote), AcquireStatus::Queued);
    Fd readOnly{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    const int bell = broker.participantEventFd(remote);
    ASSERT_EQ(dup3(readOnly.fd, bell, O_CLOEXEC), bell);
    EXPECT_THROW(broker.release(key, state, local), std::runtime_error);
    EXPECT_FALSE(broker.release(key, state, local));
    auto& ring = slab->findParticipantSlot(remote)->mailbox;
    MailboxDescriptor grant;
    ASSERT_TRUE(ring.tryPop(grant));
    EXPECT_TRUE(ring.empty());
    EXPECT_EQ(grant.eventKind, MailboxEventKind::OwnershipGranted);
    EXPECT_FALSE(broker.hasParticipant(remote));
    EXPECT_FALSE(broker.hasRemoteGrant(key, remote, grant.grantToken));
    EXPECT_EQ(broker.acquireOrQueue(key, state, remote), AcquireStatus::InvalidParticipant);
    EXPECT_EQ(state.owner(), remote); // quarantine, not immediate reassignment
    broker.detachRemoteParticipant(remote);
    EXPECT_FALSE(state.isOwned());
}

TEST(Root1RemoteInboxTest, DetachFinishesCleanupIfSuccessorWakeFails) {
    auto slab = CoordinationSlab::createAnonymousForTests();
    ResourceState first, second;
    Root1ResourceBroker broker;
    const ResourceKey a{1, 2, 3, 4, 5, 6}, b{2, 2, 3, 4, 5, 6};
    const auto owner = broker.registerRemoteParticipant(*slab);
    const auto waiter = broker.registerRemoteParticipant(*slab);
    ASSERT_TRUE(broker.authorizeRemoteResource(owner, a, first));
    ASSERT_TRUE(broker.authorizeRemoteResource(owner, b, second));
    ASSERT_TRUE(broker.authorizeRemoteResource(waiter, a, first));
    ASSERT_EQ(broker.acquireOrQueue(a, first, owner), AcquireStatus::Acquired);
    ASSERT_EQ(broker.acquireOrQueue(b, second, owner), AcquireStatus::Acquired);
    ASSERT_EQ(broker.acquireOrQueue(a, first, waiter), AcquireStatus::Queued);
    Fd readOnly{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    const int bell = broker.participantEventFd(waiter);
    ASSERT_EQ(dup3(readOnly.fd, bell, O_CLOEXEC), bell);
    EXPECT_THROW(broker.detachRemoteParticipant(owner), std::runtime_error);
    EXPECT_FALSE(broker.hasParticipant(owner));
    EXPECT_EQ(slab->findParticipantSlot(owner), nullptr);
    EXPECT_FALSE(second.isOwned());
    EXPECT_EQ(first.owner(), waiter);
    EXPECT_FALSE(broker.hasParticipant(waiter));
    broker.detachRemoteParticipant(waiter);
    EXPECT_FALSE(first.isOwned());
}

TEST(Root1RemoteInboxTest, FdMappingBorrowsAndChecksExactSizeAccessAndLayout) {
    Fd file{memfd_create("root1-test", MFD_CLOEXEC)};
    ASSERT_GE(file.fd, 0);
    Fd other{eventfd(0, EFD_CLOEXEC)};
    const auto before = openFdCount();
    EXPECT_THROW(CoordinationSlab::createFromFd(-1, true), std::runtime_error);
    EXPECT_THROW(CoordinationSlab::createFromFd(other.fd, true), std::runtime_error);
    EXPECT_THROW(CoordinationSlab::createFromFd(file.fd, false), std::runtime_error);
    {
        auto slab = CoordinationSlab::createFromFd(file.fd, true);
        ASSERT_TRUE(slab->valid());
        EXPECT_THROW(CoordinationSlab::createFromFd(file.fd, true), std::runtime_error);
        Fd ro{open(("/proc/self/fd/" + std::to_string(file.fd)).c_str(), O_RDONLY | O_CLOEXEC)};
        ASSERT_GE(ro.fd, 0);
        EXPECT_THROW(CoordinationSlab::createFromFd(ro.fd, false), std::runtime_error);
        auto& h = slab->header();
        for (auto field : {&h.magic, &h.version, &h.headerBytes, &h.participantSlots,
                           &h.resourceSlots, &h.mailboxRingCapacity}) {
            ++*field;
            EXPECT_THROW(CoordinationSlab::createFromFd(file.fd, false), std::runtime_error);
            --*field;
        }
        ++h.mappingBytes;
        EXPECT_THROW(CoordinationSlab::createFromFd(file.fd, false), std::runtime_error);
        --h.mappingBytes;
    }
    EXPECT_TRUE(CoordinationSlab::createFromFd(file.fd, false)->valid());
    ASSERT_EQ(ftruncate(file.fd, sizeof(CoordinationSlabLayout) + 1), 0);
    EXPECT_THROW(CoordinationSlab::createFromFd(file.fd, false), std::runtime_error);
    EXPECT_EQ(openFdCount(), before);
}

TEST(Root1ChannelTest, BoundsNonblockingAndPeerClose) {
    SocketPair pair;
    std::vector<int> received;
    const std::string limit(65536, '\0');
    EXPECT_THROW(receivePacket(pair.ends[1], received), std::runtime_error);
    EXPECT_THROW(sendPacket(pair.ends[0], ""), std::runtime_error);
    EXPECT_THROW(sendPacket(pair.ends[0], limit + "!"), std::runtime_error);
    EXPECT_THROW(sendPacket(pair.ends[0], "!", {0, 1, 2}), std::runtime_error);
    EXPECT_THROW(sendPacket(pair.ends[0], "!", {-1}), std::runtime_error);
    sendPacket(pair.ends[0], limit);
    EXPECT_EQ(receivePacket(pair.ends[1], received), limit);
    close(pair.ends[0]);
    pair.ends[0] = -1;
    EXPECT_THROW(receivePacket(pair.ends[1], received), std::runtime_error);
    EXPECT_THROW(sendPacket(pair.ends[1], "!"), std::runtime_error);
}

TEST(Root1ChannelTest, SendDoesNotBlockOnFullSocket) {
    SocketPair pair;
    int bytes = 4096;
    ASSERT_EQ(setsockopt(pair.ends[0], SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)), 0);
    const std::string packet(1024, 'x');
    sendPacket(pair.ends[0], packet);
    EXPECT_THROW({
        for (int i = 0; i < 64; ++i) sendPacket(pair.ends[0], packet);
    }, std::system_error);
}

#if defined(SO_PASSPIDFD) && defined(SCM_PIDFD)
TEST(Root1ChannelTest, UnexpectedAncillaryPidFdIsClosed) {
    SocketPair pair;
    int enabled = 1;
    if (setsockopt(pair.ends[1], SOL_SOCKET, SO_PASSPIDFD, &enabled, sizeof(enabled)) != 0) {
        GTEST_SKIP() << "kernel does not support SO_PASSPIDFD";
    }
    const auto before = openFdCount();
    sendPacket(pair.ends[0], "pidfd");
    std::vector<int> received;
    EXPECT_THROW(receivePacket(pair.ends[1], received), std::runtime_error);
    EXPECT_TRUE(received.empty());
    EXPECT_EQ(openFdCount(), before);
}
#endif

TEST(Root1ChannelTest, MalformedPacketsCloseEveryReceivedRight) {
    SocketPair pair;
    const auto before = openFdCount();
    std::string payload(65537, 'x');
    for (size_t bytes : {0u, 1u, 65537u}) {
        const size_t count = bytes == 1 ? 3 : 2;
        iovec io{payload.data(), bytes};
        alignas(cmsghdr) char control[CMSG_SPACE(3 * sizeof(int))]{};
        msghdr msg{};
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(count * sizeof(int));
        cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(count * sizeof(int));
        int rights[] = {pair.ends[0], pair.ends[0], pair.ends[0]};
        std::memcpy(CMSG_DATA(cmsg), rights, count * sizeof(int));
        ASSERT_EQ(sendmsg(pair.ends[0], &msg, MSG_NOSIGNAL), static_cast<ssize_t>(bytes));
        std::vector<int> received;
        EXPECT_THROW(receivePacket(pair.ends[1], received), std::runtime_error);
        EXPECT_TRUE(received.empty());
        EXPECT_EQ(openFdCount(), before);
    }
}
} // namespace
