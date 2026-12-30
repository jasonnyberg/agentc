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
    return reserve(producer, std::vector<RecipientSpec>{{reader, target}}, size,
                   std::move(notification), stream);
}

HubPublications::Entry* HubPublications::reserve(uint64_t producer,
        const std::vector<RecipientSpec>& recipients, size_t size,
        root1::MailboxDescriptor notification, uint32_t stream) {
    const auto version = notification.correlationId;
    if (!producer || recipients.empty() || !size || size > kMaxPayloadBytes || version <= lastReservation_ ||
        (stream && !streams_.count(stream)))
        throw std::invalid_argument("invalid publication reservation");
    std::set<uint64_t> unique;
    for (const auto& recipient : recipients)
        if (!recipient.incarnation || recipient.target.empty() || !unique.insert(recipient.incarnation).second)
            throw std::invalid_argument("invalid or duplicate publication recipient");
    size_t retained = 0;
    for (const auto& [id, item] : entries_) retained += item.size;
    if (entries_.size() >= 64 || size > kMaxRetained - retained) return nullptr;
    for (const auto& recipient : recipients) {
        size_t pins = 0;
        for (const auto& [id, item] : entries_)
            if (item.recipients.count(recipient.incarnation)) ++pins;
        if (pins >= 8) return nullptr;
    }
    auto origin = decodeMessage(notification);
    auto layer = stream ? stream : broker_.leasePublicationLayer(custodian_, UINT64_MAX);
    if (!layer) throw std::runtime_error("publication lease refused");
    lastReservation_ = version;
    auto& item = entries_.try_emplace(Key{layer, version}).first->second;
    item.producer = producer;
    item.reader = recipients.front().incarnation; // legacy diagnostics; recipients is authoritative
    item.target = recipients.front().target;
    for (const auto& recipient : recipients)
        item.recipients.emplace(recipient.incarnation, Entry::Recipient{recipient.target, {}});
    item.size = size;
    item.version = version;
    item.deadline = Clock::now() + kTransferTimeout;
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
    Json recipients = Json::array();
    for (const auto& [incarnation, recipient] : item.recipients) recipients.push_back(incarnation);
    Json manifest = {{"schema", "agentc.root1.publication.v1"}, {"hub_epoch", directory_.epoch()},
                     {"layer_id", layer}, {"epoch", version}, {"permission", "read_only"},
                     {"immutable", true}, {"root_descriptor", publication.rootDescriptor},
                     {"root_layer_id", layer}, {"root_slab_id", publication.rootHandle.slabId},
                     {"root_offset", publication.rootHandle.offset}, {"root_generation", producer},
                     {"readers", recipients}, {"payload", metadata}};
    if (item.recipients.size() == 1) manifest["reader"] = item.reader;
    const auto bytes = manifest.dump();
    publication.manifestPath = directory_.writePublicationManifest(layer, version, bytes);
    publication.manifestHash = root1::publicationHash(bytes);
    std::string error;
    const auto previous = broker_.lookupPublication(layer);
    if (!broker_.registerPublication(publication, &error)) throw std::runtime_error(error);
    if (previous) {
        auto old = entries_.find({layer, previous->epoch});
        if (old != entries_.end()) {
            for (auto recipient = old->second.recipients.begin(); recipient != old->second.recipients.end();) {
                if (recipient->second.state == Entry::RecipientState::Offered)
                    recipient = old->second.recipients.erase(recipient);
                else ++recipient;
            }
            if (old->second.recipients.empty()) entries_.erase(old);
            else {
                old->second.state = Entry::State::Pinned;
                old->second.deadline = Clock::time_point::max();
            }
        }
    }
    item.state = Entry::State::Offered;
    item.deadline = Clock::now() + kTransferTimeout;
    for (auto& [incarnation, recipient] : item.recipients) {
        recipient.notification = item.notification;
    }
    return &item;
}

const HubPublications::Entry* HubPublications::acquire(uint64_t reader, uint32_t layer,
                                                       uint64_t version, uint64_t generation) {
    auto it = entries_.find({layer, version});
    if (it == entries_.end()) return nullptr;
    auto& item = it->second;
    auto recipient = item.recipients.find(reader);
    const auto publication = broker_.lookupPublication(layer);
    if (recipient == item.recipients.end() || !publication || publication->epoch != version ||
        item.producer != generation || item.state != Entry::State::Offered ||
        recipient->second.state != Entry::RecipientState::Offered || item.deadline <= Clock::now())
        return nullptr;
    recipient->second.state = Entry::RecipientState::Pinned;
    const bool hasOffer = std::any_of(item.recipients.begin(), item.recipients.end(), [](const auto& pair) {
        return pair.second.state == Entry::RecipientState::Offered;
    });
    item.state = hasOffer ? Entry::State::Offered : Entry::State::Pinned;
    if (!hasOffer) item.deadline = Clock::time_point::max();
    if (!hasOffer && !broker_.withdrawPublication(layer, custodian_, version))
        throw std::runtime_error("publication withdrawal failed");
    return &item;
}

