// G119: exercise the raw CLI and real independently exec'd services.
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include "../hub_directory.h"
#include "../hub_payload.h"
#include "../hub_program.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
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
    int runHub(int output = -1, bool ignoreChildren = false, bool timing = false) {
        const auto root = base / "root.edict";
        const auto hub = base / "hub";
        const auto log = base / "trace";
        auto pid = fork();
        if (pid < 0) return -1;
        if (!pid) {
            if (output >= 0) {
                if (dup2(output, STDOUT_FILENO) < 0) _exit(126);
            } else if (!freopen(log.c_str(), "w", stdout)) _exit(126);
            if (timing) setenv("AGENTC_HUB_TIMING", "1", 1);
            else unsetenv("AGENTC_HUB_TIMING");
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
    void resourceDemo() {
        const auto source = fs::path(TEST_EDICT_SOURCE_DIR) / "../demo/hub";
        fs::copy_file(source / "resources.edict", base / "root.edict");
        for (auto name : {"holder.edict", "waiter.edict"}) fs::copy_file(source / name, base / name);
    }
    void changeRoot(const std::string& before, const std::string& after) {
        std::ifstream file(base / "root.edict");
        std::string text{std::istreambuf_iterator<char>(file), {}};
        auto pos = text.find(before);
        ASSERT_NE(pos, std::string::npos);
        std::ofstream(base / "root.edict") << text.replace(pos, before.size(), after);
    }
    Json catalog() const { return Json::parse(std::ifstream(base / "hub/catalog.json")); }
    template<class Exercise> void interact(const fs::path& root, Exercise exercise);
    void exerciseBackpressure(bool drain);
};

template<class Exercise>
void HubProcessTest::interact(const fs::path& root, Exercise exercise) {
    using agentc::edict::hub::Fd;
    trace.clear();
    const auto hub = base / "hub";
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    Fd reader(pair[0]), writer(pair[1]);
    const auto pid = fork();
    ASSERT_GE(pid, 0);
    if (!pid) {
        alarm(15);
        if (setpgid(0, 0) || dup2(writer.get(), STDOUT_FILENO) < 0) _exit(126);
        execl(TEST_EDICT_BIN_DIR "/edict", "edict", "--hub", hub.c_str(), root.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    struct Cleanup {
        pid_t pid;
        ~Cleanup() {
            if (pid <= 0) return;
            kill(-pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
    } cleanup{pid};
    writer.reset();
    size_t ready = 0, reaped = 0;
    auto next = [&] {
        pollfd fd{reader.get(), POLLIN, 0};
        char line[4096];
        if (poll(&fd, 1, 3000) != 1) throw std::runtime_error("hub trace timed out");
        const auto n = recv(reader.get(), line, sizeof(line), MSG_DONTWAIT);
        if (n <= 0) throw std::runtime_error("hub trace closed");
        trace.push_back(Json::parse(line, line + n));
        const auto kind = trace.back().at("kind").get<std::string>();
        if (kind == "ready") ++ready;
        if (kind == "reaped") ++reaped;
        return kind;
    };
    auto client = [&](const char* mode, const char* name, int expected) {
        const auto output = base / "client.json";
        const auto worker = fork();
        if (worker < 0) throw std::runtime_error("fork client");
        if (!worker) {
            alarm(8);
            if (!freopen(output.c_str(), "w", stdout)) _exit(126);
            execl(TEST_EDICT_BIN_DIR "/edict", "edict", mode, hub.c_str(), name, static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        while (waitpid(worker, &status, 0) < 0) if (errno != EINTR) throw std::runtime_error("wait client");
        EXPECT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), expected);
        return Json::parse(std::ifstream(output));
    };
    exercise(next, client, pid);
    if (HasFatalFailure()) return;
    ASSERT_GT(ready, 0u);
    for (unsigned i = 0; reaped < ready; ++i) {
        ASSERT_LT(i, 32u);
        next();
    }
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    cleanup.pid = -1;
    EXPECT_EQ(status, 0);
    EXPECT_FALSE(fs::exists(hub / "control.sock"));
    const auto doc = catalog();
    EXPECT_EQ(doc.at("state").at("status"), "stopped");
    EXPECT_TRUE(doc.at("state").at("live").empty());
    EXPECT_TRUE(doc.at("state").at("publications").empty());
}

TEST_F(HubProcessTest, IndependentJoin) {
    const auto root = fs::path(TEST_EDICT_SOURCE_DIR) / "../demo/hub/independent.edict";
    const auto hub = base / "hub";
    Json first, second;
    interact(root, [&](auto& next, auto& client, pid_t) {
        ASSERT_EQ(next(), "ready");
        ASSERT_EQ(next(), "listening");
        ASSERT_TRUE(fs::is_socket(hub / "control.sock"));
        EXPECT_EQ(client("--hub-status", nullptr, 0).at("epoch"), 1u);
        EXPECT_EQ(client("--hub-join", "feed", 1).at("error"), "denied");
        EXPECT_EQ(client("--hub-join", "unknown", 1).at("error"), "denied");
        // Keep an admitted but not yet ready reader open. It cannot monopolize
        // the pump, register twice, or use the managed service action protocol.
        using namespace agentc::edict::hub;
        uint64_t epoch = 0;
        Fd connection(HubDirectory::connectControl(hub, epoch)), inbox, bell;
        Channel peer{connection.get(), epoch, 0};
        pollfd sock{connection.get(), POLLIN, 0};
        peer.send({{"kind", "register"}, {"id", "viewer"}});
        ASSERT_EQ(poll(&sock, 1, 2000), 1);
        const auto accepted = peer.receive();
        ASSERT_EQ(accepted.at("kind"), "accepted");
        peer.incarnation = accepted.at("binding");
        ASSERT_EQ(poll(&sock, 1, 2000), 1);
        const auto welcome = readPacket(peer.fd, &inbox, &bell);
        EXPECT_FALSE(welcome.contains("source"));
        EXPECT_FALSE(welcome.contains("input"));
        EXPECT_EQ(welcome.at("incarnation"), peer.incarnation);
        EXPECT_EQ(client("--hub-join", "viewer", 1).at("error"), "busy");
        EXPECT_EQ(client("--hub-status", nullptr, 0).at("active_readers"), 0u);
        peer.send({{"kind", "action"}, {"body", {{"action", "complete"}}}});
        ASSERT_EQ(poll(&sock, 1, 2000), 1);
        EXPECT_EQ(peer.receive().at("kind"), "error");
        first = client("--hub-join", "viewer", 0);
        EXPECT_EQ(client("--hub-status", nullptr, 0).at("active_readers"), 0u);
        second = client("--hub-join", "viewer", 0);
    });
    if (HasFatalFailure()) return;
    EXPECT_EQ(first.at("epoch"), second.at("epoch"));
    EXPECT_NE(first.at("incarnation"), second.at("incarnation"));
    EXPECT_NE(first.at("participant"), second.at("participant"));
    EXPECT_NE(first.at("publication"), second.at("publication"));
    const auto published = events("published");
    ASSERT_EQ(published.size(), 2u);
    size_t index = 0;
    for (const auto& result : {first, second}) {
        const auto& source = published[index++];
        EXPECT_EQ(result.at("size"), 262144u);
        EXPECT_EQ(result.at("tail"), "ABCDEFGH");
        EXPECT_EQ(result.at("ino"), source.at("ino"));
        EXPECT_EQ(result.at("dev"), source.at("dev"));
        EXPECT_EQ(result.at("publication"), source.at("version"));
    }
    EXPECT_EQ(events("ready").size(), 1u);
    EXPECT_EQ(events("joined").size(), 2u);
    EXPECT_EQ(events("left").size(), 2u);
}

TEST_F(HubProcessTest, ReaderMembershipWithdrawsActiveOfferAndFencesRetry) {
    using namespace agentc::edict::hub;
    const auto root = fs::path(TEST_EDICT_SOURCE_DIR) / "../demo/hub/membership.edict";
    std::vector<Json> receipts;
    for (unsigned launch : {1, 2}) {
        interact(root, [&](auto& next, auto& client, pid_t) {
            auto until = [&](const char* kind) {
                while (next() != kind) ASSERT_LT(trace.size(), 32u);
            };
            until("reader_committed");
            EXPECT_EQ(trace.back().at("operation"), "reader_add");
            Fd connection, inbox, bell;
            if (launch == 1) {
                EXPECT_EQ(client("--hub-join", "guest", 0).at("kind"), "read");
                until("left");
                uint64_t epoch;
                connection.reset(HubDirectory::connectControl(base / "hub", epoch));
                Channel peer{connection.get(), epoch, 0};
                pollfd fd{peer.fd, POLLIN, 0};
                peer.send({{"kind", "register"}, {"id", "guest"}});
                ASSERT_EQ(poll(&fd, 1, 2000), 1);
                peer.incarnation = peer.receive().at("binding");
                ASSERT_EQ(poll(&fd, 1, 2000), 1);
                readPacket(peer.fd, &inbox, &bell);
                peer.send({{"kind", "ready"}});
                until("published");
                ASSERT_TRUE(catalog().at("state").at("live").contains("guest"));
                ASSERT_EQ(catalog().at("state").at("publications").size(), 1u);
            } else {
                // Repeating the original add after removal is a receipt lookup.
                EXPECT_EQ(client("--hub-join", "guest", 1).at("error"), "denied");
            }
            EXPECT_EQ(client("--hub-join", "viewer", 0).at("epoch"), launch);
            until("reader_committed");
            EXPECT_EQ(trace.back().at("operation"), "reader_remove");
            if (launch == 1) {
                pollfd closed{connection.get(), POLLIN, 0};
                ASSERT_EQ(poll(&closed, 1, 2000), 1);
                char byte;
                EXPECT_EQ(recv(connection.get(), &byte, 1, MSG_DONTWAIT), 0);
            }
            const auto doc = catalog();
            EXPECT_FALSE(doc.at("state").at("live").contains("guest"));
            EXPECT_TRUE(doc.at("state").at("publications").empty());
            EXPECT_EQ(doc.at("state").at("readers").size(), 1u);
            EXPECT_EQ(doc.at("reader_changes").size(), 2u);
            EXPECT_EQ(client("--hub-join", "guest", 1).at("error"), "denied");
            EXPECT_EQ(client("--hub-join", "viewer", 0).at("kind"), "read");
        });
        if (HasFatalFailure()) return;
        if (launch == 1) receipts = events("reader_committed");
        else EXPECT_EQ(events("reader_committed"), receipts);
    }
}

TEST_F(HubProcessTest, ReaderMembershipRestoresWithdrawalBeforeFirstAdmission) {
    std::ofstream(base / "root.edict") << R"(
        [{"request_id":"site","services":[{"id":"feed","entry":"feed.edict"}],
          "readers":[{"id":"viewer","from":"feed","op":"sample"}]}] from_json! @topology
        [{"action":"start"}] @on.ready
        [{"action":"reader_remove","id":"viewer","request_id":"close"}] @on.complete
        [{"action":"stop"}] @on.reader_committed
        [{"action":"fail"}] @on.exit
    )";
    std::ofstream(base / "feed.edict") << R"(
        [{"action":"complete"}] @on.start
        [{"action":"none"}] @on.stop
    )";
    ASSERT_EQ(runHub(), 0);
    ASSERT_EQ(events("reader_committed").size(), 1u);
    EXPECT_TRUE(catalog().at("state").at("readers").empty());
    // A verified installation restores the withdrawal even if the new root
    // handler never issues a mutation on this launch.
    changeRoot(R"({"action":"reader_remove","id":"viewer","request_id":"close"})", R"({"action":"stop"})");
    ASSERT_EQ(runHub(), 0);
    EXPECT_TRUE(events("reader_committed").empty());
    EXPECT_TRUE(catalog().at("state").at("readers").empty());
    std::ofstream(base / "feed.edict") << R"(
        [{"action":"reader_add","id":"viewer","request_id":"reopen"}] @on.start
        [{"action":"none"}] @on.stop
    )";
    EXPECT_EQ(runHub(), 1); // worker actions cannot change root policy
    EXPECT_TRUE(events("reader_committed").empty());
    EXPECT_EQ(catalog().at("reader_changes").size(), 1u);
    EXPECT_TRUE(catalog().at("state").at("readers").empty());
}

TEST_F(HubProcessTest, RestartFencesOldEpoch) {
    using agentc::edict::hub::Fd;
    using agentc::edict::hub::HubDirectory;
    // Keep the worker under test supervision across a root restart. The
    // fixture reaps its own process group, including on early assertion exits.
    int prior = 0;
    ASSERT_EQ(prctl(PR_GET_CHILD_SUBREAPER, &prior), 0);
    int sockets[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets), 0);
    Fd reader(sockets[0]), writer(sockets[1]);
    const auto hub = base / "hub";
    const auto root = base / "root.edict";
    std::ofstream(root) << R"(
        [{"services":[{"id":"worker","entry":"worker.edict"}],
          "resources":[{"id":"press","allow":["worker"]}]}] from_json! @topology
        [ {"action":"start"} ] @on.ready
        [ {"action":"fail"} ] @on.exit
    )";
    std::ofstream(base / "worker.edict") << R"(
        [ {"action":"resource_acquire","resource":"press"} ] @on.start
        [ {"action":"none"} ] @on.granted
        [ {"action":"none"} ] @on.stop
    )";
    ASSERT_EQ(prctl(PR_SET_CHILD_SUBREAPER, 1), 0);
    struct Cleanup {
        int prior;
        pid_t group = -1;
        ~Cleanup() {
            if (group > 0) {
                kill(-group, SIGKILL);
                while (waitpid(-group, nullptr, 0) > 0 || errno == EINTR) {}
            }
            prctl(PR_SET_CHILD_SUBREAPER, prior);
        }
    } cleanup{prior};
    const auto pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        alarm(12);
        if (setpgid(0, 0) || dup2(writer.get(), STDOUT_FILENO) < 0) _exit(126);
        execl(TEST_EDICT_BIN_DIR "/edict", "edict", "--hub", hub.c_str(), root.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    cleanup.group = pid;
    writer.reset();
    auto receive = [&] {
        pollfd fd{reader.get(), POLLIN, 0};
        char line[4096];
        if (poll(&fd, 1, 5000) != 1) throw std::runtime_error("missing root trace");
        const auto n = recv(reader.get(), line, sizeof(line), MSG_DONTWAIT);
        if (n <= 0) throw std::runtime_error("short root trace");
        return Json::parse(line, line + n);
    };
    const auto ready = receive();
    ASSERT_EQ(ready.at("kind"), "ready");
    const auto child = ready.at("pid").get<pid_t>();
    ASSERT_EQ(getpgid(child), pid);
    Fd childFd(static_cast<int>(syscall(SYS_pidfd_open, child, 0)));
    ASSERT_GE(childFd.get(), 0);
    const auto granted = receive();
    ASSERT_EQ(granted.at("kind"), "granted");
    const auto oldGrant = granted.at("grant").get<std::string>();
    ASSERT_EQ(syscall(SYS_pidfd_send_signal, childFd.get(), SIGSTOP, nullptr, 0), 0);
    ASSERT_EQ(kill(pid, SIGKILL), 0);
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFSIGNALED(status));
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
    ASSERT_EQ(waitpid(child, &status, WNOHANG), 0);
    const auto initial = catalog();
    ASSERT_EQ(initial.at("epoch"), 1u);
    ASSERT_TRUE(initial.at("state").at("owners").contains("press"));
    const auto slab = hub / "coordination/1/1.slab";
    auto bytes = [&] {
        std::ifstream input(slab, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const auto original = bytes();
    ASSERT_FALSE(original.empty());
    // A surviving writer denies a same-app replacement, not the owner lock.
    EXPECT_EQ(runHub(), 1);
    ASSERT_EQ(catalog().at("epoch"), 2u);
    EXPECT_TRUE(catalog().at("state").at("live").empty());
    EXPECT_TRUE(catalog().at("state").at("owners").empty());
    EXPECT_THROW(HubDirectory::lockState(hub, "worker"), std::system_error);

    // A distinct app can use the new hub while the old worker still holds its
    // state lock. Reuse the first numeric broker token, never its authority.
    std::ofstream(root) << R"(
        [{"services":[{"id":"other","entry":"other.edict","input":{"old":)" << Json(oldGrant).dump() << R"(}}],
          "resources":[{"id":"press","allow":["other"]}]}] from_json! @topology
        [ {"action":"start"} ] @on.ready
        [ {"action":"stop"} ] @on.complete
        [ {"action":"fail"} ] @on.exit
    )";
    std::ofstream(base / "other.edict") << R"(
        [ {"action":"resource_acquire","resource":"press"} ] @on.start
        [ {"action":"resource_release","resource":"press"} @out seed.old @out.grant out ] @on.granted
        [ {"action":"complete","payload":"replayed"} ] @on.resource_released
        [ {"action":"complete"} @out event.payload @out.payload out ] @on.error
        [ {"action":"none"} ] @on.stop
    )";
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    ASSERT_EQ(events("granted").size(), 1u);
    EXPECT_NE(events("granted").front().at("grant"), oldGrant);
    ASSERT_EQ(events("complete").size(), 1u);
    EXPECT_EQ(events("complete").front().at("payload"), "stale_grant");
    EXPECT_TRUE(events("resource_released").empty());
    EXPECT_EQ(catalog().at("epoch"), 3u);
    EXPECT_FALSE(fs::equivalent(slab, hub / "coordination/3/1.slab"));
    EXPECT_TRUE(original == bytes());
    ASSERT_EQ(syscall(SYS_pidfd_send_signal, childFd.get(), SIGCONT, nullptr, 0), 0);
    pollfd exited{childFd.get(), POLLIN, 0};
    ASSERT_EQ(poll(&exited, 1, 3000), 1);
    ASSERT_EQ(waitpid(child, &status, 0), child);
    cleanup.group = -1;
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) != 0);
    Fd lock(HubDirectory::lockState(hub, "worker"));
    EXPECT_GE(lock.get(), 0);
}

