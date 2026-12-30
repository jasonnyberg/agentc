// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>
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
    // Idempotent installation of a validated, immutable topology, not a
    // request to resume a process. Returns the original durable receipt.
    nlohmann::json installTopology(const std::string& requestId, const nlohmann::json& topology);
    // Only the verified installation's definitions survive, never its sessions.
    nlohmann::json readerChanges() const;
    // Called on the supervisor thread. prepare runs once for a new operation
    // under the catalog lock; it must not re-enter the directory.
    nlohmann::json changeReader(const nlohmann::json& action,
                                const std::function<nlohmann::json()>& prepare);
    void define(const std::string& id, const nlohmann::json& definition);
    static bool validId(const std::string& id);

    // Linux local admission only. Returned descriptors belong to the caller.
    int listenControl();
    static int connectControl(const std::string& path, uint64_t& epoch);

    // Both return caller-owned CLOEXEC descriptors. The child must keep its
    // independently opened state lock alive for the entire writer lifetime.
    int createInbox(uint64_t incarnation);
    // Returns a path relative to the pinned root FD for G106 verification.
    // The next catalog commit persists this version even if the offer is gone.
    std::string writePublicationManifest(uint32_t layer, uint64_t version, const std::string& bytes);
    static int lockState(const std::string& path, const std::string& id, uint64_t expectedEpoch = 0);

private:
    nlohmann::json checkedCatalog() const; // caller holds commitMutex_
    int root_;
    int owner_;
    uint64_t socketInode_ = 0;
    uint64_t epoch_ = 1;
    uint64_t revision_ = 0;
    uint64_t publicationFloor_ = 0;
    nlohmann::json receipts_ = nlohmann::json::object();
    std::string installation_;
    nlohmann::json changes_ = nlohmann::json::array();
    mutable std::mutex commitMutex_;
};

} // namespace agentc::edict::hub
