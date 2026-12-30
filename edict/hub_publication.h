// Single-reader publication grants. Root1 owns visibility and leases;
// the supervisor owns the backing descriptors and launch-bound routing policy.
#pragma once

#include "hub_directory.h"
#include "hub_transport.h"
#include <chrono>
#include <map>
#include <set>

namespace agentc::edict::hub {
class HubPublications {
public:
    using Clock = std::chrono::steady_clock;
    struct Entry {
        enum class State { Staging, ReaderLost, Offered, Pinned } state = State::Staging;
        enum class RecipientState { Offered, Pinned };
        struct Recipient {
            std::string target;
            root1::MailboxDescriptor notification;
            RecipientState state = RecipientState::Offered;
        };
        uint64_t producer, reader, size, version;
        std::string target;
        std::map<uint64_t, Recipient> recipients;
        Clock::time_point deadline;
        root1::MailboxDescriptor notification;
        Json metadata, origin;
        Fd backing;
    };

    HubPublications(root1::Root1ResourceBroker& broker, HubDirectory& directory);
    ~HubPublications();
    // Only the supervisor assigns a stable layer to a replace-enabled route.
    uint32_t leaseStream();
    struct RecipientSpec { uint64_t incarnation; std::string target; };
    Entry* reserve(uint64_t producer, uint64_t reader, const std::string& target,
                   size_t size, root1::MailboxDescriptor notification, uint32_t stream = 0);
    Entry* reserve(uint64_t producer, const std::vector<RecipientSpec>& recipients,
                   size_t size, root1::MailboxDescriptor notification, uint32_t stream = 0);
    // Null only for a valid producer finishing a stage after all readers died.
    Entry* publish(uint64_t producer, uint32_t layer, uint64_t version, const Json& metadata);
    const Entry* acquire(uint64_t reader, uint32_t layer, uint64_t version, uint64_t generation);
    const Entry& pinned(uint64_t reader, uint32_t layer, uint64_t version) const;
    const root1::MailboxDescriptor& notification(uint64_t reader, uint32_t layer, uint64_t version) const;
    void release(uint64_t reader, uint32_t layer, uint64_t version);
    void abandon(uint64_t reader, uint32_t layer, uint64_t version);
    void retire(uint32_t layer, uint64_t version);
    bool expireStreamOffers(Clock::time_point now);
    // Number of pinned mappings reclaimed from this reader.
    size_t detach(uint64_t incarnation);
    Clock::time_point deadline() const;
    Json catalog() const;
private:
    root1::Root1ResourceBroker& broker_;
    HubDirectory& directory_;
    // Publication leases stay local, independent of logical resource grants.
    const root1::ParticipantId custodian_;
    uint64_t lastReservation_;
    std::set<uint32_t> streams_;
    using Key = std::pair<uint32_t, uint64_t>; // layer, version
    std::map<Key, Entry> entries_;
};
} // namespace agentc::edict::hub
