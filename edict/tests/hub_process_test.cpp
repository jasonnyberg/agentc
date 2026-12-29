// G119: exercise the raw CLI and real independently exec'd services.
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <fcntl.h>
#include <signal.h>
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
    void changeRoot(const std::string& before, const std::string& after) {
        std::ifstream file(base / "root.edict");
        std::string text{std::istreambuf_iterator<char>(file), {}};
        auto pos = text.find(before);
        ASSERT_NE(pos, std::string::npos);
        std::ofstream(base / "root.edict") << text.replace(pos, before.size(), after);
    }
    Json catalog() const { return Json::parse(std::ifstream(base / "hub/catalog.json")); }
};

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
