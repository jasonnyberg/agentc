// SPDX-License-Identifier: LGPL-3.0-or-later
#include "edict/hub_resources.h"
#include <gtest/gtest.h>

namespace agentc::edict::hub {
namespace {
using Clock = HubResources::Clock;

TEST(HubResourcesTest, RejectsBadPolicy) {
    root1::Root1ResourceBroker broker;
    const Json policy = {{"id", "press"}, {"allow", Json::array({"one"})}};
    auto reject = [&](const Json& definitions) {
        HubResources leases(broker, 1);
        EXPECT_THROW(leases.configure(definitions, {"one"}), std::exception) << definitions;
    };
    reject(Json::array({policy, policy}));
    reject(Json::object());
    auto invalid = policy;
    invalid["lease_msec"] = "100";
    reject(Json::array({invalid}));
    invalid = policy;
    for (const auto* text : {"", "0", "-1", "1ms", "60001", "4294967296"}) {
        invalid["lease_ms"] = text;
        reject(Json::array({invalid}));
    }
    invalid = policy;
    for (const auto& allow : {Json::array(), Json::array({"one", "one"}), Json::array({"unknown"}), Json("one")}) {
        invalid["allow"] = allow;
        reject(Json::array({invalid}));
    }
}

TEST(HubResourcesTest, OnlyTheCurrentOwnerCanExtendTheRootDeadline) {
    auto slab = root1::CoordinationSlab::createAnonymousForTests();
    root1::Root1ResourceBroker broker;
    HubResources leases(broker, 7);
    leases.configure(Json::parse(R"([{"id":"press","allow":["one","two"],"lease_ms":"2000"}])"), {"one", "two"});
    const auto one = broker.registerRemoteParticipant(*slab), two = broker.registerRemoteParticipant(*slab);
    leases.bind("one", one);
    leases.bind("two", two);
    const Json acquire = {{"action", "resource_acquire"}, {"resource", "press"}};
    ASSERT_TRUE(leases.action(one, acquire).is_null());
    const auto original = leases.deadline();
    root1::MailboxDescriptor d;
    ASSERT_TRUE(slab->findParticipantSlot(one)->mailbox.tryPop(d));
    const auto grant = leases.claim(one, d.resource.slabId, d.grantToken);
    Json renew = {{"action", "resource_renew"}, {"resource", "press"}, {"grant", grant.at("grant")}};
    EXPECT_EQ(leases.action(two, renew).at("payload"), "stale_grant");
    renew["lease_ms"] = "60000";
    EXPECT_EQ(leases.action(one, renew).at("payload"), "invalid_resource_action");
    EXPECT_EQ(leases.deadline(), original);
    renew.erase("lease_ms");
    const auto before = Clock::now();
    ASSERT_EQ(leases.action(one, renew).at("kind"), "renewed");
    EXPECT_GE(leases.deadline(), before + std::chrono::seconds(2));
    EXPECT_LE(leases.deadline(), Clock::now() + std::chrono::seconds(2));
    EXPECT_TRUE(leases.expire(original).empty());
    EXPECT_EQ(leases.expire(leases.deadline()).size(), 1u);
    EXPECT_TRUE(leases.owners().empty());
    broker.detachRemoteParticipant(one);
    broker.detachRemoteParticipant(two);
}

TEST(HubResourcesTest, ExpiryStartsBeforeClaimAndRejectsDelayedDescriptors) {
    auto slab = root1::CoordinationSlab::createAnonymousForTests();
    root1::Root1ResourceBroker broker;
    HubResources leases(broker, 7);
    leases.configure(Json::parse(R"([{"id":"press","allow":["one","two"]}])"), {"one", "two"});
    const auto one = broker.registerRemoteParticipant(*slab), two = broker.registerRemoteParticipant(*slab);
    leases.bind("one", one);
    leases.bind("two", two);
    const Json acquire = {{"action", "resource_acquire"}, {"resource", "press"}};
    auto injected = acquire;
    injected.erase("resource");
    EXPECT_EQ(leases.action(one, injected).at("payload"), "invalid_resource_action");
    injected = acquire;
    injected["lease_ms"] = "60000";
    EXPECT_EQ(leases.action(one, injected).at("payload"), "invalid_resource_action");
    EXPECT_TRUE(leases.owners().empty());
    ASSERT_TRUE(leases.action(one, acquire).is_null());
    const auto due = leases.deadline();
    ASSERT_NE(due, Clock::time_point::max());
    ASSERT_EQ(leases.action(two, acquire).at("kind"), "queued");
    EXPECT_TRUE(leases.expire(due - Clock::duration(1)).empty());
    EXPECT_EQ(leases.expire(due).size(), 1u);
    EXPECT_EQ(leases.owners().at("press"), two);
    root1::MailboxDescriptor d;
    ASSERT_TRUE(slab->findParticipantSlot(one)->mailbox.tryPop(d));
    EXPECT_EQ(leases.claim(one, d.resource.slabId, d.grantToken).at("payload"), "stale_grant");
    auto& ring = slab->findParticipantSlot(two)->mailbox;
    ASSERT_TRUE(ring.tryPop(d));
    ASSERT_EQ(d.eventKind, root1::MailboxEventKind::OwnerDied);
    ASSERT_TRUE(ring.tryPop(d));
    ASSERT_EQ(d.eventKind, root1::MailboxEventKind::OwnershipGranted);
    const auto slot = d.resource.slabId;
    const auto token = d.grantToken;
    EXPECT_EQ(leases.claim(one, slot, token).at("payload"), "stale_grant");
    EXPECT_EQ(leases.claim(two, slot + 1, token).at("payload"), "stale_grant");
    const auto accepted = leases.claim(two, slot, token);
    EXPECT_EQ(accepted.at("cause"), "expired");
    EXPECT_EQ(leases.claim(two, slot, token).at("payload"), "stale_grant");
    Json release = {{"action", "resource_release"}, {"resource", "press"}, {"grant", std::to_string(token)}};
    EXPECT_EQ(leases.action(two, release).at("payload"), "stale_grant");
    release["grant"] = accepted.at("grant");
    EXPECT_EQ(leases.action(one, release).at("payload"), "stale_grant");
    ASSERT_EQ(leases.action(two, release).at("kind"), "resource_released");
    EXPECT_EQ(leases.deadline(), Clock::time_point::max());
    EXPECT_EQ(leases.action(two, release).at("payload"), "stale_grant");
    broker.detachRemoteParticipant(one);
    broker.detachRemoteParticipant(two);
}
} // namespace
} // namespace agentc::edict::hub
