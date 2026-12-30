// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hub_resources.h"
#include "hub_directory.h"

#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace agentc::edict::hub {
namespace {
Json failure(const char* reason) { return {{"kind", "error"}, {"payload", reason}}; }

// The broker's token sequence is process-local. Edict can retain or pass
// strings, so a fresh channel alone cannot fence a saved token on restart.
std::string grantHandle(uint64_t epoch, uint64_t token) {
    return std::to_string(epoch) + ":" + std::to_string(token);
}
}

void HubResources::configure(const Json& definitions, const std::set<std::string>& services) {
    if (!definitions.is_array() || definitions.size() > root1::kCoordinationResourceSlots)
        throw std::runtime_error("invalid resource definitions");
    for (const auto& def : definitions) {
        const auto name = def.at("id").get<std::string>();
        const auto& allow = def.at("allow");
        if (def.size() != (def.contains("lease_ms") ? 3u : 2u) || !HubDirectory::validId(name) ||
            entries_.count(name) || !allow.is_array() || allow.empty())
            throw std::runtime_error("invalid or duplicate hub resource");
        auto& entry = entries_[name];
        // These are logical keys only. No application can map the state word.
        entry.key.slabId = static_cast<uint32_t>(entries_.size());
        entry.key.generation = epoch_;
        for (const auto& item : allow) {
            const auto service = item.get<std::string>();
            if (!services.count(service) || !entry.allowed.insert(service).second)
                throw std::runtime_error("invalid resource permission");
        }
        const auto text = def.value("lease_ms", "5000");
        unsigned ms = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, ms);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !ms || ms > 60000)
            throw std::runtime_error("invalid resource lease duration");
        entry.duration = std::chrono::milliseconds(ms);
    }
}

void HubResources::bind(const std::string& service, uint64_t participant) {
    for (auto& [name, entry] : entries_) {
        if (entry.allowed.count(service) && !broker_.authorizeRemoteResource(participant, entry.key, entry.state))
            throw std::runtime_error("cannot bind resource " + name);
    }
}

void HubResources::Entry::transferred(const char* why, Clock::time_point now) {
    owner = state.owner();
    claimed = 0;
    cause = why;
    deadline = owner ? now + duration : Clock::time_point::max();
}

Json HubResources::action(uint64_t participant, const Json& body) {
    if (!body.contains("resource") || !body.at("resource").is_string()) return failure("invalid_resource_action");
    const auto& action = body.at("action");
    const auto name = body.at("resource").get<std::string>();
    auto it = entries_.find(name);
    if (it == entries_.end()) return failure("denied");
    auto& entry = it->second;
    if (action == "resource_acquire") {
        if (body.size() != 2) return failure("invalid_resource_action");
        const auto status = broker_.acquireOrQueue(entry.key, entry.state, participant);
        switch (status) {
        case root1::AcquireStatus::InvalidParticipant: return failure("denied");
        case root1::AcquireStatus::WouldBlock: return failure("would_block");
        case root1::AcquireStatus::Queued: return {{"kind", "queued"}, {"resource", name}};
        case root1::AcquireStatus::Acquired:
            if (entry.owner == participant) return failure("already_owned");
            entry.transferred("acquire", Clock::now());
            return nullptr;
        }
    }
    if ((action != "resource_release" && action != "resource_renew") || body.size() != 3 || !body.contains("grant"))
        return failure("invalid_resource_action");
    const auto token = entry.claimed;
    const auto now = Clock::now();
    if (!token || entry.deadline <= now || body.at("grant") != grantHandle(epoch_, token) ||
        !broker_.hasRemoteGrant(entry.key, participant, token)) return failure("stale_grant");
    if (action == "resource_renew") {
        entry.deadline = now + entry.duration;
    } else {
        if (!broker_.release(entry.key, entry.state, participant, token)) return failure("stale_grant");
        entry.transferred("release", now);
    }
    return {{"kind", action == "resource_renew" ? "renewed" : "resource_released"},
            {"resource", name}, {"grant", body.at("grant")}};
}

Json HubResources::claim(uint64_t participant, uint64_t slot, uint64_t token) {
    for (auto& [name, entry] : entries_) {
        if (entry.key.slabId != slot) continue;
        if (entry.claimed || entry.deadline <= Clock::now() || !broker_.hasRemoteGrant(entry.key, participant, token))
            break;
        entry.claimed = token;
        return {{"kind", "granted"}, {"resource", name}, {"grant", grantHandle(epoch_, token)}, {"cause", entry.cause}};
    }
    return failure("stale_grant");
}

void HubResources::detached(uint64_t participant) {
    const auto now = Clock::now();
    for (auto& [name, entry] : entries_)
        if (entry.owner == participant) entry.transferred("owner_lost", now);
}

HubResources::Clock::time_point HubResources::deadline() const {
    auto next = Clock::time_point::max();
    for (const auto& [name, entry] : entries_) next = std::min(next, entry.deadline);
    return next;
}

Json HubResources::expire(Clock::time_point now) {
    auto expired = Json::array();
    for (auto& [name, entry] : entries_) {
        if (!entry.owner || entry.deadline > now) continue;
        if (!broker_.recoverAbandonedResource(entry.key, entry.state, entry.owner, "resource lease expired"))
            throw std::runtime_error("lost resource ownership during expiry");
        expired.push_back({{"kind", "expired"}, {"resource", name}, {"participant", entry.owner}});
        entry.transferred("expired", now);
    }
    return expired;
}

Json HubResources::owners() const {
    auto result = Json::object();
    for (const auto& [name, entry] : entries_)
        if (entry.owner) result[name] = entry.owner;
    return result;
}
} // namespace agentc::edict::hub
