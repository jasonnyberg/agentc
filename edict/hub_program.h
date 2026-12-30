// This file is part of AgentC. SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace agentc::edict::hub {

// Native-only artifact produced from a trusted entry by this executable.
std::string compileHubCode(const std::string& source);

class HubCode {
public:
    HubCode(int fd, const nlohmann::json& metadata);
    ~HubCode();
    std::string_view entry() const;
    std::string_view word(std::string_view source) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// One trusted Edict module and its private workspace. The module declares
// [ ... ] @on.<kind> handlers, optional [ ... ] @word.<name> helpers, and
// (for a root) an object @topology. Seed and event data are not Edict source.
class HubProgram {
public:
    HubProgram(const std::string& source, const nlohmann::json& seed);
    HubProgram(std::shared_ptr<const HubCode> code, const nlohmann::json& seed);
    ~HubProgram();

    nlohmann::json topology() const;
    size_t sharedWordCount() const;
    // A failed VM turn is terminal: discard this instance rather than resume it.
    nlohmann::json turn(const nlohmann::json& event);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace agentc::edict::hub
