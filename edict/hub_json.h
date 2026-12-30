// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace agentc::edict::hub {

// Control frames and catalog snapshots are length-delimited. Do not let
// a raw NUL terminate the document or a later key replace an identity field.
inline nlohmann::json parseHubObject(const std::string& bytes) {
    using Json = nlohmann::json;
    using Event = Json::parse_event_t;
    if (bytes.find('\0') != std::string::npos) throw std::runtime_error("hub: embedded NUL in JSON");
    std::vector<std::set<std::string>> keys;
    auto uniqueKeys = [&](int, Event event, Json& value) {
        if (event == Event::object_start) keys.emplace_back();
        if (event == Event::object_end) keys.pop_back();
        if (event == Event::key && !keys.back().insert(value.get<std::string>()).second)
            throw std::runtime_error("hub: duplicate JSON key");
        return true;
    };
    auto doc = Json::parse(bytes, uniqueKeys, false);
    if (!doc.is_object()) throw std::runtime_error("hub: invalid JSON object");
    return doc;
}

} // namespace agentc::edict::hub
