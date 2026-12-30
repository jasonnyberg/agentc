// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hub_readers.h"

#include <algorithm>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>

namespace agentc::edict::hub {
namespace {
using namespace std::chrono_literals;
constexpr size_t maxPeers = 32;

void watch(int epoll, int fd, uint64_t key) {
    epoll_event event{};
    event.events = EPOLLIN | EPOLLRDHUP;
    event.data.u64 = key;
    if (epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event))
        throw std::system_error(errno, std::generic_category(), "watch hub reader");
}

// A slow or disconnected client can lose its own admission, never the hub.
bool sendTo(const Channel& channel, const Json& packet, const std::vector<int>& rights = {}) {
    try { channel.send(packet, rights); return true; }
    catch (const std::system_error&) { return false; }
}
}

HubReaders::~HubReaders() { closeAll(); }

void HubReaders::configure(const Json& rules, const std::set<std::string>& managed, bool enabled) {
    if (!rules.is_array() || rules.size() + rules_.size() > maxPeers) throw std::runtime_error("invalid hub readers");
    for (const auto& def : rules) {
        const auto name = def.at("id").get<std::string>();
        Rule rule{def.at("from"), def.at("op"), enabled, enabled};
        if (def.size() != 3 || !HubDirectory::validId(name) || managed.count(name) ||
            !managed.count(rule.from) || !HubDirectory::validId(rule.op) ||
            rule.from.size() + rule.op.size() + 10 > root1::kMailboxInlineBytes ||
            !rules_.emplace(name, rule).second) throw std::runtime_error("invalid reader policy");
    }
}

void HubReaders::restoreMembership() {
    if (!peers_.empty()) throw std::logic_error("cannot restore membership with live readers");
    for (auto& [id, rule] : rules_) rule.enabled = rule.initial;
    for (const auto& change : store_.readerChanges())
        setEnabled(change.at("id"), change.at("operation") == "reader_add");
}

void HubReaders::setEnabled(const std::string& id, bool enabled) {
    auto rule = rules_.find(id);
    if (rule == rules_.end() || rule->second.enabled == enabled)
        throw std::runtime_error("invalid reader membership transition");
    rule->second.enabled = enabled;
    if (enabled) return;
    // Fence even an accepted client that has not yet confirmed its inbox.
    for (auto it = peers_.begin(); it != peers_.end();) {
        if (it->second.id == id) drop((it++)->first, false);
        else ++it;
    }
}

Json HubReaders::definitions() const {
    auto result = Json::array();
    for (const auto& [id, rule] : rules_)
        if (rule.enabled) result.push_back({{"id", id}, {"from", rule.from}, {"op", rule.op}});
    return result;
}

bool HubReaders::start(int epoll) {
    if (rules_.empty() || listener_.get() >= 0) return false;
    epoll_ = epoll;
    listener_.reset(store_.listenControl());
    watch(epoll_, listener_.get(), tag);
    return true;
}

void HubReaders::acceptPeer(uint64_t& next) {
    const int fd = accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
        if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED) return;
        throw std::system_error(errno, std::generic_category(), "accept hub reader");
    }
    Fd socket(fd);
    ucred peer{};
    socklen_t length = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) || length != sizeof(peer) ||
        peer.uid != geteuid() || peer.pid <= 0 || peers_.size() >= maxPeers) return;
    if (next >= tag - 1) throw std::overflow_error("hub incarnation exhausted");
    auto& client = peers_.try_emplace(++next).first->second;
    client.socket.reset(socket.release());
    client.deadline = Clock::now() + 5s;
    watch(epoll_, fd, tag | next);
}

