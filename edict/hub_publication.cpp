#include "hub_publication.h"
#include "hub_payload.h"

namespace agentc::edict::hub {
namespace {
using namespace std::chrono_literals;
constexpr size_t kMaxRetained = 32 * 1024 * 1024;
constexpr auto kTransferTimeout = 5s;
}

HubPublications::HubPublications(root1::Root1ResourceBroker& broker, HubDirectory& directory)
    : broker_(broker), directory_(directory), custodian_(broker.registerParticipant()) {}

HubPublications::Entry* HubPublications::reserve(uint64_t producer, uint64_t reader,
        const std::string& target, size_t size, root1::MailboxDescriptor notification) {
    if (!producer || !reader || !size || size > kMaxPayloadBytes || !notification.correlationId)
        throw std::invalid_argument("invalid publication reservation");
    size_t retained = 0, pins = 0;
    for (const auto& [id, item] : entries_) {
        retained += item.size;
        if (item.reader == reader) ++pins;
    }
    if (entries_.size() >= 64 || pins >= 8 || size > kMaxRetained - retained) return nullptr;
    // A fresh layer per delivery. Hub epoch fences reused layer IDs after restart.
    // Staging/offer timeout is driven by supervisor epoll, not client ticks.
    auto layer = broker_.leasePublicationLayer(custodian_, UINT64_MAX);
    if (!layer) throw std::runtime_error("publication lease refused");
    auto& item = entries_.try_emplace(layer).first->second;
    item.producer = producer;
    item.reader = reader;
    item.target = target;
    item.size = size;
    item.version = notification.correlationId;
    item.deadline = Clock::now() + kTransferTimeout;
    // Only the handle is carried in the ring. The authenticated response to
    // acquisition supplies routing metadata with the read-only descriptor.
    item.origin = decodeMessage(notification);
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
        retire(layer);
        throw;
    }
    return &item;
}

HubPublications::Entry& HubPublications::publish(uint64_t producer, uint32_t layer,
                                                 uint64_t version, const Json& metadata) {
    auto& item = entries_.at(layer);
    if (item.producer != producer || item.version != version || item.state != Entry::State::Staging ||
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
    publication.manifestPath = directory_.writePublicationManifest(layer, bytes);
    publication.manifestHash = root1::publicationHash(bytes);
    std::string error;
    if (!broker_.registerPublication(publication, &error)) throw std::runtime_error(error);
    item.state = Entry::State::Offered;
    item.deadline = Clock::now() + kTransferTimeout;
    return item;
}

const HubPublications::Entry* HubPublications::acquire(uint64_t reader, uint32_t layer,
                                                       uint64_t version, uint64_t generation) {
    auto it = entries_.find(layer);
    if (it == entries_.end()) return nullptr;
    auto& item = it->second;
    const auto publication = broker_.lookupPublication(layer);
    if (!publication || publication->epoch != version || item.version != version || item.reader != reader ||
        item.producer != generation || item.state != Entry::State::Offered || item.deadline <= Clock::now())
        return nullptr;
    // Withdraw visibility first. The pin owns the sealed bytes until release or reader exit.
    if (!broker_.retirePublication(layer, custodian_)) throw std::runtime_error("publication withdrawal failed");
    item.state = Entry::State::Pinned;
    item.deadline = Clock::time_point::max();
    return &item;
}

const HubPublications::Entry& HubPublications::pinned(uint64_t reader, uint32_t layer, uint64_t version) const {
    const auto& item = entries_.at(layer);
    if (item.reader != reader || item.version != version || item.state != Entry::State::Pinned)
        throw std::runtime_error("invalid publication pin");
    return item;
}

void HubPublications::retire(uint32_t layer) {
    auto it = entries_.find(layer);
    if (it == entries_.end()) return;
    if (it->second.state != Entry::State::Pinned) broker_.retirePublication(layer, custodian_);
    entries_.erase(it);
}

void HubPublications::detach(uint64_t incarnation) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        const auto& item = it->second;
        if (item.reader == incarnation || (item.producer == incarnation && item.state != Entry::State::Pinned)) {
            auto layer = it++->first;
            retire(layer);
        } else ++it;
    }
}

HubPublications::Clock::time_point HubPublications::deadline() const {
    auto result = Clock::time_point::max();
    for (const auto& [layer, item] : entries_) result = std::min(result, item.deadline);
    return result;
}

Json HubPublications::catalog() const {
    auto index = Json::object();
    for (const auto& [layer, item] : entries_) {
        if (item.state != Entry::State::Offered) continue;
        index[std::to_string(layer)] = {{"version", item.version}, {"producer", item.producer},
                                        {"reader", item.reader}, {"payload", item.metadata}};
    }
    return index;
}
} // namespace agentc::edict::hub
