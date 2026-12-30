#include "hub_transport.h"
#include "hub_json.h"
#include "../core/root1_channel.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <system_error>

namespace agentc::edict::hub {
namespace {
constexpr uint32_t kReply = 1;
constexpr size_t kHeader = 10; // participant u64 LE, name length u8, op length u8

void checkSpawn(int error) {
    if (error) throw std::system_error(error, std::generic_category(), "spawn Edict service");
}
} // namespace

pid_t spawnService(Fd& parent) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) < 0)
        throw std::system_error(errno, std::generic_category(), "hub socketpair");
    parent.reset(pair[0]);
    Fd child(pair[1]);
    posix_spawn_file_actions_t actions;
    checkSpawn(posix_spawn_file_actions_init(&actions));
    pid_t pid = -1;
    try {
        checkSpawn(posix_spawn_file_actions_adddup2(&actions, child.get(), kChildChannel));
        checkSpawn(posix_spawn_file_actions_addclosefrom_np(&actions, kChildChannel + 1));
        checkSpawn(posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0));
        checkSpawn(posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0));
        char name[] = "edict", mode[] = "--hub-child";
        char* argv[] = {name, mode, nullptr};
        char* env[] = {nullptr};
        checkSpawn(posix_spawn(&pid, "/proc/self/exe", &actions, nullptr, argv, env));
    } catch (...) {
        posix_spawn_file_actions_destroy(&actions);
        throw;
    }
    posix_spawn_file_actions_destroy(&actions);
    return pid;
}

void Channel::send(Json packet, const std::vector<int>& rights) const {
    packet["version"] = 1;
    packet["epoch"] = epoch;
    packet["incarnation"] = incarnation;
    root1::sendPacket(fd, packet.dump(), rights);
}

namespace {
Json receiveFrame(int fd, Fd* mapping, Fd* bell, Fd* grant, bool codeOnly = false) {
    std::vector<int> rights;
    const auto body = root1::receivePacket(fd, rights);
    if (grant) grant->reset();
    if (grant && rights.size() == 1) {
        grant->reset(rights.front());
        rights.clear();
    }
    if (rights.size() != (mapping && bell ? 2u : 0u)) {
        for (int right : rights) close(right);
        throw std::runtime_error("unexpected hub descriptor count");
    }
    if (!rights.empty()) {
        mapping->reset(rights[0]);
        bell->reset(rights[1]);
    }
    auto packet = parseHubObject(body);
    // JSON's mixed integer/float equality can collapse distinct epochs
    // above 2^53. Check representation before comparing or narrowing IDs.
    if (!packet.at("version").is_number_unsigned() || packet.at("version") != 1 ||
        !packet.at("kind").is_string() || !packet.at("epoch").is_number_unsigned() ||
        !packet.at("incarnation").is_number_unsigned() ||
        (packet.contains("request") && !packet.at("request").is_number_unsigned()))
        throw std::runtime_error("invalid hub frame");
    const auto& kind = packet.at("kind");
    if ((kind == "code") != codeOnly) throw std::runtime_error("unexpected hub code frame");
    const bool needsFd = codeOnly || kind == "stage" || kind == "view";
    if (needsFd != (grant && grant->get() >= 0)) throw std::runtime_error("invalid hub descriptor grant");
    return packet;
}
} // namespace

Json readPacket(int fd, Fd* mapping, Fd* bell) {
    return receiveFrame(fd, mapping, bell, nullptr);
}

Json Channel::receive(Fd* grant) const {
    auto packet = receiveFrame(fd, nullptr, nullptr, grant);
    if (packet.at("epoch") != epoch || packet.at("incarnation") != incarnation)
        throw std::runtime_error("stale hub frame");
    return packet;
}

Json Channel::receiveCode(Fd& code) const {
    code.reset();
    Fd incoming;
    auto packet = receiveFrame(fd, nullptr, nullptr, &incoming, true);
    if (packet.at("epoch") != epoch || packet.at("incarnation") != incarnation)
        throw std::runtime_error("stale hub code frame");
    code.reset(incoming.release());
    return packet;
}