TEST_F(HubProcessTest, IndependentReaderPolicyIsBoundToInstallationReceipt) {
    demo();
    changeRoot(R"("services":)", R"("request_id":"reader-policy","readers":[{"id":"viewer","from":"echo","op":"sample"}],"services":)");
    ASSERT_EQ(runHub(), 0);
    ASSERT_EQ(events("listening").size(), 1u);
    const auto committed = events("topology_committed");
    ASSERT_EQ(committed.size(), 1u);
    ASSERT_EQ(runHub(), 0);
    EXPECT_EQ(events("topology_committed"), committed);
    EXPECT_TRUE(events("joined").empty());
    changeRoot("sample", "different");
    EXPECT_EQ(runHub(), 1);
    EXPECT_TRUE(events("listening").empty());
    EXPECT_TRUE(events("topology_committed").empty());
}

TEST_F(HubProcessTest, TopologyRequestIsIdempotentAcrossLaunches) {
    resourceDemo();
    changeRoot(R"("services":)", R"("request_id":"install-press","services":)");
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    ASSERT_EQ(events("topology_committed").size(), 1u);
    const auto receipt = events("topology_committed").front();
    ASSERT_EQ(events("granted").size(), 2u);
    const auto first = events("granted").front().at("grant");
    EXPECT_EQ(receipt.at("request_id"), "install-press");
    EXPECT_EQ(receipt.at("epoch"), 1u);
    EXPECT_LT(receipt.at("revision"), catalog().at("revision"));
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    EXPECT_EQ(events("topology_committed"), std::vector<Json>{receipt});
    EXPECT_EQ(catalog().at("epoch"), 2u);
    EXPECT_EQ(catalog().at("state").at("definition_epoch"), 1u);
    ASSERT_EQ(events("granted").size(), 2u);
    EXPECT_NE(events("granted").front().at("grant"), first);
    EXPECT_FALSE(fs::exists(base / "hub/applications/holder/definitions/2.json"));
    changeRoot("5000", "9000");
    EXPECT_EQ(runHub(), 1);
    EXPECT_TRUE(events("ready").empty());
    EXPECT_TRUE(events("topology_committed").empty());
    EXPECT_FALSE(fs::exists(base / "hub/applications/holder/definitions/3.json"));
}

