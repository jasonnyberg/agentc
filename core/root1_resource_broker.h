// This file is part of AgentC.
//
// AgentC is free software: you can redistribute it and/or modify
// it under the terms of the GNU Lesser General Public License as
// published by the Free Software Foundation, either version 3 of
// the License, or (at your option) any later version.
//
// AgentC is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU Lesser General Public License for more details.
//
// You should have received a copy of the GNU Lesser General Public
// License along with AgentC. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <sys/types.h>

namespace agentc::root1 {

using ParticipantId = uint64_t;
using GrantToken = uint64_t;
using PublicationLayerId = uint32_t;

struct ResourceKey {
    uint32_t layerId = 0;
    uint32_t slabId = 0;
    uint32_t offset = 0;
    uint16_t allocatorKind = 0;
    uint16_t fieldId = 0;
    uint64_t generation = 0;

    bool operator==(const ResourceKey& other) const;
};

struct ResourceKeyHash {
    size_t operator()(const ResourceKey& key) const;
};

class ResourceState {
public:
    ResourceState() = default;
    ResourceState(const ResourceState&) = delete;
    ResourceState& operator=(const ResourceState&) = delete;

    uint64_t raw() const;
    ParticipantId owner() const;
    bool isOwned() const;
    bool isContended() const;
    void reset();

private:
    friend class Root1ResourceBroker;

    static constexpr uint64_t kContendedBit = 1ull << 63;
    static constexpr uint64_t kOwnerMask = ~kContendedBit;
    // Store the remote tag one bit lower inside the word. The participant
    // serial never uses either tag bit, even for reconstructed participants.
    static constexpr uint64_t kRemoteOwnerBit = 1ull << 62;
    static uint64_t encodeOwner(ParticipantId participant);

