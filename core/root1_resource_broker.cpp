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

#include "root1_resource_broker.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <exception>
#include <fstream>
#include <iomanip>
#include <new>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

#if defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace agentc::root1 {

namespace {

size_t mixHash(size_t seed, uint64_t value) {
    seed ^= static_cast<size_t>(value) + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
    return seed;
}

std::string fnv1a64Hex(std::string_view bytes) {
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    std::ostringstream out;
    out << "fnv1a64:" << std::hex << std::setfill('0') << std::setw(16) << hash;
    return out.str();
}

bool readTextFile(const std::string& path, std::string& out) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return false;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    out = buffer.str();
    return file.good() || file.eof();
}

bool manifestContainsPublicationMetadata(const std::string& manifest,
                                         const PublicationDescriptor& publication,
                                         std::string* error) {
    auto fail = [error](const char* message) {
        if (error) {
            *error = message;
        }
        return false;
    };

    using Json = nlohmann::json;
    using Event = Json::parse_event_t;
    // The DOM normally keeps just the last value for a repeated key.
    std::vector<std::unordered_set<std::string>> objectKeys;
    bool duplicate = false;
    const auto checkKeys = [&](int, Event event, Json& value) {
        if (event == Event::object_start) {
            objectKeys.emplace_back();
        } else if (event == Event::object_end) {
            objectKeys.pop_back();
        } else if (event == Event::key && !objectKeys.back().insert(value.get<std::string>()).second) {
            duplicate = true;
        }
        return true;
    };
    const auto metadata = Json::parse(manifest, checkKeys, false);
    if (!metadata.is_object() || manifest.find('\0') != std::string::npos) {
        return fail("publication manifest must be a valid JSON object");
    }
    if (duplicate) {
        return fail("publication manifest contains duplicate keys");
    }
    const auto matchesUnsigned = [&](const char* name, uint64_t expected) {
        const auto it = metadata.find(name);
        return it != metadata.end() && it->is_number_unsigned() && it->get<uint64_t>() == expected;
    };
    const auto matchesString = [&](const char* name, const std::string& expected) {
        const auto it = metadata.find(name);
        return it != metadata.end() && it->is_string() && *it == expected;
    };
    if (!matchesString("schema", "agentc.root1.publication.v1")) {
        return fail("publication manifest schema mismatch");
    }
    if (!matchesUnsigned("layer_id", publication.layerId)) {
        return fail("publication manifest layer mismatch");
    }
    if (!matchesUnsigned("epoch", publication.epoch)) {
        return fail("publication manifest epoch mismatch");
    }
    if (!matchesString("permission", "read_only")) {
        return fail("publication manifest permission mismatch");
    }
    const auto immutable = metadata.find("immutable");
    if (immutable == metadata.end() || !immutable->is_boolean() || !immutable->get<bool>()) {
        return fail("publication manifest immutability mismatch");
    }
    if (!matchesString("root_descriptor", publication.rootDescriptor)) {
        return fail("publication manifest root descriptor mismatch");
    }
    if (!matchesUnsigned("root_layer_id", publication.layerId)) {
        return fail("publication manifest root layer mismatch");
    }
    if (!matchesUnsigned("root_slab_id", publication.rootHandle.slabId)) {
        return fail("publication manifest root slab mismatch");
    }
    if (!matchesUnsigned("root_offset", publication.rootHandle.offset)) {
        return fail("publication manifest root offset mismatch");
    }
    if (!matchesUnsigned("root_generation", publication.rootHandle.generation)) {
        return fail("publication manifest root generation mismatch");
    }
    return true;
}

bool validatePublicationManifest(const PublicationDescriptor& publication, std::string* error) {
    auto fail = [error](const char* message) {
        if (error) {
            *error = message;
        }
        return false;
    };

    std::string manifest;
    if (!readTextFile(publication.manifestPath, manifest)) {
        return fail("publication manifest cannot be opened");
    }
    if (publicationHash(manifest) != publication.manifestHash) {
        return fail("publication manifest hash mismatch");
    }
    return manifestContainsPublicationMetadata(manifest, publication, error);
}

#if defined(__linux__)
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "CoordinationSlab requires process-shared lock-free counters");

bool ringDoorbell(int fd) {
    while (eventfd_write(fd, 1) != 0) {
        if (errno == EINTR) continue;
        return errno == EAGAIN; // Saturated: already readable.
    }
    return true;
}

uint64_t encodeEpollData(ParticipantId participant, bool pidFd) {
    return (participant << 1) | (pidFd ? 1ull : 0ull);
}

ParticipantId decodeEpollParticipant(uint64_t data) {
    return data >> 1;
}

bool decodeEpollIsPidFd(uint64_t data) {
    return (data & 1ull) != 0;
}

int openPidFd(pid_t pid) {
#ifdef SYS_pidfd_open
    return static_cast<int>(syscall(SYS_pidfd_open, pid, 0));
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

bool drainEventFd(int fd) {
    bool drainedAny = false;
    while (true) {
        eventfd_t value = 0;
        int rc = eventfd_read(fd, &value);
        if (rc == 0) {
            drainedAny = true;
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return drainedAny;
        }
        return drainedAny;
    }
}
#endif

} // namespace

std::string publicationHash(std::string_view bytes) {
    return fnv1a64Hex(bytes);
}

bool ResourceKey::operator==(const ResourceKey& other) const {
    return layerId == other.layerId &&
           slabId == other.slabId &&
           offset == other.offset &&
           allocatorKind == other.allocatorKind &&
           fieldId == other.fieldId &&
           generation == other.generation;
}

size_t ResourceKeyHash::operator()(const ResourceKey& key) const {
    size_t seed = 0;
    seed = mixHash(seed, key.layerId);
    seed = mixHash(seed, key.slabId);
    seed = mixHash(seed, key.offset);
    seed = mixHash(seed, key.allocatorKind);
    seed = mixHash(seed, key.fieldId);
    seed = mixHash(seed, key.generation);
    return seed;
}