TEST_F(HubProcessTest, SameEntryKeepsPrivateBindingsAcrossRequests) {
    demo();
    std::ofstream(base / "root.edict") << R"(
        [{"services":[
          {"id":"echo_a","entry":"echo.edict","input":{"prefix":"alpha"}},
          {"id":"echo_b","entry":"echo.edict","input":{"prefix":"beta"}},
          {"id":"driver_a","entry":"requester.edict","input":{"target":"echo_a","first":"red","second":"blue"}},
          {"id":"driver_b","entry":"requester.edict","input":{"target":"echo_b","first":"green","second":"gold"}}
        ],"routes":[
          {"from":"driver_a","to":"echo_a","op":"echo","reply":true},
          {"from":"driver_b","to":"echo_b","op":"echo","reply":true}
        ]}] from_json! @topology
        "" @workspace.completed
        [ {"action":"start"} ] @on.ready
        [ workspace.completed test & {"action":"stop"} |
          workspace < "yes" /@completed > / {"action":"none"} ] @on.complete
        [ {"action":"fail"} ] @on.exit
    )";
    std::ifstream input(base / "requester.edict");
    std::string requester{std::istreambuf_iterator<char>(input), {}};
    constexpr std::string_view fixedTarget = R"("to":"echo",)";
    const auto target = requester.find(fixedTarget);
    ASSERT_NE(target, std::string::npos);
    requester.erase(target, fixedTarget.size());
    const auto payload = requester.find("text @out.payload");
    ASSERT_NE(payload, std::string::npos);
    requester.insert(payload, "seed.target @out.to\n    ");
    std::ofstream(base / "requester.edict") << requester;

    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    std::set<Json> pids;
    std::map<std::string, std::pair<Json, Json>> backing;
    for (const auto& ready : events("ready")) {
        pids.insert(ready.at("pid"));
        const auto id = ready.at("id").get<std::string>();
        backing.emplace(id, std::make_pair(ready.at("code_dev"), ready.at("code_ino")));
        EXPECT_GT(ready.at("shared_words").get<size_t>(), 0u) << id;
    }
    EXPECT_EQ(pids.size(), 4u);
    ASSERT_EQ(backing.size(), 4u);
    EXPECT_EQ(backing.at("echo_a"), backing.at("echo_b"));
    EXPECT_EQ(backing.at("driver_a"), backing.at("driver_b"));
    EXPECT_NE(backing.at("echo_a"), backing.at("driver_a"));
    const auto completions = events("complete");
    ASSERT_EQ(completions.size(), 2u);
    std::set<Json> replies;
    for (const auto& complete : completions)
        replies.insert(complete.at("payload"));
    EXPECT_EQ(replies, (std::set<Json>{"alpha:red:1|alpha:blue:2", "beta:green:1|beta:gold:2"}));
    EXPECT_EQ(events("reaped").size(), 4u);
    EXPECT_TRUE(events("error").empty());
    EXPECT_TRUE(catalog().at("state").at("live").empty());
}

