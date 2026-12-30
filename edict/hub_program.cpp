// This file is part of AgentC. SPDX-License-Identifier: LGPL-3.0-or-later
#include "hub_program.h"

#include "edict_vm.h"

#include <stdexcept>

namespace agentc::edict::hub {
namespace {
using nlohmann::json;
using Node = CPtr<ListreeValue>;

Node field(Node object, const std::string& name) {
    auto item = object->find(name);
    return item ? item->getValue() : nullptr;
}

Node frozenData(const json& data) {
    auto value = fromJson(data.dump());
    if (!value) throw std::runtime_error("hub: invalid JSON data");
    value->setReadOnly(true);
    return value;
}

// Use the VM's compiled-thunk representation. Ordinary [ ... ] words are
// strings that EVAL would otherwise parse again on every invocation.
Node thunk(const BytecodeBuffer& code) {
    const auto& bytes = code.getData();
    auto value = createStringValue(std::string(bytes.begin(), bytes.end()), LtvFlags::Binary);
    addNamedItem(value, ".code_frame", createStringValue("1"));
    value->setReadOnly(true);
    return value;
}

Node compileWords(Node declarations) {
    if (!declarations || declarations->isListMode())
        throw std::runtime_error("hub: missing declaration dictionary");
    Node words;
    declarations->forEachTree([&](const std::string& name, CPtr<ListreeItem>& item) {
        auto body = item ? item->getValue() : nullptr;
        if (!body || body->isReadOnly() || !body->getData() ||
            (body->getFlags() & LtvFlags::Binary) != LtvFlags::None) {
            throw std::runtime_error("hub: expected a source block for " + name);
        }
        const std::string source(static_cast<const char*>(body->getData()), body->getLength());
        if (!words) words = createNullValue();
        addNamedItem(words, name, thunk(EdictCompiler().compile(source)));
    });
    if (words) words->setReadOnly(true);
    return words;
}

} // namespace

struct HubProgram::Impl {
    Node root = createNullValue();
    EdictVM vm{root};
    Node handlers;
    // A new lexical scope owns event and all local bindings. CTX_POP merges
    // results into the parent stack, then / discards just the scope itself.
    BytecodeBuffer invoke = EdictCompiler().compile("< handler! > /");

    Impl(const std::string& source, const json& seed) {
        vm.setLookupMode(EdictVM::LookupMode::StrictFail);
        const auto input = frozenData(seed);
        addNamedItem(root, "seed", input);
        addNamedItem(root, "workspace", createNullValue());
        addNamedItem(root, "on", createNullValue());
        addNamedItem(root, "word", createNullValue());
        // CONCAT exists in the VM but has no default source spelling.
        BytecodeBuffer concat;
        concat.addOp(VMOP_CONCAT);
        addNamedItem(root, "concat", thunk(concat));

        execute(EdictCompiler().compile(source));
        if (vm.getStackSize() != 0) throw std::runtime_error("hub: module left data on stack");
        if (field(root, "seed") != input) throw std::runtime_error("hub: module replaced seed");
        handlers = compileWords(field(root, "on"));
        if (!handlers) throw std::runtime_error("hub: no event handlers declared");
        addNamedItem(root, "on", handlers);
        if (auto helpers = compileWords(field(root, "word"))) addNamedItem(root, "word", helpers);
    }

    void execute(const BytecodeBuffer& code) {
        const int state = vm.execute(code);
        if (state & VM_ERROR) throw std::runtime_error("hub: " + vm.getError());
        if (state & VM_YIELD) throw std::runtime_error("hub: unexpected yield");
        if (!(state & VM_COMPLETE) || vm.getResourceDepth(VMRES_STATE) != 0)
            throw std::runtime_error("hub: incomplete execution or unhandled Edict failure");
        if (vm.getResourceDepth(VMRES_STACK) != 1 || vm.getResourceDepth(VMRES_DICT) != 1 ||
            vm.getResourceDepth(VMRES_FUNC) != 0 || vm.getResourceDepth(VMRES_EXCP) != 0)
            throw std::runtime_error("hub: unbalanced VM frames");
    }
};

HubProgram::HubProgram(const std::string& source, const json& seed) {
    ScopedPrivatePayloads payloads;
    impl_ = std::make_unique<Impl>(source, seed);
}

HubProgram::~HubProgram() = default;

json HubProgram::topology() const {
    if (!impl_) throw std::runtime_error("hub: failed program");
    auto data = json::parse(toJson(field(impl_->root, "topology")));
    if (!data.is_object()) throw std::runtime_error("hub: expected a topology object");
    // Edict's JSON bridge represents scalar booleans as strings. Convert
    // only route flags, not arbitrary service input or payload strings.
    auto routes = data.find("routes");
    if (routes != data.end() && routes->is_array()) {
        for (auto& route : *routes) {
            for (const auto* key : {"reply", "publication", "replace"}) {
                auto flag = route.find(key);
                if (flag != route.end() && (*flag == "true" || *flag == "false"))
                    *flag = (*flag == "true");
            }
        }
    }
    return data;
}

json HubProgram::turn(const json& event) {
    ScopedPrivatePayloads payloads;
    if (!impl_) throw std::runtime_error("hub: failed program");
    auto kind = event.find("kind");
    if (kind == event.end() || !kind->is_string()) throw std::runtime_error("hub: missing event kind");
    // Exact dictionary key, never an expression, cursor path or source code.
    auto handler = field(impl_->handlers, kind->get_ref<const std::string&>());
    if (!handler) throw std::runtime_error("hub: no handler for event kind");
    auto local = createNullValue();
    addNamedItem(local, "event", frozenData(event));
    addNamedItem(local, "handler", handler);
    try {
        impl_->vm.pushData(local);
        impl_->execute(impl_->invoke);
        if (impl_->vm.getStackSize() != 1) throw std::runtime_error("hub: expected exactly one result");
        auto result = json::parse(toJson(impl_->vm.popData()));
        auto action = result.find("action");
        if (action == result.end() || !action->is_string() || *action == "")
            throw std::runtime_error("hub: expected an action object");
        return result;
    } catch (...) {
        // Never resume a yielded/failed activation or reuse partial mutations.
        impl_.reset();
        throw;
    }
}

} // namespace agentc::edict::hub