bool encodeMessage(root1::MailboxDescriptor& out, uint64_t sender, const std::string& name,
                   const std::string& op, const std::string& payload, bool reply) {
    if (name.empty() || kHeader + name.size() + op.size() + payload.size() > root1::kMailboxInlineBytes)
        return false;
    std::string bytes;
    for (unsigned i = 0; i < 8; ++i) bytes.push_back(static_cast<char>(sender >> (i * 8)));
    bytes.push_back(static_cast<char>(name.size()));
    bytes.push_back(static_cast<char>(op.size()));
    bytes += name;
    bytes += op;
    bytes += payload;
    out.eventKind = root1::MailboxEventKind::Message;
    out.flags = reply ? kReply : 0;
    return root1::setInlinePayload(out, bytes);
}

bool GrantDecoder::consume(const root1::MailboxDescriptor& d) {
    using Kind = root1::MailboxEventKind;
    if (d.eventKind == Kind::Message && !pending_) return false;
    const auto slot = d.resource.slabId;
    const auto& payload = d.payloadHandle;
    if (!slot || slot > root1::kCoordinationResourceSlots ||
        payload.layerId || payload.slabId || payload.offset || payload.generation ||
        !(d.resource == root1::ResourceKey{0, slot, 0, 0, 0, epoch_}) || d.flags || d.sequence <= last_)
        throw std::runtime_error("invalid hub resource descriptor");
    if (d.eventKind == Kind::OwnerDied && !pending_ && d.correlationId && !d.grantToken &&
        d.payloadKind == root1::MailboxPayloadKind::InlineBytes && d.inlineSize <= root1::kMailboxInlineBytes) {
        pending_ = d;
        return true;
    }
    if (d.eventKind != Kind::OwnershipGranted || d.grantToken != d.sequence || d.correlationId ||
        d.payloadKind != root1::MailboxPayloadKind::None || d.inlineSize ||
        (pending_ && (pending_->sequence != d.sequence || !(pending_->resource == d.resource))))
        throw std::runtime_error("invalid hub ownership grant");
    pending_.reset();
    last_ = d.sequence;
    return true;
}

Json decodeMessage(const root1::MailboxDescriptor& in) {
    const auto bytes = root1::inlinePayload(in);
    if (in.payloadKind == root1::MailboxPayloadKind::PublishedSlab) {
        if (in.eventKind != root1::MailboxEventKind::Message || in.flags || in.inlineSize || !in.grantToken ||
            !in.payloadHandle.layerId || !in.payloadHandle.generation || in.payloadHandle.offset ||
            in.payloadHandle.slabId != 1 || in.grantToken != in.correlationId)
            throw std::runtime_error("invalid publication descriptor");
        return {{"kind", "publication"}};
    }
    if (in.eventKind != root1::MailboxEventKind::Message || in.payloadKind != root1::MailboxPayloadKind::InlineBytes ||
        in.inlineSize != bytes.size() || bytes.size() < kHeader || in.flags > kReply)
        throw std::runtime_error("invalid hub descriptor");
    uint64_t sender = 0;
    for (unsigned i = 0; i < 8; ++i) sender |= uint64_t(static_cast<unsigned char>(bytes[i])) << (i * 8);
    const size_t n = static_cast<unsigned char>(bytes[8]);
    const size_t m = static_cast<unsigned char>(bytes[9]);
    if (!sender || !n || kHeader + n + m > bytes.size()) throw std::runtime_error("invalid hub sender");
    return {{"kind", in.flags == kReply ? "reply" : "message"}, {"participant", std::to_string(sender)},
            {"from", bytes.substr(kHeader, n)}, {"op", bytes.substr(kHeader + n, m)},
            {"payload", bytes.substr(kHeader + n + m)}, {"correlation", std::to_string(in.correlationId)}};
}
} // namespace agentc::edict::hub