TEST_F(HubProcessTest, ResourceRenewAndHandoff) {
    resourceDemo();
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    const auto granted = events("granted"), released = events("resource_released");
    ASSERT_EQ(granted.size(), 2u);
    ASSERT_EQ(released.size(), 2u);
    EXPECT_EQ(granted[0].at("id"), "holder");
    EXPECT_EQ(granted[1].at("id"), "waiter");
    EXPECT_NE(granted[0].at("grant"), granted[1].at("grant"));
    EXPECT_EQ(granted[0].at("grant"), released[0].at("grant"));
    EXPECT_EQ(granted[1].at("grant"), released[1].at("grant"));
    EXPECT_EQ(events("queued").size(), 1u);
    ASSERT_EQ(events("renewed").size(), 1u);
    EXPECT_EQ(events("renewed").front().at("grant"), granted[0].at("grant"));
    ASSERT_EQ(events("complete").size(), 1u);
    EXPECT_EQ(events("complete").front().at("payload"), "press:release");
    EXPECT_TRUE(catalog().at("state").at("owners").empty());
}

TEST_F(HubProcessTest, DeadOwnerAndWaiterCleanup) {
    resourceDemo();
    changeRoot(R"({"action":"fail"} ] @on.exit)", R"({"action":"restart"} ] @on.exit)");
    // Only crash after the other service confirms that its wait was admitted.
    std::ofstream(base / "holder.edict") << R"(
        [ {"action":"resource_acquire","resource":"press"} ] @on.start
        [ {"action":"send","to":"waiter","op":"go"} ] @on.granted
        [ {"action":"none"} ] @on.queued
        [ undefined_word ] @on.message
        [ {"action":"none"} ] @on.stop
    )";
    std::ofstream(base / "waiter.edict") << R"(
        [ {"action":"none"} ] @on.start
        [ {"action":"resource_acquire","resource":"press"} ] @on.message
        [ {"action":"send","to":"holder","op":"waiting"} ] @on.queued
        [ {"action":"complete"} @out event.cause @out.payload out ] @on.granted
        [ {"action":"none"} ] @on.stop
    )";
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    ASSERT_EQ(events("complete").size(), 1u);
    EXPECT_EQ(events("complete").front().at("payload"), "owner_lost");
    ASSERT_EQ(events("reaped").size(), 3u);
    EXPECT_EQ(events("reaped").front().at("id"), "holder");
    EXPECT_NE(events("reaped").front().at("status"), 0);
    EXPECT_EQ(events("granted").size(), 2u);
    EXPECT_TRUE(catalog().at("state").at("owners").empty());
}