    std::atomic<uint64_t> word_{0};
};

enum class AcquireStatus {
    Acquired,
    Queued,
    InvalidParticipant,
    WouldBlock,
};

enum class MailboxEventKind : uint16_t {
    None = 0,
    Message = 1,
    OwnershipGranted = 2,
    Progress = 3,
    Complete = 4,
    Error = 5,
    Cancelled = 6,
    Backpressure = 7,
    OwnerDied = 8,
};

enum class MailboxPayloadKind : uint16_t {
    None = 0,
    InlineBytes = 1,
    Json = 2,
    PublishedSlab = 3,
    BlobHandle = 4,
};

struct SlabPayloadHandle {
    uint32_t layerId = 0;
    uint32_t slabId = 0;
    uint32_t offset = 0;
    uint64_t generation = 0;
};

enum class PublicationPermission : uint16_t {
    None = 0,
    ReadOnly = 1,
};

// FNV-1a digest of the exact manifest bytes, including the fnv1a64: prefix.
std::string publicationHash(std::string_view bytes);

struct PublicationDescriptor {
    PublicationLayerId layerId = 0;
    ParticipantId owner = 0;
    uint64_t epoch = 0;
    std::string manifestPath;
    std::string manifestHash;
    std::string rootDescriptor;
    SlabPayloadHandle rootHandle;
    PublicationPermission permission = PublicationPermission::ReadOnly;
    bool immutable = true;
};

constexpr size_t kMailboxInlineBytes = 96;
constexpr size_t kMailboxRingCapacity = 64;

struct MailboxDescriptor {
    uint64_t sequence = 0;
    uint64_t correlationId = 0;
    GrantToken grantToken = 0;
    ResourceKey resource;
    SlabPayloadHandle payloadHandle;
    MailboxEventKind eventKind = MailboxEventKind::None;
    MailboxPayloadKind payloadKind = MailboxPayloadKind::None;
    uint32_t flags = 0;
    uint32_t inlineSize = 0;
    std::array<char, kMailboxInlineBytes> inlineBytes{};
};

bool setInlinePayload(MailboxDescriptor& descriptor, std::string_view payload);
std::string_view inlinePayload(const MailboxDescriptor& descriptor);

class MailboxRing {
public:
    bool tryPush(const MailboxDescriptor& descriptor);
    bool tryPop(MailboxDescriptor& descriptor);
    void resetForTests();
    size_t capacity() const;
    size_t approximateSize() const;
    bool empty() const;
    bool full() const;

private:
    std::atomic<uint64_t> head_{0};
    std::atomic<uint64_t> tail_{0};
    std::array<MailboxDescriptor, kMailboxRingCapacity> slots_{};
};

constexpr uint32_t kCoordinationSlabMagic = 0x52314353; // R1CS
constexpr uint32_t kCoordinationSlabVersion = 1;
constexpr size_t kCoordinationParticipantSlots = 16;
constexpr size_t kCoordinationResourceSlots = 64;

struct CoordinationSlabHeader {
    uint32_t magic = kCoordinationSlabMagic;
    uint32_t version = kCoordinationSlabVersion;
    uint32_t headerBytes = 0;
    uint32_t participantSlots = static_cast<uint32_t>(kCoordinationParticipantSlots);
    uint32_t resourceSlots = static_cast<uint32_t>(kCoordinationResourceSlots);
    uint32_t mailboxRingCapacity = static_cast<uint32_t>(kMailboxRingCapacity);
    uint64_t mappingBytes = 0;
    std::atomic<uint64_t> epoch{1};
};

struct CoordinationParticipantSlot {
    std::atomic<ParticipantId> participantId{0};
    std::atomic<uint64_t> generation{0};
    MailboxRing mailbox;
};

struct CoordinationResourceSlot {
    std::atomic<uint64_t> occupied{0};
    ResourceKey key;
    ResourceState state;
};

struct CoordinationSlabLayout {
    CoordinationSlabHeader header;
    std::array<CoordinationParticipantSlot, kCoordinationParticipantSlots> participants;
    std::array<CoordinationResourceSlot, kCoordinationResourceSlots> resources;
};

class CoordinationSlab {
public:
    static std::unique_ptr<CoordinationSlab> createAnonymousForTests();
    static std::unique_ptr<CoordinationSlab> createFileBacked(const std::string& path, bool reset);
    // Borrows fd. Reset requires exclusive use of a new empty RW file;
    // attach never resizes or initializes an existing mapping.
    static std::unique_ptr<CoordinationSlab> createFromFd(int fd, bool reset);

    ~CoordinationSlab();

    CoordinationSlab(const CoordinationSlab&) = delete;
    CoordinationSlab& operator=(const CoordinationSlab&) = delete;

    bool valid() const;
    bool flush();
    size_t mappingSize() const;
    CoordinationSlabHeader& header();
    const CoordinationSlabHeader& header() const;

    CoordinationParticipantSlot* participantSlot(size_t index);
    CoordinationParticipantSlot* findParticipantSlot(ParticipantId participant);
    CoordinationParticipantSlot* allocateParticipantSlot(ParticipantId participant);

    CoordinationResourceSlot* resourceSlot(size_t index);
    CoordinationResourceSlot* findResourceSlot(const ResourceKey& key);
    CoordinationResourceSlot* allocateResourceSlot(const ResourceKey& key);
    ResourceState* resourceState(const ResourceKey& key);

private:
    void mapFile(bool reset, bool strict);
    CoordinationSlab(void* mapping, size_t mappingBytes, int fd, bool fileBacked);

    CoordinationSlabLayout* layout_ = nullptr;
    size_t mappingBytes_ = 0;
    int fd_ = -1;
    bool fileBacked_ = false;
};

enum class BrokerEventKind {
    OwnershipGranted,
    MailboxMessage,
};

struct BrokerEvent {
    BrokerEventKind kind = BrokerEventKind::MailboxMessage;
    ResourceKey resource;
    GrantToken grantToken = 0;
    uint64_t sequence = 0;
    std::string payload;
};

class Root1ResourceBroker {
public:
    Root1ResourceBroker();
    ~Root1ResourceBroker();