bool setInlinePayload(MailboxDescriptor& descriptor, std::string_view payload) {
    if (payload.size() > descriptor.inlineBytes.size()) {
        return false;
    }
    descriptor.inlineBytes.fill('\0');
    if (!payload.empty()) {
        std::memcpy(descriptor.inlineBytes.data(), payload.data(), payload.size());
    }
    descriptor.inlineSize = static_cast<uint32_t>(payload.size());
    descriptor.payloadKind = MailboxPayloadKind::InlineBytes;
    return true;
}

std::string_view inlinePayload(const MailboxDescriptor& descriptor) {
    const size_t size = std::min<size_t>(descriptor.inlineSize, descriptor.inlineBytes.size());
    return std::string_view(descriptor.inlineBytes.data(), size);
}

bool MailboxRing::tryPush(const MailboxDescriptor& descriptor) {
    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    const uint64_t head = head_.load(std::memory_order_acquire);
    if (tail - head >= slots_.size()) {
        return false;
    }

    slots_[tail % slots_.size()] = descriptor;
    tail_.store(tail + 1, std::memory_order_release);
    return true;
}

bool MailboxRing::tryPop(MailboxDescriptor& descriptor) {
    const uint64_t head = head_.load(std::memory_order_relaxed);
    const uint64_t tail = tail_.load(std::memory_order_acquire);
    if (head == tail) {
        return false;
    }

    descriptor = slots_[head % slots_.size()];
    head_.store(head + 1, std::memory_order_release);
    return true;
}

void MailboxRing::resetForTests() {
    head_.store(0, std::memory_order_release);
    tail_.store(0, std::memory_order_release);
    slots_.fill(MailboxDescriptor{});
}

size_t MailboxRing::capacity() const {
    return slots_.size();
}

size_t MailboxRing::approximateSize() const {
    const uint64_t head = head_.load(std::memory_order_acquire);
    const uint64_t tail = tail_.load(std::memory_order_acquire);
    return static_cast<size_t>(tail - head);
}

bool MailboxRing::empty() const {
    return approximateSize() == 0;
}

bool MailboxRing::full() const {
    return approximateSize() >= capacity();
}

uint64_t ResourceState::raw() const {
    return word_.load(std::memory_order_acquire);
}

uint64_t ResourceState::encodeOwner(ParticipantId participant) {
    return (participant & kContendedBit) ? (participant ^ kContendedBit) | kRemoteOwnerBit : participant;
}

ParticipantId ResourceState::owner() const {
    const auto encoded = raw() & kOwnerMask;
    return (encoded & kRemoteOwnerBit) ? (encoded ^ kRemoteOwnerBit) | kContendedBit : encoded;
}

bool ResourceState::isOwned() const {
    return owner() != 0;
}

bool ResourceState::isContended() const {
    return (raw() & kContendedBit) != 0;
}

void ResourceState::reset() {
    word_.store(0, std::memory_order_release);
}

std::unique_ptr<CoordinationSlab> CoordinationSlab::createAnonymousForTests() {
#if defined(__linux__)
    const size_t bytes = sizeof(CoordinationSlabLayout);
    void* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
        throw std::runtime_error("CoordinationSlab: anonymous mmap failed");
    }

    auto* layout = new (mapping) CoordinationSlabLayout();
    layout->header.headerBytes = sizeof(CoordinationSlabHeader);
    layout->header.mappingBytes = bytes;
    return std::unique_ptr<CoordinationSlab>(new CoordinationSlab(mapping, bytes, -1, false));
#else
    throw std::runtime_error("CoordinationSlab requires Linux mmap");
#endif
}

std::unique_ptr<CoordinationSlab> CoordinationSlab::createFileBacked(const std::string& path, bool reset) {
#if defined(__linux__)
    auto slab = std::unique_ptr<CoordinationSlab>(new CoordinationSlab(nullptr, 0, -1, true));
    slab->fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (slab->fd_ < 0) {
        throw std::runtime_error("CoordinationSlab: open failed");
    }
    slab->mapFile(reset, false);
    return slab;
#else
    (void)path;
    (void)reset;
    throw std::runtime_error("CoordinationSlab requires Linux mmap");
#endif
}

std::unique_ptr<CoordinationSlab> CoordinationSlab::createFromFd(int fd, bool reset) {
#if defined(__linux__)
    auto slab = std::unique_ptr<CoordinationSlab>(new CoordinationSlab(nullptr, 0, -1, true));
    slab->fd_ = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (slab->fd_ < 0) {
        throw std::runtime_error("CoordinationSlab: cannot duplicate fd");
    }
    slab->mapFile(reset, true);
    return slab;
#else
    (void)fd;
    (void)reset;
    throw std::runtime_error("CoordinationSlab requires Linux mmap");
#endif
}

#if defined(__linux__)
void CoordinationSlab::mapFile(bool reset, bool strict) {
    constexpr off_t bytes = sizeof(CoordinationSlabLayout);
    struct stat st{};
    if (fstat(fd_, &st) != 0) {
        throw std::runtime_error("CoordinationSlab: fstat failed");
    }
    if (strict && (!S_ISREG(st.st_mode) || (fcntl(fd_, F_GETFL) & O_ACCMODE) != O_RDWR ||
                   st.st_size != (reset ? 0 : bytes))) {
        throw std::runtime_error("CoordinationSlab: expected RW regular file of exact size");
    }
    if (reset && ftruncate(fd_, bytes) != 0) {
        throw std::runtime_error("CoordinationSlab: ftruncate failed");
    }
    if (!reset && st.st_size < bytes) {
        throw std::runtime_error("CoordinationSlab: existing file is too small");
    }

    void* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (mapping == MAP_FAILED) {
        throw std::runtime_error("CoordinationSlab: file mmap failed");
    }

    mappingBytes_ = bytes;
    layout_ = static_cast<CoordinationSlabLayout*>(mapping);
    if (reset) {
        layout_ = new (mapping) CoordinationSlabLayout();
        layout_->header.headerBytes = sizeof(CoordinationSlabHeader);
        layout_->header.mappingBytes = bytes;
        msync(mapping, bytes, MS_SYNC);
    } else if (!valid()) {
        throw std::runtime_error("CoordinationSlab: incompatible existing mapping");
    }
}
#endif

CoordinationSlab::CoordinationSlab(void* mapping, size_t mappingBytes, int fd, bool fileBacked)
    : layout_(static_cast<CoordinationSlabLayout*>(mapping)),
      mappingBytes_(mappingBytes),
      fd_(fd),
      fileBacked_(fileBacked) {}

