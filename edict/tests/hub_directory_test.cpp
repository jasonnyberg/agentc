// SPDX-License-Identifier: LGPL-3.0-or-later
#include "../hub_directory.h"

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
    ::close(HubDirectory::lockState(root, "echo"));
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
