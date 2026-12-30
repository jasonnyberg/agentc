#include "edict/hub_publication.h"
#include "edict/hub_payload.h"
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <gtest/gtest.h>
#include <sys/mman.h>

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
    HubPublications::Entry* reserve(uint64_t version, uint32_t stream = 0, uint64_t producer = 7) {
        root1::MailboxDescriptor message;
        EXPECT_TRUE(encodeMessage(message, 42, "producer", "op", "", false));
        message.correlationId = version;
        return grants->reserve(producer, 8, "reader", 16384, message, stream);
    }
    Json offer(uint32_t stream, uint64_t version, const std::string& unit, uint64_t producer = 7) {
        auto* item = reserve(version, stream, producer);
        if (!item) throw std::runtime_error("unexpected publication backpressure");
        auto meta = writePayload(item->backing.get(), unit, 4096);
        grants->publish(producer, stream, version, meta);
        return meta;
    }
};

TEST_F(HubPublicationTest, RootCrashDoesNotAdoptStagingOrUncommittedManifest) {
    // The old producer can retain writable bytes. Neither its uncommitted
    // stage nor a finished manifest without a catalog commit is a new offer.
    const auto layer = grants->leaseStream();
    auto* stage = reserve(9, layer);
    ASSERT_NE(stage, nullptr);
    Fd writer(dup(stage->backing.get()));
    ASSERT_GE(writer.get(), 0);
    grants.reset();
    store.reset();
    ASSERT_EXIT({
        HubDirectory crashed(path);
        root1::Root1ResourceBroker old;
        HubPublications prior(old, crashed);
        root1::MailboxDescriptor d;
        if (!encodeMessage(d, 42, "producer", "op", "", false)) _exit(2);
        d.correlationId = 10;
        auto* stage = prior.reserve(7, 8, "reader", 16384, d);
        if (!stage) _exit(3);
        const auto meta = writePayload(stage->backing.get(), "dead", 4096);
        prior.publish(7, stage->notification.payloadHandle.layerId, 10, meta);
        raise(SIGKILL); // manifest synced, but no visibility checkpoint
    }, testing::KilledBySignal(SIGKILL), "");
    store = std::make_unique<HubDirectory>(path);
    root1::Root1ResourceBroker nextBroker;
    HubPublications next(nextBroker, *store);
    ASSERT_EQ(store->epoch(), 3u);
    EXPECT_TRUE(std::filesystem::exists(path + "/publications/2/1-10.json"));
    EXPECT_TRUE(next.catalog().empty());
    EXPECT_FALSE(nextBroker.lookupPublication(1));
    EXPECT_FALSE(next.acquire(8, 1, 10, 7));
    auto late = writePayload(writer.get(), "late", 4096);
    EXPECT_THROW(next.publish(7, layer, 9, late), std::runtime_error);
    EXPECT_TRUE(next.catalog().empty());
}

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

TEST_F(HubPublicationTest, RetireWhilePinned) {
    const auto layer = grants->leaseStream();
    const auto first = offer(layer, 1, "abcd");
    auto* pin = grants->acquire(8, layer, 1, 7);
    ASSERT_NE(pin, nullptr);
    PayloadView reader(pin->backing.get(), first);
    const auto second = offer(layer, 2, "wxyz");
    EXPECT_NE(first.at("ino"), second.at("ino"));
    ASSERT_TRUE(broker.lookupPublication(layer));
    EXPECT_EQ(broker.lookupPublication(layer)->epoch, 2u);
    EXPECT_EQ(grants->catalog().at(std::to_string(layer)).at("version"), 2);
    EXPECT_FALSE(grants->acquire(8, layer, 1, 7));
    EXPECT_FALSE(grants->acquire(9, layer, 2, 7));
    EXPECT_EQ(reader.slice(16380, 4), "abcd");
    grants->retire(layer, 2);
    EXPECT_FALSE(broker.lookupPublication(layer));
    EXPECT_FALSE(grants->acquire(8, layer, 2, 7));
    EXPECT_THROW(reserve(2, layer), std::invalid_argument);
    EXPECT_NO_THROW(grants->pinned(8, layer, 1));
    EXPECT_EQ(reader.slice(16380, 4), "abcd");
    offer(layer, 3, "efgh");
    grants->retire(layer, 1);
    EXPECT_THROW(grants->pinned(8, layer, 1), std::out_of_range);
    ASSERT_NE(grants->acquire(8, layer, 3, 7), nullptr);
    EXPECT_EQ(reader.slice(16380, 4), "abcd"); // the consumer, not Root1, owns this mapping
}