CoordinationSlab::~CoordinationSlab() {
#if defined(__linux__)
    if (layout_ && mappingBytes_ > 0) {
        if (fileBacked_) {
            msync(layout_, mappingBytes_, MS_SYNC);
        }
        munmap(layout_, mappingBytes_);
        layout_ = nullptr;
    }
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
#endif
}

bool CoordinationSlab::valid() const {
    return layout_ &&
           layout_->header.magic == kCoordinationSlabMagic &&
           layout_->header.version == kCoordinationSlabVersion &&
           layout_->header.headerBytes == sizeof(CoordinationSlabHeader) &&
           layout_->header.participantSlots == kCoordinationParticipantSlots &&
           layout_->header.resourceSlots == kCoordinationResourceSlots &&
           layout_->header.mailboxRingCapacity == kMailboxRingCapacity &&
           layout_->header.mappingBytes == mappingBytes_;
}

bool CoordinationSlab::flush() {
#if defined(__linux__)
    if (!layout_ || mappingBytes_ == 0) {
        return false;
    }
    return msync(layout_, mappingBytes_, MS_SYNC) == 0;
#else
    return false;
#endif
}

size_t CoordinationSlab::mappingSize() const {
    return mappingBytes_;
}

CoordinationSlabHeader& CoordinationSlab::header() {
    return layout_->header;
}

const CoordinationSlabHeader& CoordinationSlab::header() const {
    return layout_->header;
}

CoordinationParticipantSlot* CoordinationSlab::participantSlot(size_t index) {
    if (!layout_ || index >= layout_->participants.size()) {
        return nullptr;
    }
    return &layout_->participants[index];
}

CoordinationParticipantSlot* CoordinationSlab::findParticipantSlot(ParticipantId participant) {
    if (!layout_ || participant == 0) {
        return nullptr;
    }
    for (auto& slot : layout_->participants) {
        if (slot.participantId.load(std::memory_order_acquire) == participant) {
            return &slot;
        }
    }
    return nullptr;
}

CoordinationParticipantSlot* CoordinationSlab::allocateParticipantSlot(ParticipantId participant) {
    if (!layout_ || participant == 0) {
        return nullptr;
    }
    if (auto* existing = findParticipantSlot(participant)) {
        return existing;
    }
    for (auto& slot : layout_->participants) {
        ParticipantId expected = 0;
        if (slot.participantId.compare_exchange_strong(expected, participant, std::memory_order_acq_rel)) {
            slot.generation.fetch_add(1, std::memory_order_acq_rel);
            slot.mailbox.resetForTests();
            return &slot;
        }
    }
    return nullptr;
}

CoordinationResourceSlot* CoordinationSlab::resourceSlot(size_t index) {
    if (!layout_ || index >= layout_->resources.size()) {
        return nullptr;
    }
    return &layout_->resources[index];
}

CoordinationResourceSlot* CoordinationSlab::findResourceSlot(const ResourceKey& key) {
    if (!layout_) {
        return nullptr;
    }
    for (auto& slot : layout_->resources) {
        if (slot.occupied.load(std::memory_order_acquire) != 0 && slot.key == key) {
            return &slot;
        }
    }
    return nullptr;
}

CoordinationResourceSlot* CoordinationSlab::allocateResourceSlot(const ResourceKey& key) {
    if (!layout_) {
        return nullptr;
    }
    if (auto* existing = findResourceSlot(key)) {
        return existing;
    }
    for (auto& slot : layout_->resources) {
        uint64_t expected = 0;
        if (slot.occupied.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            slot.key = key;
            slot.state.reset();
            return &slot;
        }
    }
    return nullptr;
}

ResourceState* CoordinationSlab::resourceState(const ResourceKey& key) {
    auto* slot = findResourceSlot(key);
    return slot ? &slot->state : nullptr;
}

Root1ResourceBroker::Root1ResourceBroker() {
#if defined(__linux__)
    epollFd_ = epoll_create1(EPOLL_CLOEXEC);
    if (epollFd_ < 0) {
        throw std::runtime_error("Root1ResourceBroker: epoll_create1 failed");
    }
#else
    throw std::runtime_error("Root1ResourceBroker requires Linux eventfd/epoll");
#endif
}

Root1ResourceBroker::~Root1ResourceBroker() {
    closeAllFds();
}

bool Root1ResourceBroker::available() const {
    return epollFd_ >= 0;
}

ParticipantId Root1ResourceBroker::registerParticipant() {
#if defined(__linux__)
    std::lock_guard<std::mutex> lock(mutex_);
    if (nextParticipant_ >= ResourceState::kRemoteOwnerBit)
        throw std::runtime_error("Root1ResourceBroker: participant IDs exhausted");
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) {
        throw std::runtime_error("Root1ResourceBroker: eventfd failed");
    }

    ParticipantId id = nextParticipant_++;

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = encodeEpollData(id, false);
    if (epoll_ctl(epollFd_, EPOLL_CTL_ADD, fd, &event) != 0) {
        close(fd);
        throw std::runtime_error("Root1ResourceBroker: epoll_ctl add failed");
    }

    ParticipantRecord record;
    record.eventFd = fd;
    record.ownedDescriptorMailbox = std::make_unique<MailboxRing>();
    record.descriptorMailbox = record.ownedDescriptorMailbox.get();
    participants_.emplace(id, std::move(record));
    return id;
#else
    throw std::runtime_error("Root1ResourceBroker requires Linux eventfd/epoll");
#endif
}

ParticipantId Root1ResourceBroker::registerParticipantOnSlab(CoordinationSlab& slab) {
#if defined(__linux__)
    std::lock_guard<std::mutex> lock(mutex_);
    if (nextParticipant_ >= ResourceState::kRemoteOwnerBit)
        throw std::runtime_error("Root1ResourceBroker: participant IDs exhausted");
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) {
        throw std::runtime_error("Root1ResourceBroker: eventfd failed");
    }

    ParticipantId id = nextParticipant_++;
    CoordinationParticipantSlot* slot = slab.allocateParticipantSlot(id);
    if (!slot) {
        close(fd);
        throw std::runtime_error("Root1ResourceBroker: no coordination slab participant slots available");
    }

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = encodeEpollData(id, false);
    if (epoll_ctl(epollFd_, EPOLL_CTL_ADD, fd, &event) != 0) {
        close(fd);
        throw std::runtime_error("Root1ResourceBroker: epoll_ctl add failed");
    }

    ParticipantRecord record;
    record.eventFd = fd;
    record.descriptorMailbox = &slot->mailbox;
    participants_.emplace(id, std::move(record));
    return id;
