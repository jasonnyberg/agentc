// G119: exercise the raw CLI and real independently exec'd services.
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include "../hub_directory.h"
#include "../hub_payload.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

class HubProcessTest : public testing::Test {
protected:
    fs::path base;
    std::vector<Json> trace;

    void SetUp() override {
        auto pattern = (fs::temp_directory_path() / "edict-hub-XXXXXX").string();
        ASSERT_NE(mkdtemp(pattern.data()), nullptr);
        base = pattern;
    }
    void TearDown() override {
        if (!base.empty()) fs::remove_all(base);
    }
    int runHub(int output = -1, bool ignoreChildren = false) {
        const auto root = base / "root.edict";
        const auto hub = base / "hub";
        const auto log = base / "trace";
        auto pid = fork();
        if (pid < 0) return -1;
        if (!pid) {
            if (output >= 0) {
                if (dup2(output, STDOUT_FILENO) < 0) _exit(126);
            } else if (!freopen(log.c_str(), "w", stdout)) _exit(126);
            if (ignoreChildren) {
                // Bypass timeout: its own child supervision may reset SIGCHLD.
                if (signal(SIGCHLD, SIG_IGN) == SIG_ERR) _exit(126);
                alarm(12);
                execl(TEST_EDICT_BIN_DIR "/edict", "edict", "--hub", hub.c_str(), root.c_str(),
                      static_cast<char*>(nullptr));
                _exit(127);
            }
            execlp("timeout", "timeout", "-k", "1", "12", TEST_EDICT_BIN_DIR "/edict",
                   "--hub", hub.c_str(), root.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return -1;
        trace.clear();
        std::ifstream lines(log);
        for (std::string line; std::getline(lines, line);) trace.push_back(Json::parse(line));
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    std::vector<Json> events(const std::string& kind) const {
        std::vector<Json> result;
        for (const auto& item : trace) if (item.at("kind") == kind) result.push_back(item);
        return result;
    }
    void demo() {
        for (auto name : {"root.edict", "echo.edict", "requester.edict"}) {
            fs::copy_file(fs::path(TEST_EDICT_SOURCE_DIR) / "../demo/hub" / name, base / name);
        }
    }
    void publicationDemo() {
        auto source = fs::path(TEST_EDICT_SOURCE_DIR) / "../demo/hub";
        fs::copy_file(source / "publication.edict", base / "root.edict");
        for (auto name : {"producer.edict", "reader.edict"}) fs::copy_file(source / name, base / name);
    }
    void changeRoot(const std::string& before, const std::string& after) {
        std::ifstream file(base / "root.edict");
        std::string text{std::istreambuf_iterator<char>(file), {}};
        auto pos = text.find(before);
        ASSERT_NE(pos, std::string::npos);
        std::ofstream(base / "root.edict") << text.replace(pos, before.size(), after);
    }
    Json catalog() const { return Json::parse(std::ifstream(base / "hub/catalog.json")); }
};

TEST_F(HubProcessTest, MappedReaderSeesProducerBacking) {
    publicationDemo();
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    auto published = events("published"), mapped = events("mapped");
    ASSERT_EQ(published.size(), 1u);
    ASSERT_EQ(mapped.size(), 1u);
    EXPECT_NE(published[0].at("pid"), mapped[0].at("pid"));
    EXPECT_EQ(published[0].at("size"), 262144);
    for (auto key : {"dev", "ino", "size", "layer", "version"})
        EXPECT_EQ(published[0].at(key), mapped[0].at(key)) << key;
    EXPECT_EQ(events("released").size(), 1u);
    EXPECT_TRUE(events("route").empty());
    ASSERT_EQ(events("complete").size(), 1u);
    EXPECT_EQ(events("complete").front().at("payload"), "262144:ABCDEFGH");
    EXPECT_TRUE(catalog().at("state").at("publications").empty());
    EXPECT_LT(Json(trace).dump().size(), 4096u);
}

TEST_F(HubProcessTest, PublicationReplacementAcrossRestarts) {
    const auto source = fs::path(TEST_EDICT_SOURCE_DIR) / "../demo/hub";
    fs::copy_file(source / "replacement.edict", base / "root.edict");
    for (auto name : {"replace_producer.edict", "pin_reader.edict"}) fs::copy_file(source / name, base / name);
    uint64_t floor = 0;
    for (unsigned epoch : {1u, 2u}) {
        ASSERT_EQ(runHub(), 0) << Json(trace).dump();
        const auto published = events("published"), mapped = events("mapped"), released = events("released");
        ASSERT_EQ(published.size(), 2u);
        ASSERT_EQ(mapped.size(), 2u);
        ASSERT_EQ(released.size(), 2u);
        std::vector<std::string> order;
        for (const auto& event : trace) {
            const auto kind = event.at("kind").get<std::string>();
            if (kind == "published" || kind == "mapped" || kind == "released") order.push_back(kind);
        }
        EXPECT_EQ(order, (std::vector<std::string>{"published", "mapped", "published", "mapped", "released", "released"}));
        EXPECT_EQ(published[0].at("layer"), published[1].at("layer"));
        EXPECT_NE(published[0].at("ino"), published[1].at("ino"));
        EXPECT_EQ(mapped[0].at("pid"), mapped[1].at("pid"));
        for (size_t i : {0u, 1u}) {
            EXPECT_NE(published[i].at("pid"), mapped[i].at("pid"));
            for (auto key : {"layer", "version", "ino", "dev", "size"})
                EXPECT_EQ(published[i].at(key), mapped[i].at(key)) << key;
            EXPECT_EQ(released[i].at("version"), mapped[i].at("version"));
            EXPECT_GT(mapped[i].at("version").get<uint64_t>(), floor);
            floor = mapped[i].at("version");
        }
        ASSERT_EQ(events("complete").size(), 1u);
        EXPECT_EQ(events("complete").front().at("payload"), "AAAA|BBBB");
        const auto doc = catalog();
        EXPECT_EQ(doc.at("epoch"), epoch);
        EXPECT_TRUE(doc.at("state").at("publications").empty());
        EXPECT_EQ(doc.at("publication_floor"), floor);
    }
}

TEST_F(HubProcessTest, ReplacementRequiresPublicationPermission) {
    publicationDemo();
    changeRoot(R"("publication":true)", R"("replace":true)");
    EXPECT_EQ(runHub(), 1);
    EXPECT_TRUE(events("ready").empty());
    EXPECT_TRUE(events("published").empty());
}

TEST_F(HubProcessTest, PublicationBurstResumesAfterStagingGrant) {
    // Hold all five requests behind the START barrier. The fifth must stay
    // in the inbox until one of the first four staging requests is answered.
    using namespace agentc::edict::hub;
    namespace r = agentc::root1;
    HubDirectory dir(base.string());
    dir.define("producer", Json::object());
    Fd file(dir.createInbox(1));
    auto slab = r::CoordinationSlab::createFromFd(file.get(), true);
    slab->header().epoch.store(dir.epoch());
    r::Root1ResourceBroker broker;
    auto id = broker.registerRemoteParticipant(*slab);
    auto* slot = slab->findParticipantSlot(id);
    ASSERT_NE(slot, nullptr);
    int sockets[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets), 0);
    Fd parent(sockets[0]), child(sockets[1]);
    auto pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        alarm(10);
        if (dup2(child.get(), kChildChannel) < 0 || fcntl(kChildChannel, F_SETFD, 0) < 0) _exit(126);
        execl(TEST_EDICT_BIN_DIR "/edict", "edict", "--hub-child", static_cast<char*>(nullptr));
        _exit(127);
    }
    child.reset();
    struct Cleanup {
        pid_t pid;
        ~Cleanup() {
            if (pid > 0) {
                kill(pid, SIGKILL);
                while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
        }
    } cleanup{pid};
    Channel channel{parent.get(), 0, 0};
    auto receive = [&] {
        pollfd ready{parent.get(), POLLIN, 0};
        if (poll(&ready, 1, 3000) != 1) throw std::runtime_error("child timed out");
        return channel.receive();
    };
    ASSERT_EQ(receive().at("kind"), "hello");
    channel.epoch = dir.epoch();
    channel.incarnation = 1;
    const auto source = R"(
        [ {"action":"none"} ] @on.start
        [ {"action":"publish","to":"reader","op":"sample","payload":"data"} ] @on.message
        [ {"action":"none"} ] @on.stop
    )";
    channel.send({{"kind", "welcome"}, {"id", "producer"}, {"directory", base.string()}, {"source", source},
                  {"input", Json::object()}, {"participant", id}, {"generation", slot->generation.load()}},
                 {file.get(), broker.participantEventFd(id)});
    ASSERT_EQ(receive().at("kind"), "ready");
    for (unsigned i = 1; i <= 5; ++i) {
        r::MailboxDescriptor d;
        d.sequence = i;
        ASSERT_TRUE(encodeMessage(d, 42, "sender", "trigger", "", false));
        ASSERT_TRUE(broker.sendMailboxDescriptor(id, d));
    }
    channel.send({{"kind", "start"}});
    for (unsigned i = 1; i <= 4; ++i) ASSERT_EQ(receive().at("request"), i);
    Fd staging(createPayload(4));
    channel.send({{"kind", "stage"}, {"request", 1}, {"layer", 1}, {"publication", 1}}, {staging.get()});
    auto commit = receive();
    ASSERT_EQ(commit.at("kind"), "publish");
    Fd reader(sealPayload(staging.get(), commit.at("metadata")));
    EXPECT_EQ(PayloadView(reader.get(), commit.at("metadata")).slice(0, 4), "data");
    ASSERT_EQ(receive().at("kind"), "reserve");
    EXPECT_TRUE(slot->mailbox.empty());
    channel.send({{"kind", "stop"}});
    ASSERT_EQ(receive().at("kind"), "stopped");
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    cleanup.pid = -1;
    EXPECT_EQ(status, 0);
    broker.detachRemoteParticipant(id);
}

TEST_F(HubProcessTest, InlineGrantDoesNotAuthorizePublication) {
    publicationDemo();
    changeRoot("\"publication\":true", "\"publication\":false");
    EXPECT_EQ(runHub(), 1);
    ASSERT_EQ(events("error").size(), 1u);
    EXPECT_EQ(events("error").front().at("payload"), "denied");
    EXPECT_TRUE(events("published").empty());
    EXPECT_TRUE(events("mapped").empty());
}

TEST_F(HubProcessTest, RootRoutesTwoEdictServices) {
    demo();
    ASSERT_EQ(runHub(), 0);
    auto ready = events("ready");
    ASSERT_EQ(ready.size(), 2u);
    EXPECT_NE(ready[0]["pid"], ready[1]["pid"]);
    EXPECT_NE(ready[0]["incarnation"], ready[1]["incarnation"]);
    auto routes = events("route");
    ASSERT_EQ(routes.size(), 4u);
    for (size_t i : {0u, 2u}) {
        EXPECT_EQ(routes[i]["from"], "requester");
        EXPECT_EQ(routes[i]["to"], "echo");
        EXPECT_EQ(routes[i+1]["from"], "echo");
        EXPECT_EQ(routes[i+1]["to"], "requester");
        EXPECT_EQ(routes[i]["correlation"], routes[i+1]["correlation"]);
    }
    EXPECT_NE(routes[0]["correlation"], routes[2]["correlation"]);
    const auto completed = events("complete");
    ASSERT_EQ(completed.size(), 1u);
    const auto result = completed.front().at("payload").get<std::string>();
    EXPECT_EQ(result, "ack:red:1|ack:blue:2");
    EXPECT_EQ(events("reaped").size(), 2u);
    EXPECT_TRUE(catalog().at("state").at("live").empty());
    EXPECT_EQ(catalog().at("state").at("status"), "stopped");
}

TEST_F(HubProcessTest, FailedBootstrapDoesNotLeaveLiveBindings) {
    demo();
    std::ofstream(base / "echo.edict") << "[unclosed";
    EXPECT_EQ(runHub(), 1);
    EXPECT_TRUE(events("route").empty());
    EXPECT_TRUE(catalog().at("state").at("live").empty());
    EXPECT_EQ(events("reaped").size(), 2u);
}

TEST_F(HubProcessTest, OnlyDeclaredRoutesReachInbox) {
    demo();
    changeRoot(R"([{"from":"requester", "to":"echo", "op":"echo", "reply":true}])", "[]");
    EXPECT_EQ(runHub(), 1);
    ASSERT_EQ(events("error").size(), 1u);
    EXPECT_EQ(events("error").front().at("payload"), "denied");
    EXPECT_TRUE(events("route").empty());
    EXPECT_EQ(events("reaped").size(), 2u);
}

TEST_F(HubProcessTest, OversizeIsNotSilentlyTruncated) {
    demo();
    changeRoot("red\"", std::string(128, 'x') + "\"");
    EXPECT_EQ(runHub(), 1);
    ASSERT_EQ(events("error").size(), 1u);
    EXPECT_EQ(events("error").front().at("payload"), "needs_publication");
    EXPECT_TRUE(events("route").empty());
}

TEST_F(HubProcessTest, ThirdServiceAndSeedChangeNeedOnlyEdict) {
    demo();
    changeRoot("\"services\": [", R"("services": [{"id":"observer","entry":"observer.edict","input":{"v":"test"}},)");
    changeRoot("\"ack\"", "\"received\"");
    std::ofstream(base / "observer.edict") << R"(
        [ {"action":"none"} ] @on.start
        [ {"action":"none"} ] @on.stop
    )";
    ASSERT_EQ(runHub(), 0);
    EXPECT_EQ(events("ready").size(), 3u);
    EXPECT_EQ(events("reaped").size(), 3u);
    ASSERT_EQ(events("complete").size(), 1u);
    EXPECT_EQ(events("complete").front().at("payload"), "received:red:1|received:blue:2");
}