    Root1ResourceBroker(const Root1ResourceBroker&) = delete;
    Root1ResourceBroker& operator=(const Root1ResourceBroker&) = delete;

    bool available() const;

    ParticipantId registerParticipant();
    ParticipantId registerParticipantOnSlab(CoordinationSlab& slab);
    // Outbound descriptor inbox only. Pass the borrowed eventfd to the sole
    // reader; detach after it exits and before destroying the slab.
    ParticipantId registerRemoteParticipant(CoordinationSlab& slab);
    void detachRemoteParticipant(ParticipantId participant);
    bool reconstructParticipantFromSlab(CoordinationSlab& slab, ParticipantId participant, bool notifyPending = true);
    std::vector<ParticipantId> reconstructParticipantsFromSlab(CoordinationSlab& slab, bool notifyPending = true);
    bool hasParticipant(ParticipantId participant) const;
    int participantEventFd(ParticipantId participant) const;
    bool attachParticipantPid(ParticipantId participant, pid_t pid);

    // Root-only authorization, scoped to this live inbox and exact resource.
    // Keep the broker-side state alive through detach. No writable mapping
    // is granted. Keyless tryAcquire remains local-only.
    bool authorizeRemoteResource(ParticipantId participant, const ResourceKey& key, ResourceState& state);
    bool tryAcquire(ResourceState& state, ParticipantId participant) const;
    // A new remote acquisition delivers a token, even when uncontended.
    // Repeating a live request is idempotent. A failed notification after
    // enqueue throws and fences the reader; reap and detach, never replay.
    // WouldBlock accepts no wait or ownership change; retry after draining.
    AcquireStatus acquireOrQueue(const ResourceKey& key, ResourceState& state, ParticipantId participant);
    bool hasRemoteGrant(const ResourceKey& key, ParticipantId owner, GrantToken token) const;
    bool release(const ResourceKey& key, ResourceState& state, ParticipantId owner, GrantToken token = 0);
    bool recoverAbandonedResource(const ResourceKey& key,
                                  ResourceState& state,
                                  ParticipantId abandonedOwner,
                                  std::string reason = {});
    bool registerLease(const ResourceKey& key,
                       ResourceState& state,
                       ParticipantId owner,
                       uint64_t expiresAtTick);
    bool renewLease(const ResourceKey& key,
                    ParticipantId owner,
                    uint64_t expiresAtTick,
                    GrantToken token = 0);
    size_t heartbeatParticipant(ParticipantId owner, uint64_t expiresAtTick);
    std::vector<ResourceKey> recoverExpiredLeases(uint64_t nowTick,
                                                  std::string reason = {});
    std::vector<ResourceKey> recoverParticipantLeases(ParticipantId owner,
                                                      std::string reason = {});

    PublicationLayerId leasePublicationLayer(ParticipantId owner, uint64_t expiresAtTick);
    bool renewPublicationLease(PublicationLayerId layerId,
                               ParticipantId owner,
                               uint64_t expiresAtTick);
    bool registerPublication(const PublicationDescriptor& publication,
                             std::string* error = nullptr);
    std::optional<PublicationDescriptor> lookupPublication(PublicationLayerId layerId) const;
    // Remove only the named offer, retaining the lease and its epoch floor.
    bool withdrawPublication(PublicationLayerId layerId, ParticipantId owner, uint64_t epoch);
    bool retirePublication(PublicationLayerId layerId, ParticipantId owner);
    std::vector<PublicationLayerId> recoverExpiredPublicationLeases(uint64_t nowTick);

    bool sendMailboxMessage(ParticipantId participant, std::string payload, uint64_t sequence = 0);
    // False means not queued. A permanent remote wake error throws after
    // enqueue: delivery is uncertain, so the caller must not retry.
    bool sendMailboxDescriptor(ParticipantId participant, const MailboxDescriptor& descriptor);
    bool sendCancellation(ParticipantId participant, uint64_t correlationId, std::string reason = {});
    bool sendBackpressure(ParticipantId participant, uint64_t correlationId, std::string reason = {});
    std::vector<ParticipantId> pollReadyParticipants(int timeoutMs, size_t maxEvents = 16);
    std::vector<BrokerEvent> drainMailbox(ParticipantId participant);
    std::vector<MailboxDescriptor> drainMailboxDescriptors(ParticipantId participant);

private:
    // Public remote IDs use the high bit. Never store them directly in a word.
    static constexpr ParticipantId kRemoteBit = ResourceState::kContendedBit;