#else
    (void)slab;
    throw std::runtime_error("Root1ResourceBroker requires Linux eventfd/epoll");
#endif
}

ParticipantId Root1ResourceBroker::registerRemoteParticipant(CoordinationSlab& slab) {
#if defined(__linux__)
    std::lock_guard<std::mutex> lock(mutex_);
    if (!slab.valid()) throw std::runtime_error("Root1ResourceBroker: invalid coordination slab");

    // Do not adopt an existing slot (it may still have a live reader).
    ParticipantId id;
    do {
        if (nextParticipant_ >= ResourceState::kRemoteOwnerBit)
            throw std::runtime_error("Root1ResourceBroker: participant IDs exhausted");
        id = kRemoteBit | nextParticipant_++;
    } while (slab.findParticipantSlot(id));

    // Perform the throwing map allocation first, and claim the slot last.
    auto entry = remoteInboxes_.try_emplace(id).first;
    auto& inbox = entry->second;
    inbox.eventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (inbox.eventFd < 0) {
        remoteInboxes_.erase(entry);
        throw std::runtime_error("Root1ResourceBroker: remote eventfd failed");
    }
    inbox.slot = slab.allocateParticipantSlot(id);
    if (!inbox.slot) {
        close(inbox.eventFd);
        remoteInboxes_.erase(entry);
        throw std::runtime_error("Root1ResourceBroker: no coordination slab participant slots available");
    }
    inbox.generation = inbox.slot->generation.load(std::memory_order_acquire);
    return id;
#else
    (void)slab;
    throw std::runtime_error("Root1ResourceBroker requires Linux eventfd");
#endif
}

void Root1ResourceBroker::detachRemoteParticipant(ParticipantId participant) {
#if defined(__linux__)
    std::lock_guard<std::mutex> lock(mutex_);
    auto entry = remoteInboxes_.find(participant);
    if (entry == remoteInboxes_.end()) return;
    removeWaiterLocked(participant);
    auto* slot = entry->second.slot;
    const auto generation = entry->second.generation;
    close(entry->second.eventFd);
    remoteInboxes_.erase(entry);
    // Only the hub allocates slots. The child must already be reaped.
    if (slot->generation.load(std::memory_order_acquire) == generation)
        slot->participantId.compare_exchange_strong(participant, 0, std::memory_order_release);
    // Drop every reference to the reaped reader before waking any successor.
    recoverParticipantLeasesLocked(participant, "remote participant detached");
#else
    (void)participant;
#endif
}

bool Root1ResourceBroker::reconstructParticipantFromSlab(CoordinationSlab& slab,
                                                         ParticipantId participant,
                                                         bool notifyPending) {
#if defined(__linux__)
    if (participant == 0 || participant >= ResourceState::kRemoteOwnerBit) {
        return false;
    }

    CoordinationParticipantSlot* slot = slab.findParticipantSlot(participant);
    if (!slot) {
        return false;
    }

    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) {
        throw std::runtime_error("Root1ResourceBroker: eventfd failed");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (participants_.find(participant) != participants_.end()) {
        close(fd);
        return true;
    }

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = encodeEpollData(participant, false);
    if (epoll_ctl(epollFd_, EPOLL_CTL_ADD, fd, &event) != 0) {
        close(fd);
        throw std::runtime_error("Root1ResourceBroker: epoll_ctl add failed");
    }

    ParticipantRecord record;
    record.eventFd = fd;
    record.descriptorMailbox = &slot->mailbox;
    participants_.emplace(participant, std::move(record));
    if (participant >= nextParticipant_) {
        nextParticipant_ = participant + 1;
    }
    if (notifyPending && slot->mailbox.approximateSize() > 0) {
        notifyParticipantLocked(participant);
    }
    return true;
#else
    (void)slab;
    (void)participant;
    (void)notifyPending;
    return false;
#endif
}

std::vector<ParticipantId> Root1ResourceBroker::reconstructParticipantsFromSlab(CoordinationSlab& slab,
                                                                                bool notifyPending) {
    std::vector<ParticipantId> reconstructed;
    for (size_t i = 0; i < kCoordinationParticipantSlots; ++i) {
        auto* slot = slab.participantSlot(i);
        if (!slot) {
            continue;
        }
        ParticipantId participant = slot->participantId.load(std::memory_order_acquire);
        if (participant == 0) {
            continue;
        }
        if (reconstructParticipantFromSlab(slab, participant, notifyPending)) {
            reconstructed.push_back(participant);
        }
    }
    return reconstructed;
}

bool Root1ResourceBroker::hasParticipant(ParticipantId participant) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return isValidParticipantLocked(participant) || liveRemoteLocked(participant);
}

int Root1ResourceBroker::participantEventFd(ParticipantId participant) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (participant & kRemoteBit) {
        return liveRemoteLocked(participant) ? remoteInboxes_.at(participant).eventFd : -1;
    }
    auto it = participants_.find(participant);
    return it == participants_.end() ? -1 : it->second.eventFd;
}