TEST_F(HubPublicationTest, SupersededOffersAndLateStagesCannotResurface) {
    const auto layer = grants->leaseStream();
    offer(layer, 1, "abcd");
    auto* late = reserve(2, layer);
    ASSERT_NE(late, nullptr);
    auto meta = writePayload(late->backing.get(), "late", 4096);
    ASSERT_TRUE(broker.lookupPublication(layer));
    ASSERT_EQ(broker.lookupPublication(layer)->epoch, 1u);
    offer(layer, 3, "next");
    EXPECT_FALSE(grants->acquire(8, layer, 1, 7));
    EXPECT_THROW(grants->publish(7, layer, 2, meta), std::runtime_error);
    grants->retire(layer, 2);
    EXPECT_NE(grants->acquire(8, layer, 3, 7), nullptr);
    EXPECT_EQ(grants->deadline(), HubPublications::Clock::time_point::max());
    store->commit({{"publications", grants->catalog()}});
    grants.reset();
    store.reset();
    store = std::make_unique<HubDirectory>(path);
    grants = std::make_unique<HubPublications>(broker, *store);
    const auto next = grants->leaseStream();
    EXPECT_THROW(reserve(3, next), std::invalid_argument);
    EXPECT_NO_THROW(offer(next, 4, "new!"));
}

