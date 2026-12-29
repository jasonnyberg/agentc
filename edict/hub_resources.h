// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "hub_transport.h"
#include <chrono>
#include <map>
#include <set>

namespace agentc::edict::hub {

// One supervisor thread. Root1 owns queues, tokens and ownership words. We
// supply root policy, service names and deadlines, including time in the ring.
class HubResources {
public:
    using Clock = std::chrono::steady_clock;
    HubResources(root1::Root1ResourceBroker& broker, uint64_t epoch) : broker_(broker), epoch_(epoch) {}
    void configure(const Json& definitions, const std::set<std::string>& services);
    void bind(const std::string& service, uint64_t participant);
    // A null response means the grant is delivered only through the inbox.
    Json action(uint64_t participant, const Json& body);
    Json claim(uint64_t participant, uint64_t slot, uint64_t token);
    // Call immediately after broker detach; a queued successor may already own the word.
    void detached(uint64_t participant);
    Clock::time_point deadline() const;
    Json expire(Clock::time_point now);
    Json owners() const;

private:
    struct Entry {
        root1::ResourceKey key;
        root1::ResourceState state;
        std::set<std::string> allowed;
        std::chrono::milliseconds duration{5000};
        Clock::time_point deadline = Clock::time_point::max();
        uint64_t owner = 0, claimed = 0;
        const char* cause = "acquire";
        void transferred(const char* why, Clock::time_point now);
    };
    root1::Root1ResourceBroker& broker_;
    const uint64_t epoch_;
    std::map<std::string, Entry> entries_;
};

} // namespace agentc::edict::hub