bool Root1ResourceBroker::attachParticipantPid(ParticipantId participant, pid_t pid) {
#if defined(__linux__)
    if (participant == 0 || pid <= 0) {
        return false;
    }

    int pidFd = openPidFd(pid);
    if (pidFd < 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = participants_.find(participant);
    if (it == participants_.end()) {
        close(pidFd);
        return false;
    }

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = encodeEpollData(participant, true);
    if (epoll_ctl(epollFd_, EPOLL_CTL_ADD, pidFd, &event) != 0) {
        close(pidFd);
        return false;
    }

    if (it->second.pidFd >= 0) {
        epoll_ctl(epollFd_, EPOLL_CTL_DEL, it->second.pidFd, nullptr);
        close(it->second.pidFd);
    }
    it->second.pidFd = pidFd;
    it->second.pidDeathReported = false;
    return true;
#else
    (void)participant;
    (void)pid;
    return false;
#endif
}

bool Root1ResourceBroker::liveRemoteLocked(ParticipantId participant) const {
    auto it = remoteInboxes_.find(participant);
    return it != remoteInboxes_.end() && !it->second.fenced &&
           it->second.slot->participantId.load(std::memory_order_acquire) == participant &&
           it->second.slot->generation.load(std::memory_order_acquire) == it->second.generation;
}

void Root1ResourceBroker::notifyRemoteLocked(RemoteInbox& inbox) {
#if defined(__linux__)
    if (ringDoorbell(inbox.eventFd)) return;
#endif
    inbox.fenced = true;
    throw std::runtime_error("Root1ResourceBroker: remote notification failed after enqueue");
}

bool Root1ResourceBroker::matchesResourceLocked(const ResourceKey& key, const ResourceState& state) const {
    // A key mismatch must not release the word but strand its lease or waiters.
    auto pending = waiters_.find(key);
    if (pending == waiters_.end() ? state.isContended() : pending->second.state != &state) return false;
    auto lease = leases_.find(key);
    if (lease == leases_.end()) return !leaseKeys_.count(&state) && !(state.owner() & kRemoteBit);
    return lease->second.state == &state && lease->second.owner == state.owner();
}

bool Root1ResourceBroker::authorizeRemoteResource(ParticipantId participant, const ResourceKey& key, ResourceState& state) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!liveRemoteLocked(participant) || !key.generation || !matchesResourceLocked(key, state)) return false;
    auto& permissions = remoteInboxes_.at(participant).permissions;
    return permissions.emplace(key, &state).first->second == &state;
}

bool Root1ResourceBroker::canAcquireLocked(const ResourceKey& key, ResourceState& state, ParticipantId participant) const {
    if (!(participant & kRemoteBit)) return isValidParticipantLocked(participant);
    if (!liveRemoteLocked(participant)) return false;
    const auto& permissions = remoteInboxes_.at(participant).permissions;
    auto it = permissions.find(key);
    return it != permissions.end() && it->second == &state;
}

bool Root1ResourceBroker::hasRoomLocked(ParticipantId participant, size_t count) const {
    const auto* ring = (participant & kRemoteBit) ? &remoteInboxes_.at(participant).slot->mailbox
                                                 : participants_.at(participant).descriptorMailbox;
    auto it = reserved_.find(participant);
    if (it != reserved_.end()) count += it->second;
    return count <= ring->capacity() && ring->approximateSize() <= ring->capacity() - count;
}

bool Root1ResourceBroker::tryAcquire(ResourceState& state, ParticipantId participant) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return isValidParticipantLocked(participant) && tryAcquireUnlocked(state, participant);
}

AcquireStatus Root1ResourceBroker::acquireOrQueue(const ResourceKey& key, ResourceState& state, ParticipantId participant) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!canAcquireLocked(key, state, participant) || !matchesResourceLocked(key, state)) {
        return AcquireStatus::InvalidParticipant;
    }
    const auto owner = state.owner();
    if (owner == participant) return AcquireStatus::Acquired;
    if (!owner && (participant & kRemoteBit)) {
        if (!hasRoomLocked(participant, 1)) return AcquireStatus::WouldBlock;
        grantLocked(key, state, participant, false, 0, {});
        return AcquireStatus::Acquired;
    }
    if (!owner && tryAcquireUnlocked(state, participant)) return AcquireStatus::Acquired;
    auto pending = waiters_.find(key);
    if (pending != waiters_.end()) {
        const auto& queue = pending->second.participants;
        if (std::find(queue.begin(), queue.end(), participant) != queue.end()) return AcquireStatus::Queued;
    }
    if (!hasRoomLocked(participant, 2)) return AcquireStatus::WouldBlock;
    auto& reserved = reserved_[participant];
    auto& queue = waiters_[key];
    queue.state = &state;
    queue.participants.push_back(participant);
    reserved += 2;
    state.word_.fetch_or(ResourceState::kContendedBit, std::memory_order_acq_rel);
    return AcquireStatus::Queued;
}

bool Root1ResourceBroker::hasRemoteGrant(const ResourceKey& key, ParticipantId owner, GrantToken token) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = leases_.find(key);
    return token && liveRemoteLocked(owner) && it != leases_.end() && it->second.owner == owner &&
           it->second.token == token && it->second.state->owner() == owner;
}

bool Root1ResourceBroker::release(const ResourceKey& key, ResourceState& state, ParticipantId owner, GrantToken token) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!canAcquireLocked(key, state, owner)) return false;
    if (owner & kRemoteBit) {
        auto it = leases_.find(key);
        if (!token || it == leases_.end() || it->second.token != token) return false;
    }
    return handoffLocked(key, state, owner, false, {});
}

bool Root1ResourceBroker::recoverAbandonedResource(const ResourceKey& key,
                                                   ResourceState& state,
                                                   ParticipantId abandonedOwner,
                                                   std::string reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    return handoffLocked(key, state, abandonedOwner, true, reason);
}

bool Root1ResourceBroker::registerLease(const ResourceKey& key,
                                        ResourceState& state,
                                        ParticipantId owner,
                                        uint64_t expiresAtTick) {
    if (owner == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!isValidParticipantLocked(owner)) {
        return false;
    }
    if (state.owner() != owner || !matchesResourceLocked(key, state)) {
        return false;
    }

    leaseKeys_[&state] = key;
    leases_[key] = {&state, owner, expiresAtTick, 0};
    return true;
}

