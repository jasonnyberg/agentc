// SPDX-License-Identifier: LGPL-3.0-or-later
#include "../hub_directory.h"
#include "../hub_transport.h"

#include <gtest/gtest.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using agentc::edict::hub::HubDirectory;
using nlohmann::json;

std::string contents(const fs::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

class HubDirectoryTest : public testing::Test {
protected:
    fs::path base, root;

    void SetUp() override {
        auto pattern = (fs::temp_directory_path() / "agentc-hub-XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        base = pattern;
        root = base / "hub";
    }

    void TearDown() override {
        if (!base.empty()) fs::remove_all(base);
    }

    json catalog() const { return json::parse(contents(root / "catalog.json")); }
};

TEST_F(HubDirectoryTest, IndependentControlRequiresOwnerAndPrivateSocket) {
    using agentc::edict::hub::Fd;
    uint64_t epoch = 0;
    const auto path = root / "control.sock";
    {
        HubDirectory owner(root);
        EXPECT_FALSE(fs::exists(path));
        EXPECT_THROW(HubDirectory::connectControl(root, epoch), std::runtime_error);
        fs::create_symlink(base / "unrelated", path);
        EXPECT_THROW(owner.listenControl(), std::runtime_error);
        EXPECT_TRUE(fs::is_symlink(path));
        fs::remove(path);
        std::ofstream(path) << "untouched";
        EXPECT_THROW(owner.listenControl(), std::runtime_error);
        EXPECT_EQ(contents(path), "untouched");
        fs::remove(path);
        Fd listener(owner.listenControl());
        struct stat st{};
        ASSERT_EQ(stat(path.c_str(), &st), 0);
        EXPECT_TRUE(S_ISSOCK(st.st_mode));
        EXPECT_EQ(st.st_mode & 0777, 0600);
        Fd client(HubDirectory::connectControl(root, epoch));
        EXPECT_EQ(epoch, owner.epoch());
        fs::rename(path, base / "old-socket");
        std::ofstream(path) << "preserve";
    }
    EXPECT_EQ(contents(path), "preserve");
    EXPECT_THROW(HubDirectory::connectControl(root, epoch), std::runtime_error);
}

TEST_F(HubDirectoryTest, IndependentControlRecoversOnlyAnInactiveSocket) {
    using agentc::edict::hub::Fd;
    ASSERT_EXIT({
        HubDirectory owner(root);
        Fd listener(owner.listenControl());
        _exit(0);
    }, testing::ExitedWithCode(0), "");
    ASSERT_TRUE(fs::is_socket(root / "control.sock"));
    uint64_t epoch = 0;
    EXPECT_THROW(HubDirectory::connectControl(root, epoch), std::runtime_error);
    {
        HubDirectory owner(root);
        Fd listener(owner.listenControl());
        Fd client(HubDirectory::connectControl(root, epoch));
        EXPECT_EQ(epoch, 2u);
    }
    EXPECT_FALSE(fs::exists(root / "control.sock"));
}

TEST_F(HubDirectoryTest, IndependentControlPreservesLiveListener) {
    using agentc::edict::hub::Fd;
    HubDirectory owner(root), other(base / "other");
    Fd listener(other.listenControl());
    const auto path = root / "control.sock";
    fs::rename(base / "other/control.sock", path);
    struct stat before{}, after{};
    ASSERT_EQ(stat(path.c_str(), &before), 0);
    EXPECT_THROW(owner.listenControl(), std::runtime_error);
    ASSERT_EQ(stat(path.c_str(), &after), 0);
    EXPECT_EQ(before.st_ino, after.st_ino);
}

TEST_F(HubDirectoryTest, ExclusiveOwnerAndEpoch) {
    struct stat before{}, after{};
    {
        HubDirectory owner(root);
        EXPECT_EQ(owner.epoch(), 1u);
        ASSERT_EQ(::stat((root / "owner.lock").c_str(), &before), 0);
        owner.commit({{"live", "echo"}});
        EXPECT_THROW(HubDirectory{root}, std::system_error);
        EXPECT_EQ(catalog().at("epoch"), 1);
        EXPECT_EQ(catalog().at("state").at("live"), "echo");
    }
    auto previous = catalog();
    const auto stale = root / (".catalog.tmp." + std::to_string(::getpid()) + ".0");
    std::ofstream(stale) << "unfinished";
    HubDirectory next(root);
    EXPECT_EQ(next.epoch(), 2u);
    ASSERT_EQ(::stat((root / "owner.lock").c_str(), &after), 0);
    EXPECT_EQ(before.st_ino, after.st_ino);
    EXPECT_EQ(catalog().at("version"), 1);
    EXPECT_EQ(catalog().at("epoch"), 2);
    EXPECT_GT(catalog().at("revision"), previous.at("revision"));
    EXPECT_TRUE(catalog().at("state").empty());
    EXPECT_EQ(contents(stale), "unfinished");
}

TEST_F(HubDirectoryTest, CommitsReplaceTheCatalogNotTheLockOrOpenReaders) {
    HubDirectory owner(root);
    const auto prior = catalog();
    std::ifstream reader(root / "catalog.json");
    const json state{{"epoch", 999}, {"services", {"echo", "caller"}}};
    owner.commit(state);
    EXPECT_EQ(json::parse(reader), prior);
    EXPECT_EQ(catalog().at("state"), state);
    EXPECT_EQ(catalog().at("epoch"), owner.epoch());
    EXPECT_EQ(catalog().at("revision"), prior.at("revision").get<uint64_t>() + 1);
    EXPECT_THROW(HubDirectory{root}, std::system_error);
}

TEST_F(HubDirectoryTest, RejectsBrokenOrUnsupportedCatalogWithoutReplacingIt) {
    { HubDirectory owner(root); }
    const auto good = contents(root / "catalog.json");
    for (const auto* invalid : {"", "{", "{}", "[]",
        R"({"version":2,"epoch":1,"revision":1,"state":{}})",
        R"({"version":1,"epoch":-1,"revision":1,"state":{}})",
        R"({"version":1,"epoch":1.0,"revision":1,"state":{}})",
        R"({"version":1,"epoch":1,"revision":1,"publication_floor":-1,"state":{}})",
        R"({"version":1,"epoch":1,"revision":1,"publication_floor":"8","state":{}})",
        R"({"version":1,"epoch":1,"epoch":2,"revision":3,"state":{}})",
        R"({"version":1,"epoch":1,"revision":2,"state":{},"topology_receipts":{"a":{"epoch":1,"revision":2,"revision":2}}})",
        R"({"version":1,"epoch":1,"revision":1})",
        R"({"version":1,"epoch":18446744073709551615,"revision":1,"state":{}})",
        R"({"version":1,"epoch":1,"revision":18446744073709551615,"state":{}})"}) {
        SCOPED_TRACE(invalid);
        std::ofstream(root / "catalog.json") << invalid;
        EXPECT_THROW(HubDirectory{root}, std::exception);
        EXPECT_EQ(contents(root / "catalog.json"), invalid);
    }
    std::ofstream(root / "catalog.json") << good;
    EXPECT_EQ(HubDirectory(root).epoch(), 2u);
}

TEST_F(HubDirectoryTest, StaleEpochCannotRollBackTheCatalog) {
    { HubDirectory owner(root); }
    const auto stale = contents(root / "catalog.json");
    {
        HubDirectory next(root);
        auto fd = next.createInbox(4);
        EXPECT_EQ(::write(fd, "old", 3), 3);
        ::close(fd);
    }
    std::ofstream(root / "catalog.json") << stale;
    EXPECT_THROW(HubDirectory{root}, std::exception);
    EXPECT_EQ(contents(root / "catalog.json"), stale);
    EXPECT_EQ(contents(root / "coordination/2/4.slab"), "old");
}

TEST_F(HubDirectoryTest, CommitRefusesReplacedCatalogSymlink) {
    HubDirectory owner(root);
    const auto before = catalog();
    fs::rename(root / "catalog.json", base / "target");
    fs::create_symlink(base / "target", root / "catalog.json");
    EXPECT_THROW(owner.commit({{"status", "failed"}}), std::exception);
    EXPECT_TRUE(fs::is_symlink(root / "catalog.json"));
    EXPECT_EQ(json::parse(contents(base / "target")), before);
    fs::remove(root / "catalog.json");
    fs::rename(base / "target", root / "catalog.json");
    owner.commit({{"status", "ok"}});
    EXPECT_EQ(catalog().at("revision"), before.at("revision").get<uint64_t>() + 1);
}

TEST_F(HubDirectoryTest, ReaderMembershipRetryAfterCommitBeforeAcknowledgment) {
    const auto topology = json::parse(R"({"services":[{"id":"feed"}],"readers":[{"id":"viewer","from":"feed","op":"read"}]})");
    const json remove = {{"action", "reader_remove"}, {"id", "viewer"}, {"request_id", "withdraw"}};
    const auto withdrawn = json::parse(R"({"readers":[],"live":{},"publications":{}})");
    // The fixture supervisor exits before the receipt reaches root Edict.
    ASSERT_EXIT({
        HubDirectory first(root);
        first.installTopology("project", topology);
        first.changeReader(remove, [&] { return withdrawn; });
        ::_exit(0);
    }, testing::ExitedWithCode(0), "");
    const auto committed = catalog();
    EXPECT_EQ(committed.at("version"), 2u);
    EXPECT_EQ(committed.at("state"), withdrawn);
    const auto receipt = committed.at("reader_changes").at(0);
    EXPECT_EQ(receipt.at("revision"), committed.at("revision"));
    EXPECT_EQ(receipt.at("epoch"), 1u);
    EXPECT_FALSE(receipt.contains("participant"));
    EXPECT_FALSE(receipt.contains("incarnation"));
    int calls = 0;
    auto prepare = [&] { ++calls; return withdrawn; };
    {
        HubDirectory second(root);
        EXPECT_THROW(second.changeReader(remove, prepare), std::invalid_argument);
        second.installTopology("project", topology);
        const auto before = catalog();
        EXPECT_EQ(second.readerChanges(), json::array({receipt}));
        EXPECT_EQ(second.changeReader(remove, prepare), receipt);
        auto conflict = remove;
        conflict["action"] = "reader_add";
        EXPECT_THROW(second.changeReader(conflict, prepare), std::runtime_error);
        conflict = remove;
        conflict["id"] = "other";
        EXPECT_THROW(second.changeReader(conflict, prepare), std::runtime_error);
        conflict = remove;
        conflict["from"] = "feed";
        EXPECT_THROW(second.changeReader(conflict, prepare), std::invalid_argument);
        EXPECT_EQ(calls, 0);
        EXPECT_EQ(catalog(), before);
    }
    HubDirectory third(root);
    third.installTopology("other-project", topology);
    EXPECT_TRUE(third.readerChanges().empty());
    EXPECT_EQ(third.changeReader(remove, prepare).at("epoch"), 3u);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(catalog().at("reader_changes").size(), 2u);
}

TEST_F(HubDirectoryTest, ReaderMembershipValidatesCommittedHistoryAndIgnoresOrphans) {
    const auto topology = json::parse(R"({"services":[{"id":"feed"}],"reader_candidates":[{"id":"guest","from":"feed","op":"read"}]})");
    const json add = {{"action", "reader_add"}, {"id", "guest"}, {"request_id", "enable"}};
    const json remove = {{"action", "reader_remove"}, {"id", "guest"}, {"request_id", "disable"}};
    auto prepare = [] { return json::object(); };
    {
        HubDirectory first(root);
        first.installTopology("project", topology);
        const auto before = catalog();
        const auto rev = before.at("revision").get<uint64_t>() + 1;
        std::ofstream(root / "coordination/1" / ("reader-" + std::to_string(rev) + ".json")) << "orphan";
        EXPECT_THROW(first.changeReader(add, prepare), std::system_error);
        EXPECT_EQ(catalog(), before);
    }
    {
        HubDirectory next(root);
        next.installTopology("project", topology);
        EXPECT_TRUE(next.readerChanges().empty());
        next.changeReader(add, prepare);
        next.changeReader(remove, prepare);
    }
    const auto committed = catalog();
    auto check = [&](const json& broken) {
        std::ofstream(root / "catalog.json") << broken.dump();
        EXPECT_THROW(HubDirectory{root}, std::exception);
        EXPECT_EQ(catalog(), broken);
    };
    auto broken = committed;
    broken["reader_changes"].erase(1);
    check(broken);
    broken = committed;
    broken["reader_changes"][1]["request_id"] = "enable";
    check(broken);
    broken = committed;
    broken["reader_changes"][0]["epoch"] = 2.0;
    check(broken);
    broken = committed;
    broken["reader_changes"][1]["id"] = "another";
    check(broken);
    std::ofstream(root / "catalog.json") << committed.dump();
    const auto rev = committed.at("reader_changes").at(1).at("revision").get<uint64_t>();
    const auto file = root / "coordination/2" / ("reader-" + std::to_string(rev) + ".json");
    std::ofstream(file) << "{}";
    EXPECT_THROW(HubDirectory{root}, std::runtime_error);
    fs::remove(file);
    EXPECT_THROW(HubDirectory{root}, std::system_error);
    EXPECT_EQ(catalog(), committed);
}

TEST_F(HubDirectoryTest, TopologyRetryAfterCommitBeforeAcknowledgment) {
    const auto topology = json::parse(R"({"services":[{"id":"echo","entry":"echo.edict"}],"routes":[]})");
    // End the test supervisor after the durable rename and before any
    // response reaches its caller. The retry knows only the original input.
    ASSERT_EXIT({
        HubDirectory first(root);
        first.installTopology("setup-1", topology);
        ::_exit(0);
    }, testing::ExitedWithCode(0), "");
    const auto committed = catalog();
    const auto receipt = committed.at("topology_receipts").at("setup-1");
    EXPECT_EQ(receipt.at("revision"), committed.at("revision"));
    EXPECT_EQ(receipt.at("epoch"), committed.at("epoch"));
    const auto record = root / "coordination/1/topology.json";
    const auto original = contents(record);
    HubDirectory next(root);
    const auto before = catalog();
    const auto ack = next.installTopology("setup-1", topology);
    EXPECT_EQ(ack.at("kind"), "topology_committed");
    EXPECT_EQ(ack.at("request_id"), "setup-1");
    EXPECT_EQ(ack.at("epoch"), receipt.at("epoch"));
    EXPECT_EQ(ack.at("revision"), receipt.at("revision"));
    EXPECT_EQ(next.installTopology("setup-1", topology), ack);
    EXPECT_EQ(catalog(), before);
    EXPECT_TRUE(before.at("state").empty());
    EXPECT_FALSE(fs::exists(root / "applications/echo/definitions/2.json"));
    EXPECT_FALSE(fs::exists(root / "coordination/2/topology.json"));
    EXPECT_EQ(contents(record), original);
    auto changed = topology;
    changed["services"][0]["entry"] = "other.edict";
    EXPECT_THROW(next.installTopology("setup-1", changed), std::runtime_error);
    std::ofstream(root / "applications/echo/definitions/1.json") << "{}";
    EXPECT_THROW(next.installTopology("setup-1", topology), std::runtime_error);
    fs::remove(record);
    EXPECT_THROW(next.installTopology("setup-1", topology), std::system_error);
    EXPECT_EQ(catalog(), before);
}

TEST_F(HubDirectoryTest, TopologyRetryChecksOriginalReceiptRevision) {
    const auto topology = json::parse(R"({"services":[{"id":"echo","entry":"echo.edict"}]})");
    {
        HubDirectory first(root);
        first.installTopology("install", topology);
        first.commit({{"status", "stopped"}});
    }
    // A different, otherwise valid revision must not be acknowledged as the
    // original installation, even when the declaration bytes are unchanged.
    auto doc = catalog();
    doc["topology_receipts"]["install"]["revision"] = doc.at("revision");
    std::ofstream(root / "catalog.json") << doc.dump();
    HubDirectory next(root);
    const auto before = catalog();
    EXPECT_THROW(next.installTopology("install", topology), std::runtime_error);
    EXPECT_EQ(catalog(), before);
}

TEST_F(HubDirectoryTest, TopologyNeverAdoptsAnUncommittedDefinition) {
    const auto topology = json::parse(R"({"services":[{"id":"echo","entry":"new.edict"}]})");
    ASSERT_EXIT({
        HubDirectory first(root);
        first.define("echo", {{"entry", "old.edict"}});
        ::_exit(0);
    }, testing::ExitedWithCode(0), "");
    HubDirectory next(root);
    EXPECT_TRUE(catalog().at("topology_receipts").empty());
    EXPECT_EQ(next.installTopology("setup-1", topology).at("epoch"), 2u);
    const auto definitions = root / "applications/echo/definitions";
    EXPECT_EQ(json::parse(contents(definitions / "1.json")).at("entry"), "old.edict");
    EXPECT_EQ(json::parse(contents(definitions / "2.json")).at("entry"), "new.edict");
}

TEST_F(HubDirectoryTest, RejectsInconsistentTopologyReceiptsBeforeAdvancingEpoch) {
    {
        HubDirectory first(root);
        first.installTopology("install", json::parse(R"({"services":[{"id":"echo"}]})"));
    }
    const auto good = catalog();
    const auto path = root / "catalog.json";
    for (const auto* receipts : {R"([])", R"({"bad/id":{"epoch":1,"revision":2}})",
           R"({"install":{"epoch":1.0,"revision":2}})", R"({"install":{"epoch":2,"revision":2}})",
           R"({"install":{"epoch":1,"revision":3}})", R"({"install":{"epoch":1,"revision":1}})",
           R"({"install":{"epoch":1,"revision":2},"again":{"epoch":1,"revision":2}})"}) {
        SCOPED_TRACE(receipts);
        auto doc = good;
        doc["topology_receipts"] = json::parse(receipts);
        std::ofstream(path) << doc.dump();
        ASSERT_THROW(HubDirectory{root}, std::exception);
        EXPECT_EQ(catalog(), doc);
    }
    std::ofstream(path) << good.dump();
    EXPECT_EQ(HubDirectory(root).epoch(), 2u);
}

TEST_F(HubDirectoryTest, CrashPreservesHighestVersionButNotLiveOffers) {
    EXPECT_EXIT({
        HubDirectory owner(root);
        owner.writePublicationManifest(1, 42, "first");
        owner.writePublicationManifest(2, 11, "late");
        owner.commit({{"publications", {{"1", {{"version", 42}}}}}});
        ::_exit(0);
    }, testing::ExitedWithCode(0), "");
    {
        HubDirectory next(root);
        EXPECT_EQ(next.publicationFloor(), 42u);
        EXPECT_TRUE(catalog().at("state").empty());
        EXPECT_EQ(catalog().at("publication_floor"), 42u);
    }
    EXPECT_EQ(HubDirectory(root).publicationFloor(), 42u);
}

TEST_F(HubDirectoryTest, CrashLeavesOldSlabsAndDefinitionsIntact) {
    const auto app = root / "applications/echo";
    const auto slab = root / "coordination/1/7.slab";
    const json definition{{"entry", "echo.edict"}};
    EXPECT_EXIT({
        HubDirectory owner(root);
        owner.define("echo", definition);
        int fd = owner.createInbox(7);
        ::_exit(::write(fd, "old", 3) == 3 ? 0 : 1);
    }, testing::ExitedWithCode(0), "");
    std::ofstream(app / "state/snapshot") << "saved";
    HubDirectory next(root);
    ASSERT_EQ(next.epoch(), 2u);
    next.define("echo", {{"entry", "new.edict"}});
    EXPECT_THROW(next.define("echo", definition), std::system_error);
    EXPECT_EQ(json::parse(contents(app / "definitions/1.json")), definition);
    EXPECT_EQ(json::parse(contents(app / "definitions/2.json")).at("entry"), "new.edict");
    EXPECT_EQ(contents(app / "state/snapshot"), "saved");
    int fd = next.createInbox(7);
    EXPECT_EQ(::fcntl(fd, F_GETFL) & O_ACCMODE, O_RDWR);
    EXPECT_EQ(::fcntl(fd, F_GETFD), FD_CLOEXEC);
    EXPECT_EQ(fs::file_size(root / "coordination/2/7.slab"), 0u);
    EXPECT_EQ(::write(fd, "new", 3), 3);
    ::close(fd);
    EXPECT_THROW(next.createInbox(7), std::system_error);
    EXPECT_EQ(contents(slab), "old");
    EXPECT_EQ(contents(root / "coordination/2/7.slab"), "new");
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        struct stat st{};
        ASSERT_EQ(::stat(entry.path().c_str(), &st), 0);
        if (entry.path() != app / "state/snapshot") {
            EXPECT_EQ(st.st_mode & 0777, entry.is_directory() ? 0700u : 0600u) << entry.path();
        }
    }
}

TEST_F(HubDirectoryTest, StateLockFencesReplacementAcrossOwnerRestart) {
    int writer;
    {
        HubDirectory owner(root);
        EXPECT_THROW(HubDirectory::lockState(root, "missing"), std::exception);
        owner.define("echo", json::object());
        writer = HubDirectory::lockState(root, "echo");
        EXPECT_EQ(::fcntl(writer, F_GETFD), FD_CLOEXEC);
    }
    HubDirectory next(root);
    next.define("echo", json::object());
    EXPECT_THROW(HubDirectory::lockState(root, "echo"), std::system_error);
    next.define("other", json::object());
    ::close(HubDirectory::lockState(root, "other"));
    ::close(writer);
    EXPECT_THROW(HubDirectory::lockState(root, "echo", 1), std::runtime_error);
    ::close(HubDirectory::lockState(root, "echo", next.epoch()));
}

TEST_F(HubDirectoryTest, RejectsUnsafeApplicationIdsAndPaths) {
    HubDirectory owner(root);
    EXPECT_TRUE(HubDirectory::validId("echo-1.v2_test"));
    for (const std::string& id : std::initializer_list<std::string>{
            "", ".", "..", "../other", "/absolute", "a/b", "a\\b", "two words",
            std::string("echo\0bad", 8), std::string(256, 'x')}) {
        EXPECT_FALSE(HubDirectory::validId(id));
        EXPECT_THROW(owner.define(id, json::object()), std::exception);
        EXPECT_THROW(HubDirectory::lockState(root, id), std::exception);
    }
    EXPECT_THROW(HubDirectory{root / "../escape"}, std::exception);
    EXPECT_FALSE(fs::exists(base / "escape"));
    fs::create_directory_symlink(root, base / "link");
    EXPECT_THROW(HubDirectory{base / "link/sub"}, std::exception);
    EXPECT_FALSE(fs::exists(root / "sub"));
}

TEST_F(HubDirectoryTest, RejectsLoosePermissionsAndNonRegularFiles) {
    ASSERT_EQ(::mkdir(root.c_str(), 0700), 0);
    ASSERT_EQ(::chmod(root.c_str(), 0755), 0);
    EXPECT_THROW(HubDirectory{root}, std::exception);
    ASSERT_EQ(::chmod(root.c_str(), 0700), 0);
    ASSERT_EQ(::mkfifo((root / "catalog.json").c_str(), 0600), 0);
    EXPECT_THROW(HubDirectory{root}, std::exception);
    fs::remove(root / "catalog.json");
    { HubDirectory owner(root); }
    ASSERT_EQ(::chmod((root / "owner.lock").c_str(), 0644), 0);
    EXPECT_THROW(HubDirectory{root}, std::exception);
    ASSERT_EQ(::chmod((root / "owner.lock").c_str(), 0600), 0);
    ASSERT_EQ(::chmod((root / "applications").c_str(), 0755), 0);
    EXPECT_THROW(HubDirectory{root}, std::exception);
}

TEST_F(HubDirectoryTest, RejectsSymlinksAtHubAndApplicationBoundaries) {
    fs::create_directory_symlink(base, root);
    EXPECT_THROW(HubDirectory{root}, std::exception);
    fs::remove(root);
    ASSERT_EQ(::mkdir(root.c_str(), 0700), 0);
    for (const auto* file : {"owner.lock", "catalog.json", "applications", "coordination"}) {
        fs::create_symlink(base, root / file);
        EXPECT_THROW(HubDirectory{root}, std::exception) << file;
        fs::remove(root / file);
    }
    HubDirectory owner(root);
    const auto app = root / "applications/echo";
    fs::create_directory_symlink(base, app);
    EXPECT_THROW(owner.define("echo", json::object()), std::exception);
    fs::remove(app);
    owner.define("echo", json::object());
    fs::remove(app / "state.lock");
    fs::create_symlink(root / "catalog.json", app / "state.lock");
    EXPECT_THROW(HubDirectory::lockState(root, "echo"), std::exception);
    EXPECT_FALSE(fs::exists(base / "state"));
}

} // namespace