TEST_F(HubProcessTest, DeadQueuedWaiterMustRequestAgain) {
    resourceDemo();
    changeRoot(R"({"action":"fail"} ] @on.exit)", R"({"action":"restart"} ] @on.exit)");
    // The second hello is a barrier: the first waiter has died in on.queued
    // and been reaped. Release before asking the new incarnation to acquire.
    std::ofstream(base / "holder.edict") << R"(
        "" @workspace.held
        [ {"action":"none"} ] @on.start
        [ workspace.held test &
            {"action":"resource_release","resource":"press"} @out workspace.held @out.grant out
          | {"action":"resource_acquire","resource":"press"}
        ] @on.message
        [ workspace < event.grant /@held > /
          {"action":"send","to":"waiter","op":"go"} ] @on.granted
        [ {"action":"send","to":"waiter","op":"go"} ] @on.resource_released
        [ {"action":"none"} ] @on.stop
    )";
    std::ofstream(base / "waiter.edict") << R"(
        [ {"action":"send","to":"holder","op":"waiting"} ] @on.start
        [ {"action":"resource_acquire","resource":"press"} ] @on.message
        [ undefined_word ] @on.queued
        [ {"action":"complete"} @out event.cause @out.payload out ] @on.granted
        [ {"action":"none"} ] @on.stop
    )";
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    const auto queued = events("queued"), granted = events("granted"), exits = events("reaped");
    ASSERT_EQ(queued.size(), 1u);
    ASSERT_EQ(granted.size(), 2u);
    ASSERT_EQ(exits.size(), 3u);
    EXPECT_EQ(exits[0].at("id"), "waiter");
    EXPECT_NE(exits[0].at("status"), 0);
    EXPECT_EQ(granted[1].at("id"), "waiter");
    EXPECT_NE(granted[1].at("incarnation"), queued[0].at("incarnation"));
    EXPECT_EQ(granted[1].at("cause"), "acquire");
    EXPECT_TRUE(catalog().at("state").at("owners").empty());
}

