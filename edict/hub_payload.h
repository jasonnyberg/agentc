// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "hub_transport.h"
#include <cstddef>
#include <string>
#include <string_view>

namespace agentc::edict::hub {
constexpr size_t kMaxPayloadBytes = 8 * 1024 * 1024;
constexpr size_t kMaxSliceBytes = 4096;

// Descriptor arguments are borrowed; returned descriptors belong to the caller.
int createPayload(size_t size);
Json writePayload(int fd, std::string_view data, size_t repeat);
// Sealing is irreversible, even if the subsequent digest check fails.
int sealPayload(int fd, const Json& metadata);

// The mapping pins this publication independently of the descriptor's lifetime.
class PayloadView {
public:
    PayloadView(int fd, const Json& metadata);
    ~PayloadView();
    PayloadView(const PayloadView&) = delete;
    PayloadView& operator=(const PayloadView&) = delete;

    size_t size() const { return size_; }
    std::string slice(size_t offset, size_t length) const;
    std::string_view bytes() const { return {mapping_, size_}; }

private:
    size_t size_;
    char* mapping_;
};
} // namespace agentc::edict::hub