bool Root1ResourceBroker::renewLease(const ResourceKey& key,
                                     ParticipantId owner,
                                     uint64_t expiresAtTick,
                                     GrantToken token) {
    if (owner == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = leases_.find(key);
    if (it == leases_.end() || !it->second.state || it->second.owner != owner || it->second.token != token) {
        return false;
    }
    if (it->second.state->owner() != owner || !canAcquireLocked(key, *it->second.state, owner)) {
        return false;
    }

    it->second.expiresAtTick = expiresAtTick;
    return true;
}

size_t Root1ResourceBroker::heartbeatParticipant(ParticipantId owner, uint64_t expiresAtTick) {
    // A remote renewal needs the exact token, not just a participant ID.
    std::lock_guard<std::mutex> lock(mutex_);
    if (!isValidParticipantLocked(owner)) return 0;
    size_t renewed = 0;
    for (auto& entry : leases_) {
        auto& lease = entry.second;
        if (lease.owner == owner && lease.state && lease.state->owner() == owner) {
            lease.expiresAtTick = expiresAtTick;
            ++renewed;
        }
    }
    return renewed;
}

std::vector<ResourceKey> Root1ResourceBroker::recoverExpiredLeases(uint64_t nowTick,
                                                                   std::string reason) {
    // Do not unlock between expiry and transfer: the same participant could
    // otherwise release, reacquire and lose its new lease to the stale expiry.
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ResourceKey> expired;
    for (const auto& [key, lease] : leases_) {
        if (lease.expiresAtTick <= nowTick) expired.push_back(key);
    }
    if (reason.empty()) reason = "resource lease expired";
    return recoverLeasesLocked(expired, reason);
}

std::vector<ResourceKey> Root1ResourceBroker::recoverParticipantLeases(ParticipantId owner,
                                                                       std::string reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    return recoverParticipantLeasesLocked(owner, reason.empty() ? "participant owner abandoned" : reason);
}

PublicationLayerId Root1ResourceBroker::leasePublicationLayer(ParticipantId owner, uint64_t expiresAtTick) {
    if (owner == 0) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!isValidParticipantLocked(owner)) {
        return 0;
    }

    PublicationLayerId layerId = nextPublicationLayerId_++;
    while (layerId == 0 || publicationLeases_.find(layerId) != publicationLeases_.end() ||
           publications_.find(layerId) != publications_.end()) {
        layerId = nextPublicationLayerId_++;
    }

    publicationLeases_[layerId] = PublicationLeaseRecord{owner, expiresAtTick};
    return layerId;
}

