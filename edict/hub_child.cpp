#include "hub_runtime.h"
#include "hub_directory.h"
#include "hub_program.h"
#include "hub_payload.h"
#include "hub_transport.h"

#include <charconv>
#include <deque>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>

namespace agentc::edict::hub {
namespace {
size_t decimal(const std::string& text) {
    size_t value = 0;
    const auto* end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) throw std::runtime_error("invalid publication integer");
    return value;
}

struct PendingWrite {
    std::string data;
    size_t repeat;
};
constexpr size_t kPendingWrites = 4;

struct ReadGrant {
    uint32_t layer;
    std::unique_ptr<PayloadView> view;
};

int serve(const Channel& channel, HubProgram& program, int bell, root1::MailboxRing& inbox) {
    bool started = false;
    uint64_t sequence = 0, request = 0;
    GrantDecoder grants(channel.epoch);
    std::map<uint64_t, PendingWrite> writes;
    std::map<uint64_t, ReadGrant> views;
    std::deque<Json> callbacks;
    auto dispatch = [&](const Json& event, uint64_t correlation) {
        auto action = program.turn(event);
        // A slice is a local turn: neither the view nor the returned bytes go
        // over the control socket. Bound chains so STOP cannot be starved.
        for (unsigned count = 0; action.at("action") == "slice"; ++count) {
            if (count >= 16) throw std::runtime_error("publication slice budget exhausted");
            const auto key = action.at("view").get<std::string>();
            const auto& entry = views.at(decimal(key));
            if (!entry.view) throw std::runtime_error("publication not mapped");
            auto offset = decimal(action.at("offset"));
            auto bytes = entry.view->slice(offset, decimal(action.at("length")));
            action = program.turn({{"kind", "slice"}, {"view", key}, {"payload", bytes}});
        }
        const auto name = action.at("action").get<std::string>();
        if (name == "none") return;
        if (name == "publish") {
            auto data = action.at("payload").get<std::string>();
            auto repeat = decimal(action.value("repeat", "1"));
            if (!repeat || data.empty() || data.size() > kMaxPayloadBytes / repeat)
                throw std::runtime_error("publication budget exceeded");
            Json frame = {{"kind", "reserve"}, {"request", ++request}, {"size", data.size() * repeat},
                          {"op", action.at("op")}};
            if (action.contains("targets")) {
                if (action.contains("to") || action.contains("reader_incarnation") ||
                    event.at("kind") == "reader_joined")
                    throw std::runtime_error("fan-out publish cannot select an independent reader");
                frame["targets"] = action.at("targets");
            } else {
                frame["to"] = action.at("to");
                if (event.at("kind") == "reader_joined") frame["reader_incarnation"] = event.at("reader_incarnation");
            }
            channel.send(frame);
            writes.emplace(request, PendingWrite{std::move(data), repeat});
            return;
        }
        if (name == "release") {
            const auto version = decimal(action.at("view"));
            const auto& entry = views.at(version);
            if (!entry.view) throw std::runtime_error("publication not mapped");
            const auto layer = entry.layer;
            views.erase(version);
            channel.send({{"kind", "release"}, {"request", ++request}, {"layer", layer}, {"publication", version}});
            return;
        }
        // Never let script data choose a sender, a correlation or a protocol frame.
        if (name == "reply" && event.at("kind") != "message")
            throw std::runtime_error("reply outside request");
        channel.send({{"kind", "action"}, {"request", ++request}, {"body", action},
                      {"correlation", name == "reply" ? correlation : 0}});
    };
    channel.send({{"kind", "ready"}, {"shared_words", program.sharedWordCount()}});
    for (;;) {
        // Leave undispatched messages in the shared ring while awaiting a
        // grant. Don't spin on an unread doorbell or miss a coalesced wake.
        const bool canDrain = started && writes.size() < kPendingWrites;
        pollfd fds[] = {{channel.fd, POLLIN, 0}, {canDrain ? bell : -1, POLLIN, 0}};
        // Control (including stop/EOF) has priority even with a continuously full inbox.
        const int count = poll(fds, 2, canDrain && !inbox.empty() ? 0 : -1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 || (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
            throw std::runtime_error("lost hub connection");
        if (fds[0].revents & POLLIN) {
            Fd grant;
            const auto event = channel.receive(&grant);
            const auto& kind = event.at("kind");
            if (kind == "stop") {
                if (started && program.turn({{"kind", "stop"}}).at("action") != "none")
                    throw std::runtime_error("hub: stop handler did not acknowledge shutdown");
                channel.send({{"kind", "stopped"}});
                return 0;
            }
            if (kind == "start" && !started) {
                started = true;
                dispatch({{"kind", "start"}}, 0);
            } else if (kind == "stage" && started) {
                auto pending = writes.extract(event.at("request").get<uint64_t>());
                if (pending.empty()) throw std::runtime_error("unexpected staging grant");
                const auto& write = pending.mapped();
                auto metadata = writePayload(grant.get(), write.data, write.repeat);
                grant.reset();
                channel.send({{"kind", "publish"}, {"request", ++request}, {"layer", event.at("layer")},
                              {"publication", event.at("publication")}, {"metadata", metadata}});
            } else if (kind == "view" && started) {
                const auto version = event.at("publication").get<uint64_t>();
                auto& entry = views.at(version);
                if (entry.layer != event.at("layer") || entry.view) throw std::runtime_error("unexpected read grant");
                entry.view = std::make_unique<PayloadView>(grant.get(), event.at("metadata"));
                struct stat st{};
                if (fstat(grant.get(), &st) != 0) throw std::runtime_error("cannot verify publication backing");
                grant.reset();
                channel.send({{"kind", "mapped"}, {"request", ++request}, {"layer", entry.layer},
                              {"publication", version}, {"dev", st.st_dev}, {"ino", st.st_ino}, {"size", st.st_size}});
                auto notice = event.at("origin");
                notice["view"] = std::to_string(version);
                notice["size"] = std::to_string(entry.view->size());
                callbacks.push_back(std::move(notice));
            } else if ((kind == "reader_joined" || kind == "reader_released" ||
                        kind == "granted" || kind == "queued" || kind == "renewed" ||
                        kind == "resource_released") && started) {
                callbacks.push_back(event);
            } else if ((kind == "error" || kind == "released") && started) {
                if (event.contains("reservation")) writes.erase(event.at("reservation").get<uint64_t>());
                if (event.value("payload", "") == "stale_publication") views.erase(decimal(event.at("correlation")));
                callbacks.push_back(event);
            } else {
                throw std::runtime_error("unexpected hub command");
            }
        }
        if (!started) continue;
        // Consume grants and reservation errors even at capacity, but defer
        // VM callbacks which could themselves publish until a slot is free.
        if (callbacks.size() > root1::kMailboxRingCapacity)
            throw std::runtime_error("hub callback backlog exceeded");
        while (!callbacks.empty() && writes.size() < kPendingWrites) {
            dispatch(callbacks.front(), 0);
            callbacks.pop_front();
        }
        if (fds[1].revents) {
            eventfd_t ignored;
            while (eventfd_read(bell, &ignored) < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN) break;
                throw std::runtime_error("hub doorbell read failed");
            }
        }
        root1::MailboxDescriptor descriptor;
        for (unsigned i = 0; i < 16 && writes.size() < kPendingWrites && inbox.tryPop(descriptor); ++i) {
            if (grants.consume(descriptor)) {
                // A delayed descriptor may have expired. Only an authenticated
                // response from the owning broker can activate on.granted.
                if (descriptor.eventKind == root1::MailboxEventKind::OwnershipGranted)
                    channel.send({{"kind", "claim_grant"}, {"request", ++request},
                                  {"slot", descriptor.resource.slabId}, {"token", descriptor.grantToken}});
                continue;
            }
            if (descriptor.sequence != ++sequence) throw std::runtime_error("out-of-order hub message");
            auto message = decodeMessage(descriptor);
            if (descriptor.payloadKind == root1::MailboxPayloadKind::PublishedSlab) {
                const auto handle = descriptor.payloadHandle;
                if (!views.emplace(descriptor.grantToken, ReadGrant{handle.layerId, nullptr}).second)
                    throw std::runtime_error("duplicate publication notification");
                channel.send({{"kind", "acquire"}, {"request", ++request}, {"layer", handle.layerId},
                              {"publication", descriptor.grantToken}, {"generation", handle.generation}});
            } else dispatch(message, descriptor.correlationId);
        }
    }
}
} // namespace

int runChild() {
    umask(0077);
    Fd socket(kChildChannel);
    if (fcntl(socket.get(), F_SETFD, FD_CLOEXEC) < 0) throw std::runtime_error("missing bootstrap socket");
    Channel channel{socket.get(), 0, 0};
    channel.send({{"kind", "hello"}});
    pollfd control{socket.get(), POLLIN, 0};
    if (poll(&control, 1, kStartupMs) != 1) throw std::runtime_error("hub bootstrap timeout");
    Fd file, bell;
    const auto welcome = readPacket(socket.get(), &file, &bell);
    channel.epoch = welcome.at("epoch").get<uint64_t>();
    channel.incarnation = welcome.at("incarnation").get<uint64_t>();
    if (welcome.at("kind") != "welcome" || !channel.epoch || !channel.incarnation ||
        !welcome.at("participant").is_number_unsigned() || !welcome.at("generation").is_number_unsigned())
        throw std::runtime_error("invalid hub bootstrap");
    auto slab = root1::CoordinationSlab::createFromFd(file.get(), false);
    auto* slot = slab->findParticipantSlot(welcome.at("participant").get<uint64_t>());
    if (!slot || slab->header().epoch.load() != channel.epoch || slot->generation.load() != welcome.at("generation"))
        throw std::runtime_error("stale hub inbox");
    Fd writer(HubDirectory::lockState(welcome.at("directory"), welcome.at("id"), channel.epoch));
    control.revents = 0;
    if (poll(&control, 1, kStartupMs) != 1) throw std::runtime_error("hub code bootstrap timeout");
    Fd codeFd;
    auto code = channel.receiveCode(codeFd);
    auto image = std::make_shared<HubCode>(codeFd.get(), code.at("metadata"));
    codeFd.reset();
    HubProgram program(std::move(image), welcome.at("input"));
    return serve(channel, program, bell.get(), slot->mailbox);
}
} // namespace agentc::edict::hub
