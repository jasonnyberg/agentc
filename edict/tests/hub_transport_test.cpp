#include "../hub_transport.h"
#include "core/root1_channel.h"
#include <gtest/gtest.h>
#include <sys/socket.h>

namespace agentc::edict::hub {
TEST(HubTransportTest, PreservesOriginAndBoundsInlinePayload) {
    root1::MailboxDescriptor d;
    d.correlationId = 713;
    const auto room = root1::kMailboxInlineBytes - 10 - 3 - 4;
    EXPECT_FALSE(encodeMessage(d, 123, "one", "echo", std::string(room + 1, 'x'), false));
    ASSERT_TRUE(encodeMessage(d, 123, "one", "echo", std::string(room, 'x'), false));
    auto event = decodeMessage(d);
    EXPECT_EQ(event.at("from"), "one");
    EXPECT_EQ(event.at("participant"), "123");
    EXPECT_EQ(event.at("op"), "echo");
    EXPECT_EQ(event.at("kind"), "message");
    EXPECT_EQ(event.at("payload"), std::string(room, 'x'));
    EXPECT_EQ(event.at("correlation"), "713");
    d.inlineBytes[8] = static_cast<char>(255);
    EXPECT_THROW(decodeMessage(d), std::runtime_error);
    d.inlineSize = 2;
    EXPECT_THROW(decodeMessage(d), std::runtime_error);
}

TEST(HubTransportTest, PublicationRequiresAValidHandleAndOneRight) {
    root1::MailboxDescriptor d;
    d.eventKind = root1::MailboxEventKind::Message;
    d.payloadKind = root1::MailboxPayloadKind::PublishedSlab;
    d.payloadHandle = {4, 1, 0, 13};
    d.grantToken = d.correlationId = 9;
    EXPECT_EQ(decodeMessage(d).at("kind"), "publication");
    ++d.grantToken;
    EXPECT_THROW(decodeMessage(d), std::runtime_error);
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    Fd a(pair[0]), b(pair[1]), right;
    Channel receiver{a.get(), 2, 7}, sender{b.get(), 2, 7};
    sender.send({{"kind", "view"}});
    EXPECT_THROW(receiver.receive(&right), std::runtime_error);
    sender.send({{"kind", "stage"}}, {a.get(), b.get()});
    EXPECT_THROW(receiver.receive(&right), std::runtime_error);
    sender.send({{"kind", "start"}}, {a.get()});
    EXPECT_THROW(receiver.receive(&right), std::runtime_error);
    sender.send({{"kind", "view"}}, {a.get()});
    EXPECT_EQ(receiver.receive(&right).at("kind"), "view");
    EXPECT_GE(right.get(), 0);
}

TEST(HubTransportTest, CodeRightIsRestrictedToBootstrapAndExactIncarnation) {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    Fd a(pair[0]), b(pair[1]), right;
    Channel receiver{a.get(), 2, 7}, sender{b.get(), 2, 7};
    sender.send({{"kind", "code"}}, {a.get()});
    EXPECT_THROW(receiver.receive(&right), std::runtime_error);
    sender.send({{"kind", "view"}}, {a.get()});
    EXPECT_THROW(receiver.receiveCode(right), std::runtime_error);
    sender.send({{"kind", "code"}});
    EXPECT_THROW(receiver.receiveCode(right), std::runtime_error);
    Channel{b.get(), 2, 8}.send({{"kind", "code"}}, {a.get()});
    EXPECT_THROW(receiver.receiveCode(right), std::runtime_error);
    EXPECT_EQ(right.get(), -1);
    sender.send({{"kind", "code"}}, {a.get()});
    EXPECT_EQ(receiver.receiveCode(right).at("kind"), "code");
    EXPECT_GE(right.get(), 0);
}

TEST(HubTransportTest, GrantOrderIsIndependentAndRecoveryMustMatch) {
    GrantDecoder decoder(7);
    root1::MailboxDescriptor grant;
    grant.eventKind = root1::MailboxEventKind::OwnershipGranted;
    grant.resource = {0, 1, 0, 0, 0, 7};
    grant.sequence = grant.grantToken = 13;
    EXPECT_TRUE(decoder.consume(grant));
    EXPECT_THROW(decoder.consume(grant), std::runtime_error);
    root1::MailboxDescriptor message;
    message.eventKind = root1::MailboxEventKind::Message;
    message.sequence = 1;
    EXPECT_FALSE(decoder.consume(message));
    grant.sequence = grant.grantToken = 17;
    auto death = grant;
    death.eventKind = root1::MailboxEventKind::OwnerDied;
    death.grantToken = 0;
    death.correlationId = 9;
    ASSERT_TRUE(root1::setInlinePayload(death, "expired"));
    EXPECT_TRUE(decoder.consume(death));
    EXPECT_THROW(decoder.consume(message), std::runtime_error);
    EXPECT_THROW(decoder.consume(death), std::runtime_error);
    auto bad = grant;
    bad.payloadHandle.slabId = 1;
    EXPECT_THROW(decoder.consume(bad), std::runtime_error);
    bad = grant;
    ++bad.resource.slabId;
    EXPECT_THROW(decoder.consume(bad), std::runtime_error);
    bad = grant;
    ++bad.resource.generation;
    EXPECT_THROW(decoder.consume(bad), std::runtime_error);
    bad = grant;
    ++bad.grantToken;
    EXPECT_THROW(decoder.consume(bad), std::runtime_error);
    EXPECT_TRUE(decoder.consume(grant));
}

TEST(HubTransportTest, EpochAndIncarnationAreExactUnsignedIntegers) {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    Fd a(pair[0]), b(pair[1]);
    Channel receiver{a.get(), 9007199254740993ULL, 7};
    root1::sendPacket(b.get(), R"({"version":1,"kind":"stop","epoch":9007199254740992.0,"incarnation":7})");
    EXPECT_THROW(receiver.receive(), std::runtime_error);
    root1::sendPacket(b.get(), R"({"version":1,"kind":"stop","epoch":9007199254740993,"incarnation":7.0})");
    EXPECT_THROW(receiver.receive(), std::runtime_error);
    Channel sender{b.get(), receiver.epoch, receiver.incarnation};
    sender.send({{"kind", "stop"}});
    EXPECT_EQ(receiver.receive().at("kind"), "stop");
}

TEST(HubTransportTest, RejectsAmbiguousEpochFrames) {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    Fd a(pair[0]), b(pair[1]);
    Channel receiver{a.get(), 2, 7};
    root1::sendPacket(b.get(), R"({"version":1,"kind":"stop","epoch":1,"epoch":2,"incarnation":7})");
    EXPECT_THROW(receiver.receive(), std::runtime_error);
    std::string frame = R"({"version":1,"kind":"stop","epoch":2,"incarnation":7})";
    frame.push_back('\0');
    frame += "trailing bytes";
    root1::sendPacket(b.get(), frame);
    EXPECT_THROW(receiver.receive(), std::runtime_error);
}

TEST(HubTransportTest, OldIncarnationAndEpochFailClosed) {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    Fd a(pair[0]), b(pair[1]);
    Channel receiver{a.get(), 2, 7};
    Channel sender{b.get(), 2, 6};
    sender.send({{"kind", "stop"}});
    EXPECT_THROW(receiver.receive(), std::runtime_error);
    sender.incarnation = 7;
    sender.epoch = 1;
    sender.send({{"kind", "start"}});
    EXPECT_THROW(receiver.receive(), std::runtime_error);
    sender.epoch = 2;
    sender.send({{"kind", "ready"}}, {b.get()});
    EXPECT_THROW(receiver.receive(), std::runtime_error);
    sender.send({{"kind", "ready"}});
    EXPECT_EQ(receiver.receive().at("kind"), "ready");
}
} // namespace agentc::edict::hub