void HubReaders::drop(uint64_t incarnation, bool commit, Fd* reply) {
    auto it = peers_.find(incarnation);
    if (it == peers_.end()) return;
    auto& peer = it->second;
    const auto name = peer.id;
    const bool live = peer.phase >= Phase::Waiting;
    epoll_ctl(epoll_, EPOLL_CTL_DEL, peer.socket.get(), nullptr);
    if (reply) reply->reset(peer.socket.release());
    if (peer.participant) broker_.detachRemoteParticipant(peer.participant);
    // Never reset or reuse this reader's backing, even if it kept a mapping.
    const auto pins = live ? publications_.detach(incarnation) : 0;
    peers_.erase(it);
    if (live && commit) {
        checkpoint();
        report({{"kind", "left"}, {"id", name}, {"incarnation", incarnation}, {"pins_reclaimed", pins}});
    }
}

void HubReaders::closeAll() {
    listener_.reset();
    while (!peers_.empty()) drop(peers_.begin()->first, false);
}

void HubReaders::producerDetached(const std::string& producer) {
    // A replacement must never receive release events for its predecessor.
    // The supervisor checkpoints both withdrawals together on retirement.
    for (auto it = peers_.begin(); it != peers_.end();) {
        const auto& peer = it->second;
        if (peer.phase >= Phase::Waiting && rules_.at(peer.id).from == producer)
            drop((it++)->first, false);
        else ++it;
    }
}

HubReaders::Clock::time_point HubReaders::deadline() const {
    auto due = Clock::time_point::max();
    for (const auto& [id, peer] : peers_) due = std::min(due, peer.deadline);
    return due;
}

bool HubReaders::expire(Clock::time_point now) {
    bool changed = false;
    for (auto it = peers_.begin(); it != peers_.end();) {
        if (it->second.deadline > now) { ++it; continue; }
        changed |= it->second.phase >= Phase::Waiting;
        drop((it++)->first, false);
    }
    return changed;
}

void HubReaders::appendLive(Json& live) const {
    for (const auto& [id, peer] : peers_) {
        if (peer.phase < Phase::Waiting) continue;
        live[peer.id] = {{"incarnation", id}, {"participant", peer.participant},
                         {"generation", peer.generation}, {"role", "reader"}};
    }
}

uint64_t HubReaders::destination(const std::string& producer, const std::string& target,
                                 const std::string& op, uint64_t incarnation) const {
    auto rule = rules_.find(target);
    if (rule == rules_.end() || !rule->second.enabled || rule->second.from != producer || rule->second.op != op) return 0;
    auto it = peers_.find(incarnation);
    if (it == peers_.end() || it->second.id != target || it->second.phase != Phase::Waiting) return 0;
    return incarnation;
}

bool HubReaders::deliver(HubPublications::Entry& item) {
    auto it = peers_.find(item.reader);
    if (it == peers_.end() || it->second.id != item.target || it->second.phase != Phase::Waiting) return false;
    auto& peer = it->second;
    item.notification.sequence = 1;
    if (!broker_.sendMailboxDescriptor(peer.participant, item.notification)) return false;
    peer.phase = Phase::Offered;
    peer.layer = item.notification.payloadHandle.layerId;
    peer.version = item.version;
    peer.producer = item.producer;
    return true;
}

