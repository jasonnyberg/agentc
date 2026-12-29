#include "hub_runtime.h"
#include "hub_directory.h"
#include "hub_program.h"
#include "hub_transport.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>

namespace agentc::edict::hub {
namespace {
int serve(const Channel& channel, HubProgram& program, int bell, root1::MailboxRing& inbox) {
    bool started = false;
    uint64_t sequence = 0, request = 0;
    auto dispatch = [&](const Json& event, uint64_t correlation) {
        auto action = program.turn(event);
        const auto name = action.at("action").get<std::string>();
        if (name == "none") return;
        // Never let script data choose a sender, a correlation or a protocol frame.
        if (name == "reply" && event.at("kind") != "message")
            throw std::runtime_error("reply outside request");
        channel.send({{"kind", "action"}, {"request", ++request}, {"body", action},
                      {"correlation", name == "reply" ? correlation : 0}});
    };
    channel.send({{"kind", "ready"}});
    for (;;) {
        pollfd fds[] = {{channel.fd, POLLIN, 0}, {bell, POLLIN, 0}};
        // Control (including stop/EOF) has priority even with a continuously full inbox.
        const int count = poll(fds, 2, started && !inbox.empty() ? 0 : -1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 || (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
            throw std::runtime_error("lost hub connection");
        if (fds[0].revents & POLLIN) {
            const auto event = channel.receive();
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
            } else if (kind == "error" && started) {
                dispatch(event, 0);
            } else {
                throw std::runtime_error("unexpected hub command");
            }
        }
        if (!started) continue;
        if (fds[1].revents) {
            eventfd_t ignored;
            while (eventfd_read(bell, &ignored) < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN) break;
                throw std::runtime_error("hub doorbell read failed");
            }
        }
        root1::MailboxDescriptor descriptor;
        for (unsigned i = 0; i < 16 && inbox.tryPop(descriptor); ++i) {
            if (descriptor.sequence != ++sequence) throw std::runtime_error("out-of-order hub message");
            dispatch(decodeMessage(descriptor), descriptor.correlationId);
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
    if (welcome.at("kind") != "welcome" || !channel.epoch || !channel.incarnation)
        throw std::runtime_error("invalid hub bootstrap");
    auto slab = root1::CoordinationSlab::createFromFd(file.get(), false);
    auto* slot = slab->findParticipantSlot(welcome.at("participant").get<uint64_t>());
    if (!slot || slab->header().epoch.load() != channel.epoch || slot->generation.load() != welcome.at("generation"))
        throw std::runtime_error("stale hub inbox");
    Fd writer(HubDirectory::lockState(welcome.at("directory"), welcome.at("id")));
    HubProgram program(welcome.at("source"), welcome.at("input"));
    return serve(channel, program, bell.get(), slot->mailbox);
}
} // namespace agentc::edict::hub
