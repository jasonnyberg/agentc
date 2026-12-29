#include "hub_publication.h"
#include "hub_payload.h"

namespace agentc::edict::hub {
namespace {
using namespace std::chrono_literals;
constexpr size_t kMaxRetained = 32 * 1024 * 1024;
constexpr auto kTransferTimeout = 5s;
}

HubPublications::HubPublications(root1::Root1ResourceBroker& broker, HubDirectory& directory)
    : broker_(broker), directory_(directory), custodian_(broker.registerParticipant()),
      lastReservation_(directory.publicationFloor()) {}

HubPublications::~HubPublications() {
    for (const auto& [key, item] : entries_)
        if (!streams_.count(key.first)) broker_.retirePublication(key.first, custodian_);
    for (auto layer : streams_) broker_.retirePublication(layer, custodian_);
}

uint32_t HubPublications::leaseStream() {
    auto layer = broker_.leasePublicationLayer(custodian_, UINT64_MAX);
    if (!layer) throw std::runtime_error("publication stream lease refused");
    streams_.insert(layer);
    return layer;
}

HubPublications::Entry* HubPublications::reserve(uint64_t producer, uint64_t reader,
        const std::string& target, size_t size, root1::MailboxDescriptor notification, uint32_t stream) {
    const auto version = notification.correlationId;
    if (!producer || !reader || !size || size > kMaxPayloadBytes || version <= lastReservation_ ||
        (stream && !streams_.count(stream)))
        throw std::invalid_argument("invalid publication reservation");
    size_t retained = 0, pins = 0;
    for (const auto& [id, item] : entries_) {
        retained += item.size;
        if (item.reader == reader) ++pins;
    }
    if (entries_.size() >= 64 || pins >= 8 || size > kMaxRetained - retained) return nullptr;
    auto origin = decodeMessage(notification);
    // Staging/offer timeout is driven by supervisor epoll, not client ticks.
    auto layer = stream ? stream : broker_.leasePublicationLayer(custodian_, UINT64_MAX);
    if (!layer) throw std::runtime_error("publication lease refused");
    lastReservation_ = version;
    auto& item = entries_.try_emplace(Key{layer, version}).first->second;
    item.producer = producer;
    item.reader = reader;
    item.target = target;
    item.size = size;
    item.version = version;
    item.deadline = Clock::now() + kTransferTimeout;
    // Only the handle is carried in the ring. The authenticated response to
    // acquisition supplies routing metadata with the read-only descriptor.
    item.origin = std::move(origin);
    item.origin["kind"] = "publication";
    notification.inlineSize = 0;
    notification.inlineBytes.fill(0);
    notification.payloadKind = root1::MailboxPayloadKind::PublishedSlab;
    notification.grantToken = item.version;
    notification.payloadHandle = {layer, 1, 0, producer};
    item.notification = notification;
    try {
        item.backing.reset(createPayload(size));
    } catch (...) {
        retire(layer, version);
        throw;
    }
    return &item;
}

HubPublications::Entry* HubPublications::publish(uint64_t producer, uint32_t layer,
                                                 uint64_t version, const Json& metadata) {
    auto it = entries_.find({layer, version});
    if (it == entries_.end()) throw std::runtime_error("invalid publication commit");
    auto& item = it->second;
    if (item.producer == producer && item.state == Entry::State::ReaderLost) {
        retire(layer, version);
        return nullptr;
    }
    if (item.producer != producer || item.state != Entry::State::Staging ||
        item.deadline <= Clock::now() || metadata.at("size") != item.size)
        throw std::runtime_error("invalid publication commit");
    item.backing.reset(sealPayload(item.backing.get(), metadata));
    item.metadata = metadata;
    root1::PublicationDescriptor publication;
    publication.owner = custodian_;
    publication.layerId = layer;
    publication.epoch = version;
    publication.rootDescriptor = "bytes-v1";
    publication.rootHandle = item.notification.payloadHandle;
    Json manifest = {{"schema", "agentc.root1.publication.v1"}, {"hub_epoch", directory_.epoch()},
                     {"layer_id", layer}, {"epoch", version},
                     {"permission", "read_only"}, {"immutable", true}, {"root_descriptor", publication.rootDescriptor},
                     {"root_layer_id", layer}, {"root_slab_id", publication.rootHandle.slabId},
                     {"root_offset", publication.rootHandle.offset}, {"root_generation", producer},
                     {"reader", item.reader}, {"payload", metadata}};
    const auto bytes = manifest.dump();
    publication.manifestPath = directory_.writePublicationManifest(layer, version, bytes);
    publication.manifestHash = root1::publicationHash(bytes);
    std::string error;
    const auto previous = broker_.lookupPublication(layer);
    if (!broker_.registerPublication(publication, &error)) throw std::runtime_error(error);
    // Replace only the prior discoverable offer. Acquired versions have
    // already been withdrawn and retain their own backing and quota.
    if (previous) entries_.erase({layer, previous->epoch});
    item.state = Entry::State::Offered;
    item.deadline = Clock::now() + kTransferTimeout;
    return &item;
}

const HubPublications::Entry* HubPublications::acquire(uint64_t reader, uint32_t layer,
                                                       uint64_t version, uint64_t generation) {
    auto it = entries_.find({layer, version});
    if (it == entries_.end()) return nullptr;
    auto& item = it->second;
    const auto publication = broker_.lookupPublication(layer);
    if (!publication || publication->epoch != version || item.reader != reader ||
        item.producer != generation || item.state != Entry::State::Offered || item.deadline <= Clock::now())
        return nullptr;
    // Withdraw visibility first. The pin owns the sealed bytes until release or reader exit.
    if (!broker_.withdrawPublication(layer, custodian_, version)) throw std::runtime_error("publication withdrawal failed");
    item.state = Entry::State::Pinned;
    item.deadline = Clock::time_point::max();
    return &item;
}

const HubPublications::Entry& HubPublications::pinned(uint64_t reader, uint32_t layer, uint64_t version) const {
    const auto& item = entries_.at({layer, version});
    if (item.reader != reader || item.state != Entry::State::Pinned)
        throw std::runtime_error("invalid publication pin");
    return item;
}

void HubPublications::retire(uint32_t layer, uint64_t version) {
    auto it = entries_.find({layer, version});
    if (it == entries_.end()) return;
    if (!streams_.count(layer)) broker_.retirePublication(layer, custodian_);
    else if (it->second.state == Entry::State::Offered) broker_.withdrawPublication(layer, custodian_, version);
    entries_.erase(it);
}

bool HubPublications::expireStreamOffers(Clock::time_point now) {
    bool changed = false;
    for (auto it = entries_.begin(); it != entries_.end();) {
        const auto& item = it->second;
        if (item.state == Entry::State::Offered && item.deadline <= now && streams_.count(it->first.first)) {
            const auto [layer, version] = it++->first;
            retire(layer, version);
            changed = true;
        } else ++it;
    }
    return changed;
}

size_t HubPublications::detach(uint64_t incarnation) {
    size_t pins = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        auto& item = it->second;
        if (item.reader == incarnation && item.producer != incarnation && item.state == Entry::State::Staging) {
            // The producer still has the writable FD. Keep charging its bytes
            // until commit, detach or the original staging deadline.
            item.backing.reset();
            item.state = Entry::State::ReaderLost;
            item.reader = 0;
            ++it;
            continue;
        }
        if (item.reader == incarnation || (item.producer == incarnation && item.state != Entry::State::Pinned)) {
            if (item.state == Entry::State::Pinned) ++pins;
            const auto [layer, version] = it++->first;
            retire(layer, version);
        } else ++it;
    }
    return pins;
}

HubPublications::Clock::time_point HubPublications::deadline() const {
    auto result = Clock::time_point::max();
    for (const auto& [key, item] : entries_) result = std::min(result, item.deadline);
    return result;
}

Json HubPublications::catalog() const {
    auto index = Json::object();
    for (const auto& [key, item] : entries_) {
        if (item.state != Entry::State::Offered) continue;
        index[std::to_string(key.first)] = {{"version", item.version}, {"producer", item.producer},
                                            {"reader", item.reader}, {"payload", item.metadata}};
    }
    return index;
}
} // namespace agentc::edict::hub
