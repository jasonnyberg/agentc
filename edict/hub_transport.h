// Native side of the Root1 service protocol. FDs never enter an Edict value.
#pragma once

#include "../core/root1_resource_broker.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <utility>
#include <unistd.h>

namespace agentc::edict::hub {
using Json = nlohmann::json;
constexpr int kChildChannel = 3;
constexpr int kStartupMs = 5000;

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }
    void reset(int fd = -1) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = fd;
    }
private:
    int fd_;
};

struct Channel {
    int fd;
    uint64_t epoch;
    uint64_t incarnation;
    void send(Json packet, const std::vector<int>& rights = {}) const;
    // Service pump opts in to exactly one FD on stage/view frames only.
    Json receive(Fd* grant = nullptr) const;
    // Managed-worker bootstrap only; not accepted by the service pump.
    Json receiveCode(Fd& code) const;
};

// The two exceptional frames are HELLO (no epoch yet) and WELCOME (two rights).
Json readPacket(int fd, Fd* mapping = nullptr, Fd* bell = nullptr);
pid_t spawnService(Fd& parent);
bool encodeMessage(root1::MailboxDescriptor& out, uint64_t sender, const std::string& name,
                   const std::string& op, const std::string& payload, bool reply);
Json decodeMessage(const root1::MailboxDescriptor& in);

// Broker grants use token order, not the supervisor's message sequence.
// An OwnerDied notice and its grant may straddle two drain batches.
class GrantDecoder {
public:
    explicit GrantDecoder(uint64_t epoch) : epoch_(epoch) {}
    bool consume(const root1::MailboxDescriptor& descriptor);
private:
    uint64_t epoch_, last_ = 0;
    std::optional<root1::MailboxDescriptor> pending_;
};
} // namespace agentc::edict::hub
