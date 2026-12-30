// SPDX-License-Identifier: LGPL-3.0-or-later
#include "edict/hub_readers.h"
#include "edict/hub_payload.h"
#include <filesystem>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <fcntl.h>

namespace agentc::edict::hub {
namespace {
class HubReadersTest : public testing::Test {
protected:
    std::string path;
    root1::Root1ResourceBroker broker;
    Fd epoll{epoll_create1(EPOLL_CLOEXEC)};
    std::unique_ptr<HubDirectory> store;
    std::unique_ptr<HubPublications> publications;
    std::unique_ptr<HubReaders> readers;
    uint64_t next = 10;
    std::vector<Json> notices;
    Json live;
    void SetUp() override {
        path = (std::filesystem::temp_directory_path() / "hub-readers-XXXXXX").string();
        ASSERT_NE(mkdtemp(path.data()), nullptr);
        store = std::make_unique<HubDirectory>(path);
        publications = std::make_unique<HubPublications>(broker, *store);
        readers = std::make_unique<HubReaders>(*store, broker, *publications);
        readers->checkpoint = [&] { live = Json::object(); readers->appendLive(live); };
        readers->report = [&](const Json& event) { notices.push_back(event); };
    }
    void TearDown() override {
        readers.reset();
        publications.reset();
        store.reset();
        std::filesystem::remove_all(path);
    }
    void start() {
        readers->configure(Json::parse(R"([{"id":"viewer","from":"feed","op":"sample"}])"), {"feed"});
        ASSERT_TRUE(readers->start(epoll.get()));
    }
    void pump() {
        epoll_event event{};
        ASSERT_EQ(epoll_wait(epoll.get(), &event, 1, 2000), 1);
        readers->handle(event.data.u64, event.events, next, [&](const std::string& from, const Json& body) {
            EXPECT_EQ(from, "feed");
            notices.push_back(body);
            return true;
        });
    }
    Channel join(Fd& socket, Fd& file, Fd& bell) {
        uint64_t epoch;
        socket.reset(HubDirectory::connectControl(path, epoch));
        pump();
        Channel peer{socket.get(), epoch, 0};
        peer.send({{"kind", "register"}, {"id", "viewer"}});
        pump();
        peer.incarnation = peer.receive().at("binding");
        const auto welcome = readPacket(peer.fd, &file, &bell);
        EXPECT_EQ(welcome.at("incarnation"), peer.incarnation);
        peer.send({{"kind", "ready"}});
        pump();
        EXPECT_EQ(live.at("viewer").at("participant"), welcome.at("participant"));
        return peer;
    }
    uint32_t offer(uint64_t target, uint64_t version) {
        root1::MailboxDescriptor d;
        if (!encodeMessage(d, 33, "feed", "sample", "", false)) throw std::runtime_error("encode failed");
        d.correlationId = version;
        auto* item = publications->reserve(1, target, "viewer", 4, d);
        if (!item) throw std::runtime_error("reservation failed");
        const auto layer = item->notification.payloadHandle.layerId;
        auto meta = writePayload(item->backing.get(), "test", 1);
        item = publications->publish(1, layer, version, meta);
        EXPECT_TRUE(readers->deliver(*item));
        return layer;
    }
};

TEST_F(HubReadersTest, DefaultOffAndRejectsUnknownOrOverlappingPolicy) {
    EXPECT_FALSE(readers->start(epoll.get()));
    EXPECT_FALSE(std::filesystem::exists(path + "/control.sock"));
    for (auto input : {R"([{"id":"feed","from":"feed","op":"sample"}])",
                       R"([{"id":"viewer","from":"missing","op":"sample"}])",
                       R"([{"id":"viewer","from":"feed","op":"sample","write":true}])"}) {
        EXPECT_THROW(readers->configure(Json::parse(input), {"feed"}), std::runtime_error);
    }
}

TEST_F(HubReadersTest, DroppedPinAndUnconsumedOfferCannotFollowReconnect) {
    start();
    Fd socket, file, bell;
    const auto peer = join(socket, file, bell);
    const auto participant = live.at("viewer").at("participant").get<uint64_t>();
    EXPECT_EQ(readers->destination("feed", "viewer", "sample", peer.incarnation), peer.incarnation);
    EXPECT_EQ(readers->destination("other", "viewer", "sample", peer.incarnation), 0u);
    EXPECT_EQ(readers->destination("feed", "viewer", "other", peer.incarnation), 0u);
    const auto layer = offer(peer.incarnation, 1);
    peer.send({{"kind", "acquire"}, {"layer", layer}, {"publication", 1}, {"generation", 1}});
    pump();
    Fd backing;
    auto view = peer.receive(&backing);
    EXPECT_EQ(fcntl(backing.get(), F_GETFL) & O_ACCMODE, O_RDONLY);
    PayloadView old(backing.get(), view.at("metadata"));
    socket.reset();
    pump();
    EXPECT_TRUE(live.empty());
    EXPECT_FALSE(broker.hasParticipant(participant));
    EXPECT_EQ(notices.back().at("pins_reclaimed"), 1u);
    Fd otherFile;
    auto replacement = join(socket, otherFile, bell);
    struct stat before{}, after{};
    ASSERT_EQ(fstat(file.get(), &before), 0);
    ASSERT_EQ(fstat(otherFile.get(), &after), 0);
    EXPECT_NE(before.st_ino, after.st_ino);
    EXPECT_NE(replacement.incarnation, peer.incarnation);
    EXPECT_EQ(readers->destination("feed", "viewer", "sample", peer.incarnation), 0u);
    const auto second = offer(replacement.incarnation, 2);
    EXPECT_EQ(old.slice(0, 4), "test");
    EXPECT_FALSE(publications->acquire(replacement.incarnation, layer, 1, 1));
    EXPECT_TRUE(readers->expire(readers->deadline()));
    EXPECT_FALSE(broker.lookupPublication(second));
    EXPECT_TRUE(publications->catalog().empty());
    EXPECT_EQ(readers->deadline(), HubReaders::Clock::time_point::max());
}

TEST_F(HubReadersTest, StaleEpochAndDuplicateRegistrationDoNotActivateAReader) {
    start();
    uint64_t epoch;
    Fd socket(HubDirectory::connectControl(path, epoch));
    pump();
    Channel stale{socket.get(), epoch + 1, 0};
    stale.send({{"kind", "register"}, {"id", "viewer"}});
    pump();
    EXPECT_THROW(stale.receive(), std::runtime_error);
    EXPECT_TRUE(notices.empty());
    Fd file, bell;
    const auto peer = join(socket, file, bell);
    Fd second(HubDirectory::connectControl(path, epoch));
    pump();
    Channel duplicate{second.get(), epoch, 0};
    duplicate.send({{"kind", "register"}, {"id", "viewer"}});
    pump();
    EXPECT_EQ(duplicate.receive().at("error"), "busy");
    readers->checkpoint = [&] {
        live = Json::object();
        readers->appendLive(live);
        EXPECT_TRUE(live.empty());
        pollfd fd{peer.fd, POLLIN, 0};
        EXPECT_EQ(poll(&fd, 1, 0), 0) << "acknowledged before checkpoint";
    };
    peer.send({{"kind", "deregister"}});
    pump();
    EXPECT_EQ(peer.receive().at("kind"), "left");
    EXPECT_TRUE(live.empty());
}

TEST_F(HubReadersTest, ProducerReplacementRequiresNewAdmission) {
    start();
    Fd socket, file, bell;
    const auto peer = join(socket, file, bell);
    const auto participant = live.at("viewer").at("participant").get<uint64_t>();
    readers->producerDetached("other");
    EXPECT_TRUE(broker.hasParticipant(participant));
    readers->producerDetached("feed");
    EXPECT_FALSE(broker.hasParticipant(participant));
    EXPECT_EQ(readers->destination("feed", "viewer", "sample", peer.incarnation), 0u);
    const auto replacement = join(socket, file, bell);
    EXPECT_NE(replacement.incarnation, peer.incarnation);
    Channel stale{replacement.fd, peer.epoch, peer.incarnation};
    stale.send({{"kind", "deregister"}});
    pump();
    EXPECT_THROW(replacement.receive(), std::runtime_error);
    EXPECT_TRUE(live.empty());
}

TEST_F(HubReadersTest, UnconfirmedBindingExpiresWithoutNotifyingProducer) {
    start();
    uint64_t epoch;
    Fd socket(HubDirectory::connectControl(path, epoch)), file, bell;
    pump();
    const auto deadline = readers->deadline();
    Channel pending{socket.get(), epoch, 0};
    pending.send({{"kind", "register"}, {"id", "viewer"}});
    pump();
    pending.incarnation = pending.receive().at("binding");
    const auto welcome = readPacket(pending.fd, &file, &bell);
    const auto participant = welcome.at("participant").get<uint64_t>();
    ASSERT_TRUE(broker.hasParticipant(participant));
    EXPECT_EQ(readers->deadline(), deadline);
    EXPECT_FALSE(readers->expire(deadline)); // no committed binding changed
    EXPECT_FALSE(broker.hasParticipant(participant));
    EXPECT_TRUE(notices.empty());
    EXPECT_NE(join(socket, file, bell).incarnation, pending.incarnation);
}

TEST_F(HubReadersTest, ReaderMembershipRemovalRetiresPinsButNotMappedBytes) {
    start();
    Fd socket, file, bell, backing;
    const auto peer = join(socket, file, bell);
    const auto layer = offer(peer.incarnation, 1);
    peer.send({{"kind", "acquire"}, {"layer", layer}, {"publication", 1}, {"generation", 1}});
    pump();
    const auto grant = peer.receive(&backing);
    PayloadView mapped(backing.get(), grant.at("metadata"));
    backing.reset();
    ASSERT_NO_THROW(publications->pinned(peer.incarnation, layer, 1));
    readers->setEnabled("viewer", false);
    EXPECT_THROW(publications->pinned(peer.incarnation, layer, 1), std::out_of_range);
    EXPECT_EQ(mapped.slice(0, 4), "test");
    readers->setEnabled("viewer", true);
    const auto fresh = join(socket, file, bell);
    EXPECT_NE(fresh.incarnation, peer.incarnation);
    EXPECT_FALSE(publications->acquire(fresh.incarnation, layer, 1, 1));
}

TEST_F(HubReadersTest, ReaderMembershipRequiresRootAndFencesUnconfirmedBindings) {
    const auto rules = Json::parse(R"([{"id":"viewer","from":"feed","op":"sample"}])");
    readers->configure(rules, {"feed"}, false);
    EXPECT_THROW(readers->configure(rules, {"feed"}), std::runtime_error);
    ASSERT_TRUE(readers->start(epoll.get()));
    EXPECT_TRUE(readers->definitions().empty());
    EXPECT_THROW(readers->setEnabled("undeclared", true), std::runtime_error);
    EXPECT_THROW(readers->setEnabled("viewer", false), std::runtime_error);
    uint64_t epoch;
    Fd socket, file, bell;
    for (const auto* kind : {"register", "reader_add", "reader_remove"}) {
        socket.reset(HubDirectory::connectControl(path, epoch));
        pump();
        Channel denied{socket.get(), epoch, 0};
        denied.send({{"kind", kind}, {"id", "viewer"}});
        pump();
        EXPECT_EQ(denied.receive().at("error"), "denied");
    }
    readers->setEnabled("viewer", true);
    EXPECT_EQ(readers->definitions(), rules);
    socket.reset(HubDirectory::connectControl(path, epoch));
    pump();
    Channel peer{socket.get(), epoch, 0};
    peer.send({{"kind", "register"}, {"id", "viewer"}});
    pump();
    peer.incarnation = peer.receive().at("binding");
    const auto welcome = readPacket(peer.fd, &file, &bell);
    readers->setEnabled("viewer", false);
    EXPECT_FALSE(broker.hasParticipant(welcome.at("participant")));
    EXPECT_TRUE(notices.empty());
    EXPECT_TRUE(readers->definitions().empty());
    readers->setEnabled("viewer", true);
    auto replacement = join(socket, file, bell);
    EXPECT_NE(replacement.incarnation, peer.incarnation);
    replacement.send({{"kind", "reader_remove"}, {"id", "viewer"}, {"request_id", "close"}});
    pump();
    EXPECT_EQ(replacement.receive().at("error"), "denied");
    EXPECT_EQ(readers->definitions(), rules);
}

TEST_F(HubReadersTest, RejectsClientDescriptorsAndManagedActions) {
    start();
    uint64_t epoch;
    Fd socket(HubDirectory::connectControl(path, epoch)), file, bell;
    pump();
    Channel pending{socket.get(), epoch, 0};
    pending.send({{"kind", "register"}, {"id", "viewer"}}, {epoll.get()});
    pump();
    EXPECT_THROW(pending.receive(), std::runtime_error);
    EXPECT_TRUE(notices.empty());
    EXPECT_EQ(readers->deadline(), HubReaders::Clock::time_point::max());
    const auto peer = join(socket, file, bell);
    peer.send({{"kind", "action"}, {"body", {{"action", "publish"}}}});
    pump();
    EXPECT_EQ(peer.receive().at("error"), "denied");
    EXPECT_TRUE(live.empty());
    EXPECT_TRUE(publications->catalog().empty());
}
} // namespace
} // namespace agentc::edict::hub