TEST_F(HubProcessTest, InheritedIgnoredSigchldDoesNotAutoReap) {
    demo();
    ASSERT_EQ(runHub(-1, true), 0) << Json(trace).dump();
    auto exits = events("reaped");
    ASSERT_EQ(exits.size(), 2u);
    for (const auto& child : exits) EXPECT_EQ(child.at("status"), 0);
}

TEST_F(HubProcessTest, BrokenOrFullTraceDoesNotBlockSupervision) {
    demo();
    int fds[2];
    ASSERT_EQ(pipe2(fds, O_CLOEXEC | O_NONBLOCK), 0);
    char block[4096]{};
    while (write(fds[1], block, sizeof block) > 0) {}
    ASSERT_EQ(errno, EAGAIN);
    ASSERT_EQ(fcntl(fds[1], F_SETFL, O_WRONLY), 0);
    EXPECT_EQ(runHub(fds[1]), 0);
    close(fds[0]);
    EXPECT_EQ(runHub(fds[1]), 0);
    close(fds[1]);
    EXPECT_EQ(catalog().at("state").at("status"), "stopped");
}

TEST_F(HubProcessTest, FailedStopIsNotCleanShutdown) {
    demo();
    std::ofstream(base / "requester.edict") << R"(
        [ {"action":"complete","payload":"ok"} ] @on.start
        [ {"action":"fail","payload":"shutdown_failed"} ] @on.stop
    )";
    EXPECT_EQ(runHub(), 1);
    EXPECT_EQ(catalog().at("state").at("status"), "failed");
    EXPECT_EQ(events("reaped").size(), 2u);
}