TEST_F(HubProcessTest, DeadMappedReaderReclaimsPinBeforeReplacement) {
    publicationDemo();
    changeRoot(R"({"action":"fail"} ] @on.exit)", R"({"action":"restart"} ] @on.exit)");
    changeRoot(R"("routes":[)", R"("routes":[{"from":"reader","to":"producer","op":"hello"},
                                      {"from":"producer","to":"reader","op":"ack"},)");
    // A round trip after mapping ensures the supervisor processed the mapped
    // frame before the first reader exits without releasing its view.
    std::ofstream(base / "producer.edict") << R"(
        "" @workspace.retry
        [ {"action":"none"} ] @on.start
        [ event.payload test &
            {"action":"send","to":"reader","op":"ack"} @out workspace.retry @out.payload
            workspace < "yes" /@retry > / out
          | {"action":"publish","to":"reader","op":"sample","payload":"bytes"}
        ] @on.message
        [ {"action":"none"} ] @on.stop
    )";
    std::ofstream(base / "reader.edict") << R"(
        [ {"action":"send","to":"producer","op":"hello"} ] @on.start
        [ workspace < event.view @held > /
          {"action":"send","to":"producer","op":"hello","payload":"mapped"} ] @on.publication
        [ event.payload test &
            {"action":"release"} @out workspace.held @out.view out
          | undefined_word
        ] @on.message
        [ {"action":"complete","payload":"released"} ] @on.released
        [ {"action":"none"} ] @on.stop
    )";
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    const auto mapped = events("mapped"), exits = events("reaped"), released = events("released");
    ASSERT_EQ(mapped.size(), 2u);
    ASSERT_EQ(exits.size(), 3u);
    ASSERT_EQ(released.size(), 1u);
    EXPECT_EQ(exits[0].at("id"), "reader");
    EXPECT_EQ(exits[0].at("pid"), mapped[0].at("pid"));
    EXPECT_NE(exits[0].at("status"), 0);
    EXPECT_EQ(exits[0].at("pins_reclaimed"), 1u);
    EXPECT_NE(mapped[1].at("pid"), mapped[0].at("pid"));
    EXPECT_NE(mapped[1].at("version"), mapped[0].at("version"));
    EXPECT_EQ(released[0].at("version"), mapped[1].at("version"));
    EXPECT_TRUE(catalog().at("state").at("publications").empty());
}

TEST_F(HubProcessTest, ResourceExpiryWakesWaiterAndFencesOldOwner) {
    resourceDemo();
    changeRoot("5000", "400");
    // No client ticks or wakeups after admission. Only the root's epoll
    // deadline can transfer the lease. Then the old owner tries to renew.
    std::ofstream(base / "holder.edict") << R"(
        [ {"action":"resource_acquire","resource":"press"} ] @on.start
        [ workspace < event.grant @held > /
          {"action":"send","to":"waiter","op":"go"} ] @on.granted
        [ {"action":"resource_renew","resource":"press"} @out workspace.held @out.grant out ] @on.message
        [ {"action":"complete"} @out event.payload @out.payload out ] @on.error
        [ {"action":"none"} ] @on.stop
    )";
    std::ofstream(base / "waiter.edict") << R"(
        [ {"action":"none"} ] @on.start
        [ {"action":"resource_acquire","resource":"press"} ] @on.message
        [ {"action":"none"} ] @on.queued
        [ {"action":"send","to":"holder","op":"waiting"} ] @on.granted
        [ {"action":"none"} ] @on.stop
    )";
    ASSERT_EQ(runHub(), 0) << Json(trace).dump();
    ASSERT_EQ(events("expired").size(), 1u);
    EXPECT_EQ(events("queued").size(), 1u);
    ASSERT_EQ(events("granted").size(), 2u);
    EXPECT_EQ(events("granted").back().at("cause"), "expired");
    EXPECT_TRUE(events("renewed").empty());
    ASSERT_EQ(events("complete").size(), 1u);
    EXPECT_EQ(events("complete").front().at("payload"), "stale_grant");
    EXPECT_TRUE(catalog().at("state").at("owners").empty());
}

TEST_F(HubProcessTest, ResourcePermissionDoesNotFollowSendRoute) {
    resourceDemo();
    changeRoot(R"(["holder","waiter"])", R"(["waiter"])");
    ASSERT_EQ(runHub(), 1);
    ASSERT_EQ(events("error").size(), 1u);
    EXPECT_EQ(events("error").front().at("payload"), "denied");
    EXPECT_TRUE(events("granted").empty());
    EXPECT_TRUE(catalog().at("state").at("owners").empty());
}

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

