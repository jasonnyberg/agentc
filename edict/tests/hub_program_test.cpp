// This file is part of AgentC. SPDX-License-Identifier: LGPL-3.0-or-later
#include "edict/hub_program.h"
#include "edict/hub_payload.h"
#include "listree/listree.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace agentc::edict::hub {
namespace {
using nlohmann::json;

std::string demo(const std::string& entry) {
    const auto path = std::filesystem::path(TEST_EDICT_SOURCE_DIR).parent_path() / "demo/hub" / entry;
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

TEST(HubProgramTest, IndependentReaderPolicyAndFeed) {
    HubProgram root(demo("independent.edict"), json::object());
    EXPECT_EQ(root.topology().at("readers").at(0).at("id"), "viewer");
    HubProgram feed(demo("feed.edict"), json::object());
    EXPECT_EQ(feed.turn({{"kind", "start"}}).at("action"), "none");
    for (auto expected : {"none", "complete"}) {
        auto out = feed.turn({{"kind", "reader_joined"}, {"reader", "viewer"}, {"op", "sample"}});
        EXPECT_EQ(out.at("action"), "publish");
        EXPECT_EQ(out.at("to"), "viewer");
        EXPECT_EQ(out.at("op"), "sample");
        EXPECT_EQ(feed.turn({{"kind", "reader_released"}}).at("action"), expected);
    }
}

TEST(HubProgramTest, ReaderMembershipIsDecidedByRoot) {
    HubProgram root(demo("membership.edict"), json::object());
    HubProgram feed(demo("membership_feed.edict"), json::object());
    EXPECT_EQ(root.topology().at("reader_candidates").at(0).at("id"), "guest");
    auto decision = [&](const json& event) {
        const auto out = feed.turn(event);
        EXPECT_EQ(out.at("action"), "complete");
        return root.turn({{"kind", "complete"}, {"from", "feed"}, {"payload", out.at("payload")}});
    };
    EXPECT_EQ(decision({{"kind", "start"}}).at("action"), "reader_add");
    EXPECT_EQ(root.turn({{"kind", "reader_committed"}}).at("action"), "none");
    EXPECT_EQ(feed.turn({{"kind", "reader_released"}, {"reader", "guest"}}).at("action"), "none");
    const json release = {{"kind", "reader_released"}, {"reader", "viewer"}};
    EXPECT_EQ(decision(release).at("action"), "reader_remove");
    EXPECT_EQ(decision(release).at("action"), "stop");
}

TEST(HubProgramTest, ResourceDemoKeepsOpaqueGrantAcrossTurns) {
    HubProgram root(demo("resources.edict"), json::object());
    const auto policy = root.topology().at("resources").at(0);
    EXPECT_EQ(policy.at("allow"), json::array({"holder", "waiter"}));
    EXPECT_EQ(policy.at("lease_ms"), "5000");
    HubProgram holder(demo("holder.edict"), json::object());
    HubProgram waiter(demo("waiter.edict"), json::object());
    const std::string token = "18446744073709551613";
    const json grant = {{"kind", "granted"}, {"resource", "press"}, {"grant", token}, {"cause", "release"}};
    EXPECT_EQ(holder.turn({{"kind", "start"}}).at("action"), "resource_acquire");
    EXPECT_EQ(holder.turn(grant).at("op"), "go");
    EXPECT_EQ(waiter.turn({{"kind", "message"}}).at("resource"), "press");
    EXPECT_EQ(waiter.turn({{"kind", "queued"}}).at("op"), "waiting");
    EXPECT_EQ(holder.turn({{"kind", "message"}}).at("grant"), token);
    EXPECT_EQ(holder.turn({{"kind", "renewed"}, {"grant", token}}).at("action"), "resource_release");
    EXPECT_EQ(waiter.turn(grant).at("grant"), token);
    EXPECT_EQ(waiter.turn({{"kind", "resource_released"}, {"resource", "press"}}).at("payload"), "press:release");
}

TEST(HubProgramTest, DataIsNotSourceAndWorkspaceIsPrivate) {
    const std::string source = R"(
        seed.nested.text @workspace.saved
        [
            {"action":"reply"} @result
            workspace.saved @result.payload
            workspace < event.payload /@saved > /
            result
        ] @on.message
    )";
    std::string data = "\"] yield! [ @on.message\n# '雪 \\";
    data += std::string("\0end", 4);
    json seed = {{"nested", {{"text", data}}}};
    HubProgram a(source, seed);
    seed["nested"]["text"] = "other";
    HubProgram b(source, seed);
    const json message = {{"kind", "message"}, {"payload", data + "!"}};
    EXPECT_EQ(a.turn(message).at("payload"), data);
    EXPECT_EQ(b.turn(message).at("payload"), "other");
    EXPECT_EQ(a.turn(message).at("payload"), data + "!");
    EXPECT_THROW(a.topology(), std::runtime_error);
}

json liveStorage() {
    return {{"values", Allocator<ListreeValue>::getAllocator().getStats().liveSlotCount},
            {"items", Allocator<ListreeItem>::getAllocator().getStats().liveSlotCount},
            {"refs", Allocator<ListreeValueRef>::getAllocator().getStats().liveSlotCount},
            {"links", Allocator<CLL<ListreeValueRef>>::getAllocator().getStats().liveSlotCount},
            {"trees", Allocator<AATree<ListreeItem>>::getAllocator().getStats().liveSlotCount},
            {"traversal", Allocator<CLL<ListreeValue>>::getAllocator().getStats().liveSlotCount},
            {"blob_bytes", BlobAllocator::getAllocator().getBlobStats().usedBytes}};
}

std::shared_ptr<const HubCode> imageFromBytes(std::string_view bytes) {
    Fd writer(createPayload(bytes.size()));
    auto metadata = writePayload(writer.get(), bytes, 1);
    Fd reader(sealPayload(writer.get(), metadata));
    return std::make_shared<HubCode>(reader.get(), metadata);
}

TEST(HubProgramTest, RejectsMalformedCompiledImageBeforeExecution) {
    auto good = compileHubCode(R"([{"action":"none"}] @on.start)");
    ASSERT_TRUE(imageFromBytes(good));
    EXPECT_THROW(imageFromBytes("not an image"), std::runtime_error);
    good.pop_back();
    EXPECT_THROW(imageFromBytes(good), std::runtime_error);
    Fd writer(createPayload(good.size()));
    const auto metadata = writePayload(writer.get(), good, 1);
    EXPECT_THROW(HubCode(writer.get(), metadata), std::runtime_error);
}

TEST(HubProgramTest, CompilesPrivateWordNotPresentInSharedImage) {
    auto image = imageFromBytes(compileHubCode(R"(
        [ {"action":"complete"} @out word.value! @out.payload out ] @on.start
        "'" seed.label concat! @word.value
    )"));
    HubProgram one(image, {{"label", "left"}}), two(image, {{"label", "right"}});
    EXPECT_EQ(one.sharedWordCount(), 1u);
    EXPECT_EQ(two.sharedWordCount(), 1u);
    EXPECT_EQ(one.turn({{"kind", "start"}}).at("payload"), "left");
    EXPECT_EQ(two.turn({{"kind", "start"}}).at("payload"), "right");
}

TEST(HubProgramTest, FanoutFixtureCoordinatesReadersInEitherArrivalOrder) {
    const auto load = [](const char* name) { return imageFromBytes(compileHubCode(demo(name))); };
    const auto seed = json::object();
    HubProgram producer(load("fanout_producer.edict"), seed);
    const auto publication = producer.turn({{"kind", "start"}});
    EXPECT_EQ(publication.at("action"), "publish");
    EXPECT_EQ(publication.at("targets"), json::array({"printer", "aggregate"}));
    const auto payload = publication.at("payload").get<std::string>();
    const auto view = json{{"kind", "publication"}, {"view", "1"}, {"size", std::to_string(payload.size())}};
    const auto slice = json{{"kind", "slice"}, {"view", "1"}, {"payload", payload}};
    for (bool viewFirst : {false, true}) {
        SCOPED_TRACE(viewFirst);
        HubProgram printer(load("fanout_printer.edict"), seed);
        HubProgram aggregate(load("fanout_aggregate.edict"), seed);
        EXPECT_EQ(aggregate.turn(view).at("action"), "slice");
        const auto hold = aggregate.turn(slice);
        EXPECT_EQ(hold.at("to"), "printer");
        const auto permission = json{{"kind", "message"}, {"op", hold.at("op")}};
        EXPECT_EQ(printer.turn(viewFirst ? view : permission).at("action"), "none");
        EXPECT_EQ(printer.turn(viewFirst ? permission : view).at("action"), "slice");
        EXPECT_EQ(printer.turn(slice).at("action"), "release");
        const auto printed = printer.turn({{"kind", "released"}, {"view", "1"}});
        EXPECT_EQ(printed.at("to"), "aggregate");
        EXPECT_EQ(printed.at("payload"), "sample");
        EXPECT_EQ(aggregate.turn({{"kind", "message"}, {"payload", printed.at("payload")}}).at("action"), "release");
        EXPECT_EQ(aggregate.turn({{"kind", "released"}, {"view", "1"}}).at("payload"), "sample|passes:2");
    }
}

TEST(HubProgramTest, ReclaimsTurnStorageAndReplacedWorkspaceValues) {
    const auto initial = liveStorage();
    {
        const std::string source = R"(
            seed.text @workspace.saved
            [ {"action":"reply"} @result
              workspace.saved @result.payload
              workspace < event.payload /@saved > /
              result ] @on.message
        )";
        const std::string seed(256, 's');
        auto image = imageFromBytes(compileHubCode(source));
        HubProgram first(image, {{"text", seed}});
        HubProgram second(image, {{"text", seed}});
        image.reset(); // VM-owned views must remain valid with all FDs closed.
        ASSERT_EQ(first.sharedWordCount(), 1u);
        ASSERT_EQ(second.sharedWordCount(), 1u);
        auto send = [](HubProgram& service, const std::string& bytes) {
            return service.turn({{"kind", "message"}, {"payload", bytes}, {"nested", json::array({bytes, "ok"})}}).at("payload");
        };
        std::string previous(4096, 'a');
        ASSERT_EQ(send(first, previous), seed);
        const auto warm = liveStorage();
        for (int i = 0; i < 100; ++i) {
            std::string next(4096, 'a' + i % 20);
            ASSERT_EQ(send(first, next), previous);
            previous = std::move(next);
        }
        EXPECT_EQ(liveStorage(), warm);
        EXPECT_EQ(send(second, "other"), seed);
        EXPECT_EQ(send(first, "end"), previous);
    }
    EXPECT_EQ(liveStorage(), initial);
}

TEST(HubProgramTest, FrozenSeedCannotBeMutatedThroughAnAlias) {
    HubProgram program(R"(
        [seed.nested < "changed" @label > /
         {"action":"reply"} @out seed.nested.label @out.payload out] @on.message
    )", {{"nested", {{"label", "original"}}}});
    EXPECT_EQ(program.turn({{"kind", "message"}}).at("payload"), "original");
}

TEST(HubProgramTest, RejectsLoadAndExecutionFailures) {
    const auto initial = liveStorage();
    const auto seed = json::object();
    EXPECT_THROW(HubProgram("", seed), std::runtime_error);
    EXPECT_THROW(HubProgram("/on", seed), std::runtime_error);
    EXPECT_THROW(HubProgram("{} @seed [ {} ] @on.start", seed), std::runtime_error);
    EXPECT_THROW(HubProgram("seed.text @on.start", json({{"text", "yield!"}})), std::runtime_error);
    EXPECT_THROW(HubProgram("yield!", seed), std::runtime_error);
    EXPECT_THROW(HubProgram("swap", seed), std::runtime_error);
    EXPECT_THROW(HubProgram("[ = ] @on.start", seed), std::runtime_error);
    EXPECT_THROW(HubProgram("[{}] @on.start 'residue", seed), std::runtime_error);
    for (const auto* source : {"[yield!] @on.start", "[swap] @on.start",
                               "['error fail {\"action\":\"none\"}] @on.start",
                               "[\"nothing\" /] @on.start", "['text] @on.start",
                               "[{\"payload\":\"no action\"}] @on.start",
                               "[{\"action\":\"none\"} {\"action\":\"none\"}] @on.start"}) {
        SCOPED_TRACE(source);
        HubProgram program(source, seed);
        EXPECT_THROW(program.turn({{"kind", "start"}}), std::runtime_error);
        EXPECT_THROW(program.turn({{"kind", "start"}}), std::runtime_error);
    }
    EXPECT_EQ(liveStorage(), initial);
}

TEST(HubProgramTest, DispatchUsesExactDeclaredKindsOnly) {
    HubProgram program(R"(
        [{"action":"none"}] @on.start
        [{"action":"reply"} @out unsafe_extensions_status @out.payload out] @on.status
    )", json::object());
    EXPECT_THROW(program.turn(json::object()), std::runtime_error);
    EXPECT_THROW(program.turn({{"kind", "start! yield!"}}), std::runtime_error);
    EXPECT_THROW(program.turn({{"kind", "unsafe_extensions_allow"}}), std::runtime_error);
    EXPECT_EQ(program.turn({{"kind", "start"}}), json({{"action", "none"}}));
    EXPECT_EQ(program.turn({{"kind", "status"}}).at("payload"), "block");
}

TEST(HubProgramTest, ReaderRetainsSizeAndSliceAcrossRelease) {
    HubProgram reader(demo("reader.edict"), {{"offset", "8192"}, {"length", "4"}});
    auto action = reader.turn({{"kind", "publication"}, {"size", "8196"}, {"view", "9"}});
    ASSERT_EQ(action, json({{"action", "slice"}, {"view", "9"}, {"offset", "8192"}, {"length", "4"}}));
    action = reader.turn({{"kind", "slice"}, {"payload", "tail"}, {"view", "9"}});
    ASSERT_EQ(action, json({{"action", "release"}, {"view", "9"}}));
    action = reader.turn({{"kind", "released"}, {"view", "9"}});
    EXPECT_EQ(action, json({{"action", "complete"}, {"payload", "8196:tail"}}));
}

TEST(HubProgramTest, DemoTopologyAndTwoCorrelatedExchanges) {
    HubProgram root(demo("root.edict"), json::object());
    const auto topology = root.topology();
    ASSERT_EQ(topology, json::parse(R"({
        "services":[{"id":"echo","entry":"echo.edict","input":{"prefix":"ack"}},
                    {"id":"requester","entry":"requester.edict","input":{"first":"red","second":"blue"}}],
        "routes":[{"from":"requester","to":"echo","op":"echo","reply":true}]
    })"));
    const auto& services = topology.at("services");
    HubProgram echo(demo(services[0].at("entry")), services[0].at("input"));
    HubProgram requester(demo(services[1].at("entry")), services[1].at("input"));
    EXPECT_EQ(root.turn({{"kind", "ready"}}), json({{"action", "start"}}));
    EXPECT_EQ(echo.turn({{"kind", "start"}}), json({{"action", "none"}}));
    auto action = requester.turn({{"kind", "start"}});
    for (const auto* color : {"red", "blue"}) {
        const auto correlation = std::string("id-") + color;
        ASSERT_EQ(action, json({{"action", "send"}, {"to", "echo"}, {"op", "echo"}, {"payload", color}}));
        const auto reply = echo.turn({{"kind", "message"}, {"from", "requester"}, {"op", "echo"},
                                      {"payload", action.at("payload")}, {"correlation", correlation}});
        ASSERT_EQ(reply, json({{"action", "reply"}, {"payload", std::string(color) == "red" ? "ack:red:1" : "ack:blue:2"}}));
        action = requester.turn({{"kind", "reply"}, {"from", "echo"},
                                 {"payload", reply.at("payload")}, {"correlation", correlation}});
    }
    const std::string both = "ack:red:1|ack:blue:2";
    ASSERT_EQ(action, json({{"action", "complete"}, {"payload", both}}));
    EXPECT_EQ(root.turn({{"kind", "complete"}, {"from", "requester"}, {"payload", action.at("payload")}}),
              json({{"action", "stop"}, {"payload", both}}));
    for (auto* child : {&echo, &requester}) {
        EXPECT_EQ(child->turn({{"kind", "stop"}}), json({{"action", "none"}}));
    }
}

TEST(HubProgramTest, EchoCountsMessagesNotTurnsAndCarriesAcrossDigits) {
    HubProgram echo(demo("echo.edict"), {{"prefix", "other"}});
    for (int n = 1; n <= 105; ++n) {
        const auto result = echo.turn({{"kind", "message"}, {"from", "sender"}, {"op", "echo"},
                                       {"payload", "x"}, {"correlation", std::to_string(n)}});
        ASSERT_EQ(result.at("payload"), "other:x:" + std::to_string(n));
    }
}

TEST(HubProgramTest, DemoHandlesUnexpectedExitAndDeliveryErrors) {
    HubProgram root(demo("root.edict"), json::object());
    EXPECT_EQ(root.turn({{"kind", "complete"}, {"from", "echo"}, {"payload", "ignored"}}).at("action"), "fail");
    EXPECT_EQ(root.turn({{"kind", "exit"}, {"from", "echo"}}).at("action"), "fail");
    const auto topology = root.topology();
    for (const auto& service : topology.at("services")) {
        HubProgram child(demo(service.at("entry")), service.at("input"));
        EXPECT_EQ(child.turn({{"kind", "error"}, {"payload", "route_denied"}}),
                  json({{"action", "fail"}, {"payload", "route_denied"}}));
    }
}

} // namespace
} // namespace agentc::edict::hub