    struct RemoteInbox {
        CoordinationParticipantSlot* slot = nullptr;
        int eventFd = -1;
        uint64_t generation = 0;
        bool fenced = false;
        std::unordered_map<ResourceKey, ResourceState*, ResourceKeyHash> permissions;
    };

    struct ParticipantRecord {
        int eventFd = -1;
        std::vector<BrokerEvent> mailbox;
        std::unique_ptr<MailboxRing> ownedDescriptorMailbox;
        MailboxRing* descriptorMailbox = nullptr;
        int pidFd = -1;
        bool pidDeathReported = false;
    };

    struct LeaseRecord {
        ResourceState* state = nullptr;
        ParticipantId owner = 0;
        uint64_t expiresAtTick = 0;
        GrantToken token = 0;
    };

    struct WaitQueue {
        ResourceState* state = nullptr;
        std::deque<ParticipantId> participants;
    };

    struct PublicationLeaseRecord {
        ParticipantId owner = 0;
        uint64_t expiresAtTick = 0;
        uint64_t epochFloor = 0;
    };

    bool isValidParticipantLocked(ParticipantId participant) const;
    bool liveRemoteLocked(ParticipantId participant) const;
    void notifyRemoteLocked(RemoteInbox& inbox);
    bool matchesResourceLocked(const ResourceKey& key, const ResourceState& state) const;
    bool canAcquireLocked(const ResourceKey& key, ResourceState& state, ParticipantId participant) const;
    bool hasRoomLocked(ParticipantId participant, size_t count) const;
    void removeWaiterLocked(ParticipantId participant);
    void grantLocked(const ResourceKey& key, ResourceState& state, ParticipantId next, bool contended,
                     ParticipantId abandonedOwner, std::string_view reason);
    bool handoffLocked(const ResourceKey& key, ResourceState& state, ParticipantId owner,
                       bool abandoned, std::string_view reason);
    bool notifyParticipantLocked(ParticipantId participant) const;
    void pushEventLocked(ParticipantId participant, BrokerEvent event);
    bool pushDescriptorLocked(ParticipantId participant, const MailboxDescriptor& descriptor);
    bool tryAcquireUnlocked(ResourceState& state, ParticipantId participant) const;
    std::vector<ResourceKey> recoverLeasesLocked(const std::vector<ResourceKey>& keys, std::string_view reason);
    std::vector<ResourceKey> recoverParticipantLeasesLocked(ParticipantId owner, std::string_view reason);
    void closeAllFds();

    mutable std::mutex mutex_;
    int epollFd_ = -1;
    ParticipantId nextParticipant_ = 1;
    GrantToken nextGrantToken_ = 1;
    PublicationLayerId nextPublicationLayerId_ = 1;
    std::unordered_map<ParticipantId, ParticipantRecord> participants_;
    std::unordered_map<ParticipantId, RemoteInbox> remoteInboxes_;
    std::unordered_map<ResourceKey, WaitQueue, ResourceKeyHash> waiters_;
    // Reserve room for both OwnerDied and OwnershipGranted before admitting a waiter.
    std::unordered_map<ParticipantId, size_t> reserved_;
    std::unordered_map<ResourceKey, LeaseRecord, ResourceKeyHash> leases_;
    std::unordered_map<const ResourceState*, ResourceKey> leaseKeys_;
    std::unordered_map<PublicationLayerId, PublicationLeaseRecord> publicationLeases_;
    std::unordered_map<PublicationLayerId, PublicationDescriptor> publications_;
};

} // namespace agentc::root1