void HubProcessTest::exerciseBackpressure(bool drain) {
    using namespace agentc::edict::hub;
    namespace r = agentc::root1;
    const auto hub = base / "hub";
    const auto root = base / "root.edict";
    // Each approved admission clocks one Edict turn. Only the sender VM
    // originates work; the fixture never writes a mailbox or a service socket.
    std::ofstream(root) << R"(
        [{"services":[{"id":"sender","entry":"sender.edict"},
                      {"id":"slow","entry":"reply.edict"},
                      {"id":"fast","entry":"reply.edict"}],
          "readers":[{"id":"tick","from":"sender","op":"work"},
                     {"id":"finish","from":"sender","op":"stop"}],
          "routes":[{"from":"sender","to":"slow","op":"work","reply":true},
                    {"from":"sender","to":"fast","op":"probe","reply":true}]}] from_json! @topology
        [{"action":"start"}] @on.ready
        [{"finish":"yes"} overlay.new! event.payload overlay.has! test &
            {"action":"stop"} | {"action":"none"}] @on.complete
        [{"action":"fail"}] @on.exit
    )";
    std::ofstream(base / "sender.edict") << R"(
        [{"action":"none"}] @on.start
        [ {"finish":"yes"} overlay.new! event.reader overlay.has! test &
            {"action":"complete","payload":"finish"}
          | {"action":"send","to":"slow","op":"work"} @out
            event.reader_incarnation @out.payload out ] @on.reader_joined
        [ {"action":"send","to":"fast","op":"probe"} @out
          event.payload ":" concat! event.correlation concat! @out.payload out ] @on.error
        [ {"action":"complete"} @out event.payload @out.payload out ] @on.reply
        [{"action":"none"}] @on.stop
    )";
    std::ofstream(base / "reply.edict") << R"(
        [{"action":"complete","payload":"online"}] @on.start
        [ {"action":"reply"} @out event.payload @out.payload out ] @on.message
        [{"action":"none"}] @on.stop
    )";

    constexpr auto capacity = r::kMailboxRingCapacity;
    constexpr size_t probes = 3;
    std::unique_ptr<r::CoordinationSlab> slab;
    const r::CoordinationParticipantSlot* slow = nullptr;
    interact(root, [&](auto& next, auto& client, pid_t supervisor) {
        pid_t worker = -1;
        for (int i = 0; i < 3; ++i) {
            ASSERT_EQ(next(), "ready");
            if (trace.back().at("id") == "slow") worker = trace.back().at("pid");
        }
        ASSERT_EQ(next(), "listening");
        for (int i = 0; i < 2; ++i) {
            ASSERT_EQ(next(), "complete");
            ASSERT_EQ(trace.back().at("payload"), "online");
        }
        ASSERT_GT(worker, 0);
        Fd pidfd(static_cast<int>(syscall(SYS_pidfd_open, worker, 0)));
        ASSERT_GE(pidfd.get(), 0);
        ASSERT_EQ(getpgid(worker), supervisor);
        ASSERT_EQ(syscall(SYS_pidfd_send_signal, pidfd.get(), SIGSTOP, nullptr, 0), 0);
        struct Resume {
            int fd;
            ~Resume() { if (fd >= 0) syscall(SYS_pidfd_send_signal, fd, SIGCONT, nullptr, 0); }
        } resume{pidfd.get()};
        // The worker belongs to the supervisor, so waitpid(WUNTRACED) is
        // not available here. Confirm the pause rather than racing the signal.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (;;) {
            std::ifstream status("/proc/" + std::to_string(worker) + "/status");
            std::string line;
            while (std::getline(status, line) && line.rfind("State:", 0) != 0) {}
            if (line.rfind("State:\tT", 0) == 0) break;
            ASSERT_LT(std::chrono::steady_clock::now(), deadline) << line;
            pollfd exited{pidfd.get(), POLLIN, 0};
            ASSERT_EQ(poll(&exited, 1, 1), 0);
        }
        const auto doc = catalog();
        const auto& binding = doc.at("state").at("live").at("slow");
        const auto path = hub / "coordination" / doc.at("epoch").dump() / (binding.at("incarnation").dump() + ".slab");
        // Attach without resetting. Only observe atomic counters, never pop.
        Fd file(open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
        ASSERT_GE(file.get(), 0);
        slab = r::CoordinationSlab::createFromFd(file.get(), false);
        slow = slab->findParticipantSlot(binding.at("participant"));
        ASSERT_NE(slow, nullptr);
        ASSERT_EQ(slow->generation.load(), binding.at("generation"));
        ASSERT_TRUE(slow->mailbox.empty());

        Fd connection;
        auto pulse = [&](const char* id) {
            uint64_t epoch;
            connection.reset(HubDirectory::connectControl(hub, epoch));
            Channel peer{connection.get(), epoch, 0};
            auto wait = [&] {
                pollfd fd{peer.fd, POLLIN, 0};
                if (poll(&fd, 1, 2000) != 1) throw std::runtime_error("missing admission response");
            };
            peer.send({{"kind", "register"}, {"id", id}});
            wait();
            peer.incarnation = peer.receive().at("binding");
            Fd inbox, bell;
            wait();
            readPacket(peer.fd, &inbox, &bell);
            peer.send({{"kind", "ready"}});
            if (std::string_view(id) == "tick") {
                peer.send({{"kind", "deregister"}});
                wait();
                EXPECT_EQ(peer.receive().at("kind"), "left");
            }
            return std::to_string(peer.incarnation);
        };
        auto data = [&] {
            // A prior left can race its route, then joined/left for the
            // current pulse can both precede the sender's next action.
            for (unsigned i = 0; i < 4; ++i) {
                auto kind = next();
                if (kind != "joined" && kind != "left") return kind;
            }
            throw std::runtime_error("missing service event");
        };
        std::vector<std::string> payloads;
        std::vector<uint64_t> requests;
        for (size_t i = 0; i < capacity; ++i) {
            payloads.push_back(pulse("tick"));
            ASSERT_EQ(data(), "route");
            const auto& routed = trace.back();
            ASSERT_EQ(routed.at("to"), "slow");
            ASSERT_EQ(routed.at("sequence"), i + 1);
            ASSERT_EQ(routed.at("incarnation"), binding.at("incarnation"));
            requests.push_back(routed.at("correlation"));
            ASSERT_EQ(slow->mailbox.approximateSize(), i + 1);
        }
        for (size_t i = 0; i < probes; ++i) {
            ASSERT_TRUE(slow->mailbox.full());
            pulse("tick");
            ASSERT_EQ(data(), "error");
            ASSERT_EQ(trace.back().at("id"), "sender");
            ASSERT_EQ(trace.back().at("payload"), "would_block");
            const auto rejected = trace.back().at("correlation").dump();
            ASSERT_EQ(data(), "route");
            ASSERT_EQ(trace.back().at("to"), "fast");
            ASSERT_EQ(trace.back().at("sequence"), i + 1);
            const auto probe = trace.back().at("correlation");
            ASSERT_EQ(data(), "route");
            ASSERT_EQ(trace.back().at("from"), "fast");
            ASSERT_EQ(trace.back().at("correlation"), probe);
            ASSERT_EQ(data(), "complete");
            ASSERT_EQ(trace.back().at("payload"), "would_block:" + rejected);
            ASSERT_EQ(slow->mailbox.approximateSize(), capacity);
        }
        EXPECT_EQ(client("--hub-status", nullptr, 0).at("active_readers"), 0u);
        if (!drain) {
            pulse("finish");
            ASSERT_EQ(data(), "complete");
            ASSERT_EQ(trace.back().at("payload"), "finish");
            ASSERT_EQ(data(), "reaped"); // stop sent to all, including the stalled worker
            ASSERT_NE(trace.back().at("id"), "slow");
            ASSERT_EQ(catalog().at("state").at("status"), "stopping");
            ASSERT_TRUE(slow->mailbox.full());
        }
        ASSERT_EQ(syscall(SYS_pidfd_send_signal, pidfd.get(), SIGCONT, nullptr, 0), 0);
        resume.fd = -1;
        if (!drain) return;

        // The two workers run concurrently. Check each FIFO independently,
        // not a particular interleaving of replies and VM completions.
        size_t replies = 0, completed = 0;
        while (completed < capacity) {
            const auto kind = data();
            if (kind == "route") {
                ASSERT_LT(replies, capacity);
                ASSERT_EQ(trace.back().at("from"), "slow");
                ASSERT_EQ(trace.back().at("correlation"), requests[replies++]);
            } else {
                ASSERT_EQ(kind, "complete");
                ASSERT_LT(completed, replies);
                ASSERT_EQ(trace.back().at("payload"), payloads[completed++]);
            }
        }
        ASSERT_TRUE(slow->mailbox.empty());
        const auto extra = pulse("tick");
        ASSERT_EQ(data(), "route");
        ASSERT_EQ(trace.back().at("to"), "slow");
        ASSERT_EQ(trace.back().at("sequence"), capacity + 1);
        ASSERT_EQ(trace.back().at("incarnation"), binding.at("incarnation"));
        const auto correlation = trace.back().at("correlation");
        ASSERT_EQ(data(), "route");
        ASSERT_EQ(trace.back().at("from"), "slow");
        ASSERT_EQ(trace.back().at("correlation"), correlation);
        ASSERT_EQ(data(), "complete");
        ASSERT_EQ(trace.back().at("payload"), extra);
        pulse("finish");
        ASSERT_EQ(data(), "complete");
        ASSERT_EQ(trace.back().at("payload"), "finish");
    });
    if (HasFatalFailure()) return;
    EXPECT_EQ(events("error").size(), probes);
    EXPECT_EQ(events("route").size(), capacity + probes * 2 + (drain ? capacity + 2 : 0));
    EXPECT_EQ(events("reaped").size(), 3u);
    for (const auto& event : events("reaped")) EXPECT_EQ(event.at("status"), 0);
    EXPECT_EQ(slow->participantId.load(), 0u);
    EXPECT_TRUE(catalog().at("state").at("owners").empty());
}