bool Root1ResourceBroker::renewPublicationLease(PublicationLayerId layerId,
                                                ParticipantId owner,
                                                uint64_t expiresAtTick) {
    if (layerId == 0 || owner == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = publicationLeases_.find(layerId);
    if (it == publicationLeases_.end() || it->second.owner != owner || !isValidParticipantLocked(owner)) {
        return false;
    }
    it->second.expiresAtTick = expiresAtTick;
    return true;
}

bool Root1ResourceBroker::registerPublication(const PublicationDescriptor& publication,
                                              std::string* error) {
    auto fail = [error](const char* message) {
        if (error) {
            *error = message;
        }
        return false;
    };

    if (publication.layerId == 0) {
        return fail("publication layer id is required");
    }
    if (publication.owner == 0) {
        return fail("publication owner is required");
    }
    if (publication.epoch == 0) {
        return fail("publication epoch is required");
    }
    if (publication.manifestPath.empty() || publication.manifestHash.empty()) {
        return fail("publication manifest path/hash are required");
    }
    if (!publication.immutable || publication.permission != PublicationPermission::ReadOnly) {
        return fail("publication must be immutable and read-only");
    }
    if (publication.rootHandle.layerId != 0 && publication.rootHandle.layerId != publication.layerId) {
        return fail("publication root handle layer mismatch");
    }
    if (!validatePublicationManifest(publication, error)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto leaseIt = publicationLeases_.find(publication.layerId);
    if (leaseIt == publicationLeases_.end()) {
        return fail("publication layer is not leased");
    }
    if (leaseIt->second.owner != publication.owner) {
        return fail("publication owner does not hold the layer lease");
    }
    if (!isValidParticipantLocked(publication.owner)) {
        return fail("publication owner is not an active participant");
    }

    if (publication.epoch <= leaseIt->second.epochFloor) {
        return fail("publication epoch is stale");
    }

    PublicationDescriptor stored = publication;
    if (stored.rootHandle.layerId == 0) {
        stored.rootHandle.layerId = stored.layerId;
    }
    publications_[publication.layerId] = std::move(stored);
    leaseIt->second.epochFloor = publication.epoch;
    if (error) {
        error->clear();
    }
    return true;
}

std::optional<PublicationDescriptor> Root1ResourceBroker::lookupPublication(PublicationLayerId layerId) const {
    if (layerId == 0) {
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (publicationLeases_.find(layerId) == publicationLeases_.end()) {
        return std::nullopt;
    }
    auto it = publications_.find(layerId);
    if (it == publications_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool Root1ResourceBroker::withdrawPublication(PublicationLayerId layerId, ParticipantId owner, uint64_t epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = publications_.find(layerId);
    if (it == publications_.end() || it->second.owner != owner || it->second.epoch != epoch) {
        return false;
    }
    publications_.erase(it);
    return true;
}

bool Root1ResourceBroker::retirePublication(PublicationLayerId layerId, ParticipantId owner) {
    if (layerId == 0 || owner == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto leaseIt = publicationLeases_.find(layerId);
    if (leaseIt == publicationLeases_.end() || leaseIt->second.owner != owner) {
        return false;
    }
    publications_.erase(layerId);
    publicationLeases_.erase(leaseIt);
    return true;
}

std::vector<PublicationLayerId> Root1ResourceBroker::recoverExpiredPublicationLeases(uint64_t nowTick) {
    std::vector<PublicationLayerId> expired;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = publicationLeases_.begin(); it != publicationLeases_.end();) {
        if (it->second.expiresAtTick <= nowTick) {
            expired.push_back(it->first);
            publications_.erase(it->first);
            it = publicationLeases_.erase(it);
        } else {
            ++it;
        }
    }
    return expired;
}

bool Root1ResourceBroker::sendMailboxMessage(ParticipantId participant, std::string payload, uint64_t sequence) {
    std::lock_guard<std::mutex> lock(mutex_);
    MailboxDescriptor descriptor;
    descriptor.eventKind = MailboxEventKind::Message;
    descriptor.sequence = sequence;
    if (participant & kRemoteBit) {
        return setInlinePayload(descriptor, payload) && pushDescriptorLocked(participant, descriptor);
    }
    if (!isValidParticipantLocked(participant)) {
        return false;
    }
    if (!setInlinePayload(descriptor, payload) || !pushDescriptorLocked(participant, descriptor)) return false;

    BrokerEvent event;
    event.kind = BrokerEventKind::MailboxMessage;
    event.sequence = sequence;
    event.payload = std::move(payload);
    pushEventLocked(participant, std::move(event));
    return true;
}

bool Root1ResourceBroker::sendMailboxDescriptor(ParticipantId participant, const MailboxDescriptor& descriptor) {
    std::lock_guard<std::mutex> lock(mutex_);
    return pushDescriptorLocked(participant, descriptor);
}

bool Root1ResourceBroker::sendCancellation(ParticipantId participant, uint64_t correlationId, std::string reason) {
    MailboxDescriptor descriptor;
    descriptor.eventKind = MailboxEventKind::Cancelled;
    descriptor.correlationId = correlationId;
    if (!reason.empty() && !setInlinePayload(descriptor, reason)) {
        return false;
    }
    return sendMailboxDescriptor(participant, descriptor);
}

bool Root1ResourceBroker::sendBackpressure(ParticipantId participant, uint64_t correlationId, std::string reason) {
    MailboxDescriptor descriptor;
    descriptor.eventKind = MailboxEventKind::Backpressure;
    descriptor.correlationId = correlationId;
    if (!reason.empty() && !setInlinePayload(descriptor, reason)) {
        return false;
    }
    return sendMailboxDescriptor(participant, descriptor);
}

std::vector<ParticipantId> Root1ResourceBroker::pollReadyParticipants(int timeoutMs, size_t maxEvents) {
    std::vector<ParticipantId> ready;
    if (maxEvents == 0 || epollFd_ < 0) {
        return ready;
    }

#if defined(__linux__)
    std::vector<epoll_event> events(maxEvents);
    int count = epoll_wait(epollFd_, events.data(), static_cast<int>(events.size()), timeoutMs);
    if (count <= 0) {
        return ready;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (int i = 0; i < count; ++i) {
        const uint64_t data = events[static_cast<size_t>(i)].data.u64;
        ParticipantId participant = decodeEpollParticipant(data);
        const bool pidFdEvent = decodeEpollIsPidFd(data);
        auto it = participants_.find(participant);
        if (it == participants_.end()) {
            continue;
        }

        if (pidFdEvent) {
            if (!it->second.pidDeathReported) {
                it->second.pidDeathReported = true;
                removeWaiterLocked(participant);
                if (it->second.pidFd >= 0) {
                    epoll_ctl(epollFd_, EPOLL_CTL_DEL, it->second.pidFd, nullptr);
                }
                MailboxDescriptor descriptor;
                descriptor.eventKind = MailboxEventKind::OwnerDied;
                descriptor.correlationId = participant;
                setInlinePayload(descriptor, "participant process exited");
                pushDescriptorLocked(participant, descriptor);
                recoverParticipantLeasesLocked(participant, "participant process exited");
            }
        } else {
            drainEventFd(it->second.eventFd);
        }
        ready.push_back(participant);
    }
#endif

    return ready;
}

std::vector<BrokerEvent> Root1ResourceBroker::drainMailbox(ParticipantId participant) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = participants_.find(participant);
    if (it == participants_.end()) {
        return {};
    }

    std::vector<BrokerEvent> events;
    events.swap(it->second.mailbox);
    return events;
}

std::vector<MailboxDescriptor> Root1ResourceBroker::drainMailboxDescriptors(ParticipantId participant) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = participants_.find(participant);
    if (it == participants_.end() || !it->second.descriptorMailbox) {
        return {};
    }

    std::vector<MailboxDescriptor> descriptors;
    MailboxDescriptor descriptor;
    while (it->second.descriptorMailbox->tryPop(descriptor)) {
        descriptors.push_back(descriptor);
    }
    return descriptors;
}

bool Root1ResourceBroker::isValidParticipantLocked(ParticipantId participant) const {
    auto it = participants_.find(participant);
    return it != participants_.end() && !it->second.pidDeathReported;
}

bool Root1ResourceBroker::notifyParticipantLocked(ParticipantId participant) const {
#if defined(__linux__)
    auto it = participants_.find(participant);
    if (it == participants_.end()) {
        return false;
    }
    return ringDoorbell(it->second.eventFd);
#else
    (void)participant;
    return false;
#endif
}

void Root1ResourceBroker::pushEventLocked(ParticipantId participant, BrokerEvent event) {
    auto it = participants_.find(participant);
    if (it == participants_.end()) {
        return;
    }
    it->second.mailbox.push_back(std::move(event));
    notifyParticipantLocked(participant);
}

bool Root1ResourceBroker::pushDescriptorLocked(ParticipantId participant, const MailboxDescriptor& descriptor) {
#if defined(__linux__)
    if (participant & kRemoteBit) {
        auto remote = remoteInboxes_.find(participant);
        if (!liveRemoteLocked(participant) || descriptor.eventKind != MailboxEventKind::Message ||
            descriptor.inlineSize > kMailboxInlineBytes) {
            return false;
        }
        if (descriptor.payloadKind == MailboxPayloadKind::PublishedSlab) {
            const auto& handle = descriptor.payloadHandle;
            const auto publication = publications_.find(handle.layerId);
            if (descriptor.inlineSize != 0 || publication == publications_.end() ||
                publicationLeases_.count(handle.layerId) == 0) {
                return false;
            }
            const auto& root = publication->second.rootHandle;
            if (descriptor.grantToken != publication->second.epoch || handle.layerId != root.layerId ||
                handle.slabId != root.slabId || handle.offset != root.offset ||
                handle.generation != root.generation) {
                return false;
            }
        } else if (descriptor.payloadKind != MailboxPayloadKind::InlineBytes &&
                   descriptor.payloadKind != MailboxPayloadKind::None) {
            return false;
        }
        auto& inbox = remote->second;
        if (!hasRoomLocked(participant, 1) || !inbox.slot->mailbox.tryPush(descriptor)) return false;
        notifyRemoteLocked(inbox);
        return true;
    }
#endif
    auto it = participants_.find(participant);
    if (it == participants_.end() || !it->second.descriptorMailbox) {
        return false;
    }
    if (!hasRoomLocked(participant, 1) || !it->second.descriptorMailbox->tryPush(descriptor)) {
        return false;
    }
    notifyParticipantLocked(participant);
    return true;
}

bool Root1ResourceBroker::tryAcquireUnlocked(ResourceState& state, ParticipantId participant) const {
    uint64_t expected = 0;
    return state.word_.compare_exchange_strong(expected, participant, std::memory_order_acq_rel, std::memory_order_acquire);
}

void Root1ResourceBroker::removeWaiterLocked(ParticipantId participant) {
    if (!reserved_.erase(participant)) return;
    for (auto it = waiters_.begin(); it != waiters_.end();) {
        auto& queue = it->second.participants;
        queue.erase(std::remove(queue.begin(), queue.end(), participant), queue.end());
        if (queue.empty()) {
            it->second.state->word_.fetch_and(ResourceState::kOwnerMask, std::memory_order_acq_rel);
            it = waiters_.erase(it);
        } else {
            ++it;
        }
    }
}

void Root1ResourceBroker::grantLocked(const ResourceKey& key, ResourceState& state, ParticipantId next,
                                      bool contended, ParticipantId abandonedOwner, std::string_view reason) {
    // Only Root1 produces descriptors. Ordinary sends cannot consume a
    // waiter's reservation; a concurrent consumer can only increase space.
    const bool remote = next & kRemoteBit;
    auto* ring = remote ? &remoteInboxes_.at(next).slot->mailbox : participants_.at(next).descriptorMailbox;
    MailboxDescriptor grant;
    grant.eventKind = MailboxEventKind::OwnershipGranted;
    grant.resource = key;
    grant.grantToken = nextGrantToken_++;
    grant.sequence = grant.grantToken;
    if (remote) {
        // Until the supervisor sets a deadline, detach still reclaims the grant.
        leaseKeys_[&state] = key;
        leases_[key] = {&state, next, UINT64_MAX, grant.grantToken};
    } else {
        leases_.erase(key);
        leaseKeys_.erase(&state);
    }
    state.word_.store(ResourceState::encodeOwner(next) | (contended ? ResourceState::kContendedBit : 0),
                      std::memory_order_release);

    if (abandonedOwner) {
        MailboxDescriptor ownerDied;
        ownerDied.eventKind = MailboxEventKind::OwnerDied;
        ownerDied.resource = key;
        ownerDied.correlationId = abandonedOwner;
        ownerDied.sequence = grant.sequence;
        if (reason.empty() || !setInlinePayload(ownerDied, reason)) setInlinePayload(ownerDied, "resource owner abandoned");
        if (!ring->tryPush(ownerDied)) throw std::logic_error("Root1: lost reserved owner death slot");
    }
    if (!ring->tryPush(grant)) throw std::logic_error("Root1: lost reserved grant slot");
    if (!remote) {
        pushEventLocked(next, {BrokerEventKind::OwnershipGranted, key, grant.grantToken, grant.sequence, {}});
        return;
    }
    notifyRemoteLocked(remoteInboxes_.at(next));
}

bool Root1ResourceBroker::handoffLocked(const ResourceKey& key, ResourceState& state, ParticipantId owner,
                                       bool abandoned, std::string_view reason) {
    if (!owner || state.owner() != owner || !matchesResourceLocked(key, state)) return false;
    auto pending = waiters_.find(key);
    if (pending != waiters_.end()) {
        auto& queue = pending->second.participants;
        while (!queue.empty()) {
            const auto next = queue.front();
            queue.pop_front();
            if ((reserved_.at(next) -= 2) == 0) reserved_.erase(next);
            if (!canAcquireLocked(key, state, next)) continue;
            const bool more = !queue.empty();
            if (!more) waiters_.erase(pending);
            grantLocked(key, state, next, more, abandoned ? owner : 0, reason);
            return true;
        }
        waiters_.erase(pending);
    }
    leases_.erase(key);
    leaseKeys_.erase(&state);
    state.word_.store(0, std::memory_order_release);
    return true;
}

std::vector<ResourceKey> Root1ResourceBroker::recoverParticipantLeasesLocked(ParticipantId owner,
                                                                             std::string_view reason) {
    std::vector<ResourceKey> ownedKeys;
    for (const auto& entry : leases_) {
        if (entry.second.owner == owner) {
            ownedKeys.push_back(entry.first);
        }
    }

    return recoverLeasesLocked(ownedKeys, reason);
}

std::vector<ResourceKey> Root1ResourceBroker::recoverLeasesLocked(const std::vector<ResourceKey>& keys,
                                                                  std::string_view reason) {
    std::vector<ResourceKey> recovered;
    std::exception_ptr failure;
    for (const auto& key : keys) {
        const auto lease = leases_.at(key);
        try {
            if (handoffLocked(key, *lease.state, lease.owner, true, reason)) recovered.push_back(key);
        } catch (const std::runtime_error&) {
            // A failed doorbell fences that successor after enqueue. Do not
            // strand the dead participant's other leases or replay this grant.
            if (!failure) failure = std::current_exception();
        }
    }
    if (failure) std::rethrow_exception(failure);
    return recovered;
}

void Root1ResourceBroker::closeAllFds() {
#if defined(__linux__)
    std::lock_guard<std::mutex> lock(mutex_);
    // Do not touch borrowed slab memory here. Explicit detach after reaping
    // the reader is what makes a remote slot safe to reuse.
    for (auto& entry : remoteInboxes_) close(entry.second.eventFd);
    remoteInboxes_.clear();
    for (auto& entry : participants_) {
        if (entry.second.eventFd >= 0) {
            close(entry.second.eventFd);
            entry.second.eventFd = -1;
        }
        if (entry.second.pidFd >= 0) {
            close(entry.second.pidFd);
            entry.second.pidFd = -1;
        }
    }
    participants_.clear();
    waiters_.clear();
    reserved_.clear();
    leases_.clear();
    leaseKeys_.clear();
    publicationLeases_.clear();
    publications_.clear();
    if (epollFd_ >= 0) {
        close(epollFd_);
        epollFd_ = -1;
    }
#endif
}

} // namespace agentc::root1