void HubReaders::handle(uint64_t event, uint32_t flags, uint64_t& next, const Notify& notify) {
    if (event == tag) return acceptPeer(next);
    const auto incarnation = event & ~tag;
    auto it = peers_.find(incarnation);
    if (it == peers_.end()) return; // stale epoll event after timeout
    auto& peer = it->second;
    if ((flags & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) || peer.deadline <= Clock::now())
        return drop(incarnation, true);
    Channel channel{peer.socket.get(), store_.epoch(), peer.phase == Phase::Hello ? 0 : incarnation};
    Json frame;
    try { frame = channel.receive(); }
    catch (const std::exception&) { return drop(incarnation, true); }
    const auto& kind = frame.at("kind");
    auto finish = [&](const Json& response) {
        // Keep just the connection alive until the withdrawal is committed.
        Fd reply;
        drop(incarnation, true, &reply);
        sendTo(channel, response);
    };
    auto reject = [&](const char* reason) {
        finish({{"kind", "error"}, {"error", reason}});
    };
    if (peer.phase == Phase::Hello) {
        if (kind == "status" && frame.size() == 4) {
            Json live = Json::object();
            appendLive(live);
            sendTo(channel, {{"kind", "status"}, {"active_readers", live.size()}});
            return drop(incarnation, false);
        }
        if (kind != "register" || frame.size() != 5 || !frame.contains("id") || !frame.at("id").is_string())
            return reject("denied");
        const auto name = frame.at("id").get<std::string>();
        auto rule = rules_.find(name);
        if (rule == rules_.end() || !rule->second.enabled) return reject("denied");
        for (const auto& [id, other] : peers_) if (other.id == name) return reject("busy");
        peer.id = name;
        // The sole reader advances its private ring head. Seal the extent
        // before passing the RW coordination FD; payload FDs are read-only.
        Fd file(memfd_create("hub-reader", MFD_CLOEXEC | MFD_ALLOW_SEALING));
        if (file.get() < 0) return reject("unavailable");
        peer.slab = root1::CoordinationSlab::createFromFd(file.get(), true);
        peer.slab->header().epoch.store(store_.epoch());
        if (fcntl(file.get(), F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)) return reject("unavailable");
        peer.participant = broker_.registerRemoteParticipant(*peer.slab);
        peer.generation = peer.slab->findParticipantSlot(peer.participant)->generation.load();
        peer.phase = Phase::Ready;
        if (!sendTo(channel, {{"kind", "accepted"}, {"binding", incarnation}})) return drop(incarnation, false);
        channel.incarnation = incarnation;
        if (!sendTo(channel, {{"kind", "welcome"}, {"id", name}, {"participant", peer.participant},
                              {"generation", peer.generation}}, {file.get(), broker_.participantEventFd(peer.participant)}))
            return drop(incarnation, false);
        return;
    }
    const auto& rule = rules_.at(peer.id);
    if (peer.phase == Phase::Ready && kind == "ready" && frame.size() == 4) {
        peer.phase = Phase::Waiting;
        checkpoint();
        if (!notify(rule.from, {{"kind", "reader_joined"}, {"reader", peer.id}, {"op", rule.op},
                                {"reader_incarnation", incarnation}})) return reject("unavailable");
        report({{"kind", "joined"}, {"id", peer.id}, {"incarnation", incarnation}, {"participant", peer.participant}});
        return;
    }
    if (kind == "deregister" && frame.size() == 4) return finish({{"kind", "left"}});
    if (kind != "acquire" && kind != "release") return reject("denied");
    auto matches = [&](const char* field, uint64_t expected) {
        return frame.contains(field) && frame.at(field).is_number_unsigned() && frame.at(field) == expected;
    };
    if (!matches("layer", peer.layer) || !matches("publication", peer.version)) return reject("stale_publication");
    if (peer.phase == Phase::Offered && kind == "acquire" && frame.size() == 7 && matches("generation", peer.producer)) {
        const auto* item = publications_.acquire(incarnation, peer.layer, peer.version, peer.producer);
        if (!item) return reject("stale_publication");
        peer.phase = Phase::Pinned;
        checkpoint();
        if (!sendTo(channel, {{"kind", "view"}, {"layer", peer.layer}, {"publication", peer.version},
                              {"metadata", item->metadata}}, {item->backing.get()})) drop(incarnation, true);
        return;
    }
    if (peer.phase == Phase::Pinned && kind == "release" && frame.size() == 6) {
        const auto name = peer.id;
        publications_.retire(peer.layer, peer.version);
        finish({{"kind", "released"}, {"publication", peer.version}});
        notify(rule.from, {{"kind", "reader_released"}, {"reader", name}, {"reader_incarnation", incarnation}});
        return;
    }
    reject("denied");
}
} // namespace agentc::edict::hub