TEST_F(HubProcessTest, WholeServiceBackpressureDrainsAndReusesInbox) {
    exerciseBackpressure(true);
}

TEST_F(HubProcessTest, WholeServiceBackpressureCanStopWithFullInbox) {
    exerciseBackpressure(false);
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
    const auto image = compileHubCode(source);
    Fd writeCode(createPayload(image.size()));
    const auto codeMeta = writePayload(writeCode.get(), image, 1);
    Fd code(sealPayload(writeCode.get(), codeMeta));
    channel.send({{"kind", "welcome"}, {"id", "producer"}, {"directory", base.string()},
                  {"input", Json::object()}, {"participant", id}, {"generation", slot->generation.load()}},
                 {file.get(), broker.participantEventFd(id)});
    channel.send({{"kind", "code"}, {"metadata", codeMeta}}, {code.get()});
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

TEST_F(HubProcessTest, TimingIsOptInAndInlineRoutesDoNotCheckpoint) {
    demo();
    ASSERT_EQ(runHub(), 0);
    for (const auto& row : trace) {
        EXPECT_FALSE(row.contains("monotonic_ns"));
        EXPECT_FALSE(row.contains("checkpoints"));
        EXPECT_FALSE(row.contains("queued"));
    }
    ASSERT_EQ(runHub(-1, false, true), 0);
    uint64_t previous = 0;
    for (const auto& row : trace) {
        ASSERT_TRUE(row.contains("monotonic_ns"));
        EXPECT_GE(row.at("monotonic_ns"), previous);
        previous = row.at("monotonic_ns");
    }
    const auto routes = events("route");
    ASSERT_EQ(routes.size(), 4u);
    EXPECT_GT(routes.front().at("checkpoints"), 0u);
    EXPECT_EQ(routes.front().at("checkpoints"), routes.back().at("checkpoints"));
    for (const auto& route : routes) EXPECT_LE(route.at("queued"), 1u);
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
