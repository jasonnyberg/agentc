#include "edict/hub_publication.h"
#include "edict/hub_payload.h"
#include <filesystem>
#include <gtest/gtest.h>

namespace agentc::edict::hub {
namespace {
class HubPublicationTest : public testing::Test {
protected:
    std::string path;
    root1::Root1ResourceBroker broker;
    std::unique_ptr<HubDirectory> store;
    std::unique_ptr<HubPublications> grants;
    void SetUp() override {
        path = (std::filesystem::temp_directory_path() / "agentc-pub-XXXXXX").string();
        ASSERT_NE(mkdtemp(path.data()), nullptr);
        store = std::make_unique<HubDirectory>(path);
        grants = std::make_unique<HubPublications>(broker, *store);
    }
    void TearDown() override {
        grants.reset();
        store.reset();
        std::filesystem::remove_all(path);
    }
    HubPublications::Entry* reserve(uint64_t version) {
        root1::MailboxDescriptor message;
        EXPECT_TRUE(encodeMessage(message, 42, "producer", "op", "", false));
        message.correlationId = version;
        return grants->reserve(7, 8, "reader", 16384, message);
    }
};

TEST_F(HubPublicationTest, BoundToProducerReaderAndVersion) {
    auto* item = reserve(11);
    ASSERT_NE(item, nullptr);
    const auto layer = item->notification.payloadHandle.layerId;
    auto meta = writePayload(item->backing.get(), "abcd", 4096);
    EXPECT_THROW(grants->publish(9, layer, 11, meta), std::runtime_error);
    EXPECT_THROW(grants->publish(7, layer, 10, meta), std::runtime_error);
    EXPECT_FALSE(broker.lookupPublication(layer));
    EXPECT_FALSE(grants->acquire(8, layer, 11, 7));
    grants->publish(7, layer, 11, meta);
    EXPECT_TRUE(broker.lookupPublication(layer));
    EXPECT_FALSE(grants->acquire(99, layer, 11, 7));
    EXPECT_FALSE(grants->acquire(8, layer, 12, 7));
    EXPECT_FALSE(grants->acquire(8, layer, 11, 6));
    auto* pin = grants->acquire(8, layer, 11, 7);
    ASSERT_NE(pin, nullptr);
    EXPECT_FALSE(grants->acquire(8, layer, 11, 7));
    EXPECT_FALSE(broker.lookupPublication(layer));
    EXPECT_TRUE(grants->catalog().empty());
    EXPECT_THROW(grants->pinned(7, layer, 11), std::runtime_error);
    PayloadView reader(pin->backing.get(), meta);
    grants->detach(7);
    EXPECT_NO_THROW(grants->pinned(8, layer, 11));
    EXPECT_EQ(reader.slice(16380, 4), "abcd");
    grants->detach(8);
    EXPECT_THROW(grants->pinned(8, layer, 11), std::out_of_range);
}

TEST_F(HubPublicationTest, StagingAndOffersWithdrawOnDeathOrTimeout) {
    auto* staging = reserve(1);
    auto* offer = reserve(2);
    auto layer = offer->notification.payloadHandle.layerId;
    auto meta = writePayload(offer->backing.get(), "abcd", 4096);
    grants->publish(7, layer, 2, meta);
    ASSERT_EQ(grants->catalog().size(), 1u);
    staging->deadline = HubPublications::Clock::now();
    EXPECT_THROW(grants->publish(7, staging->notification.payloadHandle.layerId, 1, meta), std::runtime_error);
    offer->deadline = HubPublications::Clock::now();
    EXPECT_FALSE(grants->acquire(8, layer, 2, 7));
    grants->detach(7);
    EXPECT_TRUE(grants->catalog().empty());
    EXPECT_FALSE(broker.lookupPublication(layer));
    EXPECT_EQ(grants->deadline(), HubPublications::Clock::time_point::max());
}

TEST_F(HubPublicationTest, ReaderQuotaRestoredAfterDetach) {
    for (unsigned i = 1; i <= 8; ++i) ASSERT_NE(reserve(i), nullptr);
    EXPECT_EQ(reserve(9), nullptr);
    grants->detach(8);
    EXPECT_NE(reserve(10), nullptr);
}
} // namespace
} // namespace agentc::edict::hub