TEST_F(HubProcessTest, StopDuringReplacement) {
    demo();
    changeRoot(R"({"action":"fail","payload":"service_exit"})", R"({"action":"restart"})");
    std::ofstream(base / "echo.edict") << R"(
        [ {"action":"none"} ] @on.start
        [ undefined_word ] @on.message
        [ {"action":"none"} ] @on.stop
    )";
    std::ofstream(base / "requester.edict") << R"(
        [ {"action":"send","to":"echo","op":"echo","payload":"test"} ] @on.start
        [ {"action":"complete","payload":"done"} ] @on.error
        [ {"action":"none"} ] @on.stop
    )";
    EXPECT_EQ(runHub(), 0) << Json(trace).dump();
    EXPECT_EQ(events("reaped").size(), 3u);
    EXPECT_EQ(catalog().at("state").at("status"), "stopped");
}

TEST_F(HubProcessTest, ReapAndReplace) {
    // Each echo incarnation wakes the requester, whose private state survives
    // the first echo failing in the middle of a request.
    std::ofstream(base / "root.edict") << R"(
        [{"services":[{"id":"echo","entry":"echo.edict"},{"id":"requester","entry":"requester.edict"}],
          "routes":[{"from":"echo","to":"requester","op":"wake"},
                    {"from":"requester","to":"echo","op":"ask","reply":true}]}] from_json! @topology
        [ {"action":"start"} ] @on.ready
        [ {"action":"restart"} ] @on.exit
        [ {"action":"stop"} ] @on.complete
    )";
    std::ofstream(base / "requester.edict") << R"(
        "" @workspace.retry
        [ {"action":"none"} ] @on.start
        [ {"action":"none"} ] @on.stop
        [ {"action":"none"} ] @on.error
        [ workspace.retry test &
            {"action":"send","to":"echo","op":"ask","payload":"again"}
          | workspace < "yes" /@retry > /
            {"action":"send","to":"echo","op":"ask","payload":""}
        ] @on.message
        [ {"action":"complete"} @out event.payload @out.payload out ] @on.reply
    )";
    std::ofstream(base / "echo.edict") << R"(
        [ {"action":"send","to":"requester","op":"wake"} ] @on.start
        [ event.payload test & {"action":"reply","payload":"recovered"} | undefined_word ] @on.message
        [ {"action":"none"} ] @on.stop
    )";
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    EXPECT_EQ(events("ready").size(), 3u);
    EXPECT_EQ(events("reaped").size(), 3u);
    auto routed = events("route");
    ASSERT_EQ(routed.size(), 5u);
    EXPECT_NE(routed[1]["incarnation"], routed[3]["incarnation"]);
    EXPECT_NE(routed[1]["correlation"], routed[3]["correlation"]);
    EXPECT_EQ(routed[3]["correlation"], routed[4]["correlation"]);
    ASSERT_EQ(events("error").size(), 1u);
    EXPECT_EQ(events("error").front().at("payload"), "peer_lost");
    ASSERT_EQ(events("complete").size(), 1u);
    EXPECT_EQ(events("complete").front().at("payload"), "recovered");
}
} // namespace