const HubPublications::Entry& HubPublications::pinned(uint64_t reader, uint32_t layer, uint64_t version) const {
    const auto& item = entries_.at({layer, version});
    const auto recipient = item.recipients.find(reader);
    if (recipient == item.recipients.end() || recipient->second.state != Entry::RecipientState::Pinned)
        throw std::runtime_error("invalid publication pin");
    return item;
}

const root1::MailboxDescriptor& HubPublications::notification(uint64_t reader, uint32_t layer,
                                                               uint64_t version) const {
    return entries_.at({layer, version}).recipients.at(reader).notification;
}

void HubPublications::release(uint64_t reader, uint32_t layer, uint64_t version) {
    auto it = entries_.find({layer, version});
    if (it == entries_.end()) throw std::runtime_error("invalid publication release");
    auto recipient = it->second.recipients.find(reader);
    if (recipient == it->second.recipients.end() || recipient->second.state != Entry::RecipientState::Pinned)
        throw std::runtime_error("invalid publication release");
    it->second.recipients.erase(recipient);
    if (it->second.recipients.empty()) retire(layer, version);
}

void HubPublications::abandon(uint64_t reader, uint32_t layer, uint64_t version) {
    auto it = entries_.find({layer, version});
    if (it == entries_.end()) return;
    auto recipient = it->second.recipients.find(reader);
    if (recipient == it->second.recipients.end()) return;
    if (recipient->second.state == Entry::RecipientState::Pinned)
        throw std::runtime_error("cannot abandon a pinned publication");
    it->second.recipients.erase(recipient);
    if (it->second.recipients.empty()) retire(layer, version);
    else if (it->second.state == Entry::State::Offered) {
        const bool anyOffer = std::any_of(it->second.recipients.begin(), it->second.recipients.end(), [](const auto& pair) {
            return pair.second.state == Entry::RecipientState::Offered;
        });
        if (!anyOffer) {
            broker_.withdrawPublication(layer, custodian_, version);
            it->second.state = Entry::State::Pinned;
            it->second.deadline = Clock::time_point::max();
        }
    }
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
        auto& item = it->second;
        if (item.state != Entry::State::Offered || item.deadline > now || !streams_.count(it->first.first)) {
            ++it;
            continue;
        }
        for (auto recipient = item.recipients.begin(); recipient != item.recipients.end();) {
            if (recipient->second.state == Entry::RecipientState::Offered) recipient = item.recipients.erase(recipient);
            else ++recipient;
        }
        const auto [layer, version] = it->first;
        broker_.withdrawPublication(layer, custodian_, version);
        changed = true;
        if (item.recipients.empty()) it = entries_.erase(it);
        else {
            item.state = Entry::State::Pinned;
            item.deadline = Clock::time_point::max();
            ++it;
        }
    }
    return changed;
}

size_t HubPublications::detach(uint64_t incarnation) {
    size_t pins = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        auto& item = it->second;
        auto recipient = item.recipients.find(incarnation);
        if (recipient != item.recipients.end()) {
            if (recipient->second.state == Entry::RecipientState::Pinned) ++pins;
            item.recipients.erase(recipient);
        }
        if (item.state == Entry::State::Staging && item.recipients.empty()) {
            // Keep a receipt until the producer's late commit or stage timeout;
            // the producer may still own its duplicate writable descriptor.
            item.backing.reset();
            item.state = Entry::State::ReaderLost;
            item.reader = 0;
            ++it;
            continue;
        }
        if (item.producer == incarnation && item.state != Entry::State::ReaderLost) {
            const bool wasOffered = item.state == Entry::State::Offered;
            for (auto reader = item.recipients.begin(); reader != item.recipients.end();) {
                if (reader->second.state == Entry::RecipientState::Offered) reader = item.recipients.erase(reader);
                else ++reader;
            }
            if (wasOffered && !item.recipients.empty())
                broker_.withdrawPublication(it->first.first, custodian_, item.version);
            if (item.recipients.empty()) {
                const auto [layer, version] = it++->first;
                retire(layer, version);
                continue;
            }
            item.state = Entry::State::Pinned;
            item.deadline = Clock::time_point::max();
        }
        if (item.recipients.empty()) {
            const auto [layer, version] = it++->first;
            retire(layer, version);
        } else if (item.state == Entry::State::Offered &&
                   std::none_of(item.recipients.begin(), item.recipients.end(), [](const auto& pair) {
                       return pair.second.state == Entry::RecipientState::Offered;
                   })) {
            broker_.withdrawPublication(it->first.first, custodian_, item.version);
            item.state = Entry::State::Pinned;
            item.deadline = Clock::time_point::max();
            ++it;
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
        Json readers = Json::array();
        for (const auto& [incarnation, recipient] : item.recipients)
            if (recipient.state == Entry::RecipientState::Offered) readers.push_back(incarnation);
        index[std::to_string(key.first)] = {{"version", item.version}, {"producer", item.producer},
                                            {"readers", readers}, {"payload", item.metadata}};
        if (readers.size() == 1) index[std::to_string(key.first)]["reader"] = readers.front();
    }
    return index;
}
} // namespace agentc::edict::hub
