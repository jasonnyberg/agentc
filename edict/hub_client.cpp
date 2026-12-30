// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hub_runtime.h"
#include "hub_directory.h"
#include "hub_payload.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <poll.h>
#include <sys/eventfd.h>

namespace agentc::edict::hub {
int runHubClient(const std::string& directory, const char* reader) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(kStartupMs);
    uint64_t epoch = 0;
    Fd socket(HubDirectory::connectControl(directory, epoch));
    Channel channel{socket.get(), epoch, 0};
    auto waitFor = [&](int target) {
        for (;;) {
            pollfd fds[] = {{target, POLLIN, 0}, {target == socket.get() ? -1 : socket.get(), POLLIN, 0}};
            const auto ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (ms <= 0) throw std::runtime_error("hub reader timeout");
            const int n = poll(fds, 2, ms);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0 || !(fds[0].revents & POLLIN)) throw std::runtime_error("hub reader unavailable");
            return;
        }
    };
    if (reader) channel.send({{"kind", "register"}, {"id", reader}});
    else channel.send({{"kind", "status"}});
    waitFor(socket.get());
    const auto response = channel.receive();
    if (response.at("kind") == "error" || !reader) {
        std::cout << response.dump() << '\n';
        return response.at("kind") == "status" && !reader ? 0 : 1;
    }
    if (response.at("kind") != "accepted" || !response.at("binding").is_number_unsigned() || response.at("binding") == 0)
        throw std::runtime_error("invalid reader admission");
    channel.incarnation = response.at("binding");
    Fd file, bell;
    waitFor(socket.get());
    const auto welcome = readPacket(socket.get(), &file, &bell);
    if (welcome.at("kind") != "welcome" || welcome.at("epoch") != epoch || welcome.at("id") != reader ||
        welcome.at("incarnation") != channel.incarnation || !welcome.at("participant").is_number_unsigned() ||
        !welcome.at("generation").is_number_unsigned()) throw std::runtime_error("invalid reader binding");
    auto slab = root1::CoordinationSlab::createFromFd(file.get(), false);
    auto* slot = slab->findParticipantSlot(welcome.at("participant"));
    if (!slot || slab->header().epoch.load() != epoch || slot->generation.load() != welcome.at("generation"))
        throw std::runtime_error("stale reader binding");
    channel.send({{"kind", "ready"}});
    waitFor(bell.get());
    eventfd_t count;
    root1::MailboxDescriptor d;
    if (eventfd_read(bell.get(), &count) || !slot->mailbox.tryPop(d) || d.sequence != 1 ||
        decodeMessage(d).at("kind") != "publication") throw std::runtime_error("invalid reader notification");
    channel.send({{"kind", "acquire"}, {"layer", d.payloadHandle.layerId}, {"publication", d.grantToken},
                  {"generation", d.payloadHandle.generation}});
    waitFor(socket.get());
    Fd backing;
    const auto frame = channel.receive(&backing);
    if (frame.at("kind") != "view" || frame.at("layer") != d.payloadHandle.layerId ||
        frame.at("publication") != d.grantToken) throw std::runtime_error("reader grant unavailable");
    const auto& meta = frame.at("metadata");
    Json result = {{"kind", "read"}, {"epoch", epoch}, {"incarnation", channel.incarnation},
                   {"participant", welcome.at("participant")}, {"publication", d.grantToken},
                   {"dev", meta.at("dev")}, {"ino", meta.at("ino")}, {"size", meta.at("size")}};
    {
        PayloadView view(backing.get(), meta);
        backing.reset();
        const auto length = std::min<size_t>(8, view.size());
        result["tail"] = view.slice(view.size() - length, length);
    }
    channel.send({{"kind", "release"}, {"layer", d.payloadHandle.layerId}, {"publication", d.grantToken}});
    waitFor(socket.get());
    const auto ack = channel.receive();
    if (ack.at("kind") != "released" || ack.at("publication") != d.grantToken)
        throw std::runtime_error("reader release unconfirmed");
    std::cout << result.dump(-1, ' ', false, Json::error_handler_t::replace) << '\n';
    return 0;
}
} // namespace agentc::edict::hub
