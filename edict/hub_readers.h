// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "hub_publication.h"
#include <chrono>
#include <functional>
#include <map>
#include <set>

namespace agentc::edict::hub {

// Independent clients are not managed workers. They have no VM command
// channel, writer lock, resource authority or process lifecycle privileges.
class HubReaders {
public:
    using Clock = std::chrono::steady_clock;
    using Notify = std::function<bool(const std::string&, const Json&)>;
    static constexpr uint64_t tag = uint64_t{1} << 63;
    HubReaders(HubDirectory& store, root1::Root1ResourceBroker& broker, HubPublications& publications)
        : store_(store), broker_(broker), publications_(publications) {}
    ~HubReaders();
    void configure(const Json& rules, const std::set<std::string>& managed, bool enabled = true);
    void restoreMembership();
    void setEnabled(const std::string& id, bool enabled);
    Json definitions() const;
    bool start(int epoll);
    void closeAll();
    void producerDetached(const std::string& producer);
    void handle(uint64_t event, uint32_t flags, uint64_t& nextIncarnation, const Notify& notify);
    Clock::time_point deadline() const;
    bool expire(Clock::time_point now);
    void appendLive(Json& live) const;
    uint64_t destination(const std::string& producer, const std::string& target,
                         const std::string& op, uint64_t incarnation) const;
    bool deliver(HubPublications::Entry& item);
    std::function<void()> checkpoint;
    std::function<void(const Json&)> report;
private:
    enum class Phase { Hello, Ready, Waiting, Offered, Pinned };
    struct Peer {
        Fd socket;
        uint64_t participant = 0, generation = 0;
        std::unique_ptr<root1::CoordinationSlab> slab;
        Clock::time_point deadline;
        Phase phase = Phase::Hello;
        std::string id;
        uint32_t layer = 0;
        uint64_t version = 0, producer = 0;
    };
    struct Rule { std::string from, op; bool initial, enabled; };
    void acceptPeer(uint64_t& nextIncarnation);
    void drop(uint64_t incarnation, bool commit, Fd* reply = nullptr);
    HubDirectory& store_;
    root1::Root1ResourceBroker& broker_;
    HubPublications& publications_;
    Fd listener_;
    int epoll_ = -1;
    std::map<std::string, Rule> rules_;
    std::map<uint64_t, Peer> peers_;
};
} // namespace agentc::edict::hub