TEST_F(HubPublicationTest, PublisherKilledWithWritableStageDoesNotInvalidatePin) {
    const auto layer = grants->leaseStream();
    auto meta = offer(layer, 1, "good");
    auto* pin = grants->acquire(8, layer, 1, 7);
    ASSERT_NE(pin, nullptr);
    PayloadView reader(pin->backing.get(), meta);
    auto* stage = reserve(2, layer);
    ASSERT_NE(stage, nullptr);
    const int fd = stage->backing.get();
    // Fork with a real writable mapping; die before submitting the commit.
    ASSERT_EXIT({
        void* p = mmap(nullptr, 16384, PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) _exit(1);
        static_cast<char*>(p)[0] = 'X';
        raise(SIGKILL);
    }, testing::KilledBySignal(SIGKILL), "");
    char byte = 0;
    ASSERT_EQ(pread(fd, &byte, 1, 0), 1);
    EXPECT_EQ(byte, 'X');
    grants->detach(7);
    EXPECT_EQ(fcntl(fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    EXPECT_TRUE(grants->catalog().empty());
    EXPECT_FALSE(broker.lookupPublication(layer));
    EXPECT_EQ(grants->deadline(), HubPublications::Clock::time_point::max());
    EXPECT_NO_THROW(grants->pinned(8, layer, 1));
    offer(layer, 3, "next", 9);
    EXPECT_FALSE(grants->acquire(8, layer, 3, 7));
    EXPECT_NE(grants->acquire(8, layer, 3, 9), nullptr);
    EXPECT_EQ(reader.slice(0, 4), "good");
    grants->detach(8);
    EXPECT_THROW(grants->pinned(8, layer, 1), std::out_of_range);
    EXPECT_THROW(grants->pinned(8, layer, 3), std::out_of_range);
}

TEST_F(HubPublicationTest, StreamOfferExpiryKeepsOlderPinAndAllowsNewVersion) {
    const auto layer = grants->leaseStream();
    const auto meta = offer(layer, 1, "hold");
    auto* pin = grants->acquire(8, layer, 1, 7);
    ASSERT_NE(pin, nullptr);
    PayloadView reader(pin->backing.get(), meta);
    offer(layer, 2, "late");
    const auto expires = grants->deadline();
    ASSERT_NE(expires, HubPublications::Clock::time_point::max());
    EXPECT_FALSE(grants->expireStreamOffers(expires - HubPublications::Clock::duration(1)));
    EXPECT_TRUE(grants->expireStreamOffers(expires));
    EXPECT_TRUE(grants->catalog().empty());
    EXPECT_FALSE(broker.lookupPublication(layer));
    EXPECT_FALSE(grants->acquire(8, layer, 2, 7));
    EXPECT_NO_THROW(grants->pinned(8, layer, 1));
    EXPECT_EQ(reader.slice(0, 4), "hold");
    offer(layer, 3, "next");
    EXPECT_NE(grants->acquire(8, layer, 3, 7), nullptr);
}

TEST_F(HubPublicationTest, SlowReaderPinsCountAgainstQuotaAcrossVersions) {
    const auto layer = grants->leaseStream();
    for (unsigned i = 1; i <= 8; ++i) {
        offer(layer, i, "hold");
        ASSERT_NE(grants->acquire(8, layer, i, 7), nullptr);
    }
    EXPECT_EQ(reserve(9, layer), nullptr);
    grants->retire(layer, 4);
    EXPECT_NE(reserve(10, layer), nullptr);
    EXPECT_NO_THROW(grants->pinned(8, layer, 8));
    EXPECT_EQ(reserve(11, layer), nullptr);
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

TEST_F(HubPublicationTest, ReaderDeathDuringStagingRejectsOnlyTheInterruptedDelivery) {
    const auto layer = grants->leaseStream();
    auto* item = reserve(1, layer);
    ASSERT_NE(item, nullptr);
    Fd producer(dup(item->backing.get()));
    ASSERT_GE(producer.get(), 0);
    EXPECT_EQ(grants->detach(8), 0u);
    EXPECT_EQ(item->backing.get(), -1);
    const auto meta = writePayload(producer.get(), "late", 4096);
    EXPECT_THROW(grants->publish(9, layer, 1, meta), std::runtime_error);
    EXPECT_EQ(grants->publish(7, layer, 1, meta), nullptr);
    EXPECT_THROW(grants->publish(7, layer, 1, meta), std::runtime_error);
    EXPECT_TRUE(grants->catalog().empty());
    EXPECT_FALSE(broker.lookupPublication(layer));
    EXPECT_EQ(grants->deadline(), HubPublications::Clock::time_point::max());
    EXPECT_EQ(store->publicationFloor(), 0u);
    EXPECT_NO_THROW(offer(layer, 2, "next"));
}

TEST_F(HubPublicationTest, ReaderQuotaRestoredAfterDetach) {
    for (unsigned i = 1; i <= 8; ++i) ASSERT_NE(reserve(i), nullptr);
    EXPECT_EQ(reserve(9), nullptr);
    grants->detach(8);
    EXPECT_NE(reserve(10), nullptr);
}
TEST_F(HubPublicationTest, FanoutReadersPinOneBackingAndReleaseIndependently) {
    const auto layer = grants->leaseStream();
    root1::MailboxDescriptor descriptor;
    ASSERT_TRUE(encodeMessage(descriptor, 42, "producer", "sample", "", false));
    descriptor.correlationId = 1;
    auto* stage = grants->reserve(7,
        std::vector<HubPublications::RecipientSpec>{{8, "printer"}, {9, "aggregator"}},
        6 * 2048, descriptor, layer);
    ASSERT_NE(stage, nullptr);
    const auto metadata = writePayload(stage->backing.get(), "shared", 2048);
    ASSERT_NE(grants->publish(7, layer, 1, metadata), nullptr);

    const auto* printer = grants->acquire(8, layer, 1, 7);
    ASSERT_NE(printer, nullptr);
    EXPECT_TRUE(broker.lookupPublication(layer)); // aggregator offer remains independently available
    const auto* aggregate = grants->acquire(9, layer, 1, 7);
    ASSERT_NE(aggregate, nullptr);
    EXPECT_FALSE(broker.lookupPublication(layer));
    EXPECT_EQ(grants->pinned(8, layer, 1).metadata.at("ino"), metadata.at("ino"));
    EXPECT_EQ(grants->pinned(9, layer, 1).metadata.at("ino"), metadata.at("ino"));

    Fd printerFd(dup(printer->backing.get()));
    Fd aggregateFd(dup(aggregate->backing.get()));
    ASSERT_GE(printerFd.get(), 0);
    ASSERT_GE(aggregateFd.get(), 0);
    struct stat printerStat{}, aggregateStat{};
    ASSERT_EQ(fstat(printerFd.get(), &printerStat), 0);
    ASSERT_EQ(fstat(aggregateFd.get(), &aggregateStat), 0);
    EXPECT_EQ(printerStat.st_dev, aggregateStat.st_dev);
    EXPECT_EQ(printerStat.st_ino, aggregateStat.st_ino);
    PayloadView printerView(printerFd.get(), metadata);
    PayloadView aggregateView(aggregateFd.get(), metadata);
    EXPECT_EQ(printerView.slice(0, 6), "shared");
    EXPECT_EQ(aggregateView.slice(0, 6), "shared");

    grants->release(8, layer, 1);
    EXPECT_THROW(grants->pinned(8, layer, 1), std::runtime_error);
    EXPECT_NO_THROW(grants->pinned(9, layer, 1));
    EXPECT_EQ(aggregateView.slice(0, 6), "shared");
    EXPECT_EQ(grants->detach(8), 0u);
    EXPECT_EQ(grants->detach(9), 1u);
    EXPECT_TRUE(grants->catalog().empty());
}

TEST_F(HubPublicationTest, FanoutRejectsDuplicateRecipientsAndKeepsReaderQuotaIndependent) {
    const auto layer = grants->leaseStream();
    root1::MailboxDescriptor descriptor;
    ASSERT_TRUE(encodeMessage(descriptor, 42, "producer", "sample", "", false));
    descriptor.correlationId = 1;
    EXPECT_THROW(grants->reserve(7,
        std::vector<HubPublications::RecipientSpec>{{8, "printer"}, {8, "aggregator"}},
        16384, descriptor, layer), std::invalid_argument);
    for (uint64_t version = 1; version <= 8; ++version) {
        root1::MailboxDescriptor next;
        ASSERT_TRUE(encodeMessage(next, 42, "producer", "sample", "", false));
        next.correlationId = version;
        auto* stage = grants->reserve(7,
            std::vector<HubPublications::RecipientSpec>{{8, "printer"}, {9, "aggregator"}},
            16384, next, layer);
        ASSERT_NE(stage, nullptr);
        const auto metadata = writePayload(stage->backing.get(), "held", 4096);
        grants->publish(7, layer, version, metadata);
        ASSERT_NE(grants->acquire(8, layer, version, 7), nullptr);
        ASSERT_NE(grants->acquire(9, layer, version, 7), nullptr);
    }
    root1::MailboxDescriptor blocked;
    ASSERT_TRUE(encodeMessage(blocked, 42, "producer", "sample", "", false));
    blocked.correlationId = 9;
    EXPECT_EQ(grants->reserve(7,
        std::vector<HubPublications::RecipientSpec>{{8, "printer"}, {9, "aggregator"}},
        16384, blocked, layer), nullptr);
    EXPECT_EQ(grants->detach(8), 8u);
    auto* next = grants->reserve(7,
        std::vector<HubPublications::RecipientSpec>{{8, "printer"}, {9, "aggregator"}},
        16384, blocked, layer);
    EXPECT_EQ(next, nullptr); // aggregator's independent eight-pin quota remains full
}

TEST_F(HubPublicationTest, FanoutReplacementWithdrawsOnlyUnpinnedOldTargets) {
    const auto layer = grants->leaseStream();
    root1::MailboxDescriptor firstDescriptor;
    ASSERT_TRUE(encodeMessage(firstDescriptor, 42, "producer", "sample", "", false));
    firstDescriptor.correlationId = 1;
    auto* first = grants->reserve(7,
        std::vector<HubPublications::RecipientSpec>{{8, "printer"}, {9, "aggregator"}},
        16384, firstDescriptor, layer);
    ASSERT_NE(first, nullptr);
    auto firstMetadata = writePayload(first->backing.get(), "old!", 4096);
    grants->publish(7, layer, 1, firstMetadata);
    ASSERT_NE(grants->acquire(8, layer, 1, 7), nullptr);

    root1::MailboxDescriptor secondDescriptor;
    ASSERT_TRUE(encodeMessage(secondDescriptor, 42, "producer", "sample", "", false));
    secondDescriptor.correlationId = 2;
    auto* second = grants->reserve(7,
        std::vector<HubPublications::RecipientSpec>{{8, "printer"}, {9, "aggregator"}},
        16384, secondDescriptor, layer);
    ASSERT_NE(second, nullptr);
    auto secondMetadata = writePayload(second->backing.get(), "new!", 4096);
    grants->publish(7, layer, 2, secondMetadata);

    EXPECT_NO_THROW(grants->pinned(8, layer, 1));
    EXPECT_FALSE(grants->acquire(9, layer, 1, 7));
    const auto* newPin = grants->acquire(9, layer, 2, 7);
    ASSERT_NE(newPin, nullptr);
    EXPECT_EQ(newPin->metadata.at("ino"), secondMetadata.at("ino"));
    grants->release(8, layer, 1);
    EXPECT_NO_THROW(grants->pinned(9, layer, 2));
    EXPECT_EQ(grants->catalog().at(std::to_string(layer)).at("version"), 2);
}

} // namespace
} // namespace agentc::edict::hub
