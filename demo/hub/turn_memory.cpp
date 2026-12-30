// SPDX-License-Identifier: LGPL-3.0-or-later
// Isolate the retained VM turn from IPC, mapped publications and catalog writes.
#include "edict/hub_program.h"
#include "listree/listree.h"
#include <iostream>

using agentc::ListreeItem;
using agentc::ListreeValue;
using agentc::edict::hub::HubProgram;
using nlohmann::json;

namespace {
void sample(unsigned turns, bool active) {
    const auto values = Allocator<ListreeValue>::getAllocator().getStats();
    const auto items = Allocator<ListreeItem>::getAllocator().getStats();
    const auto blobs = BlobAllocator::getAllocator().getBlobStats();
    std::cout << json{{"turns", turns}, {"vm_active", active}, {"live_values", values.liveSlotCount},
                      {"live_items", items.liveSlotCount}, {"blob_bytes", blobs.usedBytes}}.dump() << '\n';
}
} // namespace

int main() {
    const json message = {{"kind", "message"}, {"payload", "ABCDEFGHIJKLMNOP"},
                          {"participant", "9001"}, {"from", "w0"}, {"correlation", "1"}, {"op", "step"}};
    {
        HubProgram worker(R"([ {"action":"reply"} @out event.payload @out.payload out ] @on.message)",
                          json::object());
        sample(0, true);
        for (unsigned i = 1; i <= 1000; ++i) {
            const auto action = worker.turn(message);
            if (action.at("action") != "reply" || action.at("payload") != message.at("payload")) return 1;
            if (i == 100 || i == 500 || i == 1000) sample(i, true);
        }
    }
    sample(1000, false);
}
