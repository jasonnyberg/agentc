// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>

namespace agentc::edict::hub {

// Lifetime of the broker's exclusive ownership of one hub epoch.
class HubDirectory {
public:
    explicit HubDirectory(const std::string& path);
    ~HubDirectory();
    HubDirectory(const HubDirectory&) = delete;
    HubDirectory& operator=(const HubDirectory&) = delete;

    uint64_t epoch() const { return epoch_; }
    uint64_t publicationFloor() const {
        std::lock_guard<std::mutex> guard(commitMutex_);
        return publicationFloor_;
    }
    void commit(const nlohmann::json& state);
    void define(const std::string& id, const nlohmann::json& definition);
    static bool validId(const std::string& id);

    // Both return caller-owned CLOEXEC descriptors. The child must keep its
    // independently opened state lock alive for the entire writer lifetime.
    int createInbox(uint64_t incarnation);
    // Returns a path relative to the pinned root FD for G106 verification.
    // The next catalog commit persists this version even if the offer is gone.
    std::string writePublicationManifest(uint32_t layer, uint64_t version, const std::string& bytes);
    static int lockState(const std::string& path, const std::string& id);

private:
    int root_;
    int owner_;
    uint64_t epoch_ = 1;
    uint64_t revision_ = 0;
    uint64_t publicationFloor_ = 0;
    mutable std::mutex commitMutex_;
};

} // namespace agentc::edict::hub
