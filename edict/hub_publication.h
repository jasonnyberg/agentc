// One-shot, single-reader publication grants. Root1 owns visibility and leases;
// the supervisor owns the backing descriptors and launch-bound routing policy.
#pragma once

#include "hub_directory.h"
#include "hub_transport.h"
#include <chrono>
#include <map>

namespace agentc::edict::hub {
class HubPublications {
public:
    using Clock = std::chrono::steady_clock;
    struct Entry {
        enum class State { Staging, Offered, Pinned } state = State::Staging;
        uint64_t producer, reader, size, version;
        std::string target;
        Clock::time_point deadline;
        root1::MailboxDescriptor notification;
        Json metadata, origin;
        Fd backing;
    };

    HubPublications(root1::Root1ResourceBroker& broker, HubDirectory& directory);
    // A null return indicates capacity pressure; no payload bytes cross this API.
    Entry* reserve(uint64_t producer, uint64_t reader, const std::string& target,
                   size_t size, root1::MailboxDescriptor notification);
    Entry& publish(uint64_t producer, uint32_t layer, uint64_t version, const Json& metadata);
    const Entry* acquire(uint64_t reader, uint32_t layer, uint64_t version, uint64_t generation);
    const Entry& pinned(uint64_t reader, uint32_t layer, uint64_t version) const;
    void retire(uint32_t layer);
    void detach(uint64_t incarnation);
    Clock::time_point deadline() const;
    Json catalog() const;
private:
    root1::Root1ResourceBroker& broker_;
    HubDirectory& directory_;
    // Local custodian only. Remote participants never become ResourceState owners.
    const root1::ParticipantId custodian_;
    std::map<uint32_t, Entry> entries_;
};
} // namespace agentc::edict::hub
