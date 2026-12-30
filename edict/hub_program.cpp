// This file is part of AgentC. SPDX-License-Identifier: LGPL-3.0-or-later
#include "hub_program.h"

#include "edict_vm.h"
#include "hub_payload.h"

#include <map>
#include <set>
#include <stdexcept>

namespace agentc::edict::hub {
namespace {
using nlohmann::json;
using Node = CPtr<ListreeValue>;
constexpr std::string_view codeMagic = "AGHCODE1";

void appendSection(std::string& image, std::string_view data) {
    if (data.size() > kMaxPayloadBytes - 4 || image.size() > kMaxPayloadBytes - 4 - data.size())
        throw std::runtime_error("hub: compiled image too large");
    for (unsigned shift = 0; shift < 32; shift += 8)
        image.push_back(static_cast<char>((data.size() >> shift) & 0xff));
    image.append(data);
}

void appendSection(std::string& image, const BytecodeBuffer& code) {
    const auto& data = code.getData();
    appendSection(image, data.empty() ? std::string_view{} :
                  std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
}

std::string_view takeSection(std::string_view& bytes) {
    if (bytes.size() < 4) throw std::runtime_error("hub: truncated compiled image header");
    uint32_t size = 0;
    for (unsigned i = 0; i < 4; ++i)
        size |= uint32_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
    bytes.remove_prefix(4);
    if (size > bytes.size()) throw std::runtime_error("hub: truncated compiled image section");
    const auto section = bytes.substr(0, size);
    bytes.remove_prefix(size);
    return section;
}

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

Node borrowThunk(std::string_view bytes) {
    auto value = Node::make(const_cast<char*>(bytes.data()), bytes.size(), LtvFlags::Binary);
    addNamedItem(value, ".code_frame", createStringValue("1"));
    value->setReadOnly(true);
    return value;
}

Node compileWords(Node declarations, const HubCode* image, size_t& sharedWords) {
    if (!declarations || declarations->isListMode())
        throw std::runtime_error("hub: missing declaration dictionary");
    Node words;
    declarations->forEachTree([&](const std::string& name, CPtr<ListreeItem>& item) {
        auto body = item ? item->getValue() : nullptr;
        if (!body || body->isReadOnly() || !body->getData() ||
            (body->getFlags() & LtvFlags::Binary) != LtvFlags::None) {
            throw std::runtime_error("hub: expected a source block for " + name);
        }
        const std::string_view source(static_cast<const char*>(body->getData()), body->getLength());
        if (!words) words = createNullValue();
        const auto bytes = image ? image->word(source) : std::string_view{};
        if (!bytes.empty()) {
            addNamedItem(words, name, borrowThunk(bytes));
            ++sharedWords;
        } else {
            addNamedItem(words, name, thunk(EdictCompiler().compile(std::string(source))));
        }
    });
    if (words) words->setReadOnly(true);
    return words;
}

} // namespace

std::string compileHubCode(const std::string& source) {
    std::vector<std::string> literals;
    EdictCompiler compiler;
    const auto entry = compiler.compile(source, &literals);
    std::string image(codeMagic);
    appendSection(image, entry);
    // Bracket literals can also be data. Only use compiled bytes if the
    // private bootstrap actually binds that exact text as a handler/helper.
    const std::set<std::string> distinct(literals.begin(), literals.end());
    for (const auto& literal : distinct) {
        BytecodeBuffer code;
        try { code = compiler.compile(literal); }
        catch (const std::runtime_error&) { continue; }
        if (code.getData().empty()) continue;
        appendSection(image, literal);
        appendSection(image, code);
    }
    return image;
}

struct HubCode::Impl {
    PayloadView backing;
    std::string_view entry;
    std::map<std::string_view, std::string_view> words;

    Impl(int fd, const json& metadata) : backing(fd, metadata) {
        auto bytes = backing.bytes();
        if (bytes.substr(0, codeMagic.size()) != codeMagic)
            throw std::runtime_error("hub: invalid compiled image version");
        bytes.remove_prefix(codeMagic.size());
        entry = takeSection(bytes);
        while (!bytes.empty()) {
            auto source = takeSection(bytes);
            auto code = takeSection(bytes);
            if (source.empty() || code.empty() || !words.emplace(source, code).second)
                throw std::runtime_error("hub: invalid compiled image word");
        }
    }
};

HubCode::HubCode(int fd, const json& metadata) : impl_(std::make_unique<Impl>(fd, metadata)) {}
HubCode::~HubCode() = default;
std::string_view HubCode::entry() const { return impl_->entry; }
std::string_view HubCode::word(std::string_view source) const {
    const auto it = impl_->words.find(source);
    return it == impl_->words.end() ? std::string_view{} : it->second;
}

struct HubProgram::Impl {
    // The VM and all its possible aliases of borrowed words die before code.
    std::shared_ptr<const HubCode> code;
    Node root = createNullValue();
    EdictVM vm{root};
    Node handlers;
    size_t sharedWords = 0;
    // A new lexical scope owns event and all local bindings. CTX_POP merges
    // results into the parent stack, then / discards just the scope itself.
    BytecodeBuffer invoke = EdictCompiler().compile("< handler! > /");

    Impl(const std::string& source, const json& seed, std::shared_ptr<const HubCode> image = {})
        : code(std::move(image)) {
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

        if (code) {
            auto entry = code->entry();
            checkExecution(vm.executeBorrowedStaticCode(reinterpret_cast<const uint8_t*>(entry.data()), entry.size()));
        } else {
            execute(EdictCompiler().compile(source));
        }
        if (vm.getStackSize() != 0) throw std::runtime_error("hub: module left data on stack");
        if (field(root, "seed") != input) throw std::runtime_error("hub: module replaced seed");
        handlers = compileWords(field(root, "on"), code.get(), sharedWords);
        if (!handlers) throw std::runtime_error("hub: no event handlers declared");
        addNamedItem(root, "on", handlers);
        if (auto helpers = compileWords(field(root, "word"), code.get(), sharedWords))
            addNamedItem(root, "word", helpers);
    }

    void execute(const BytecodeBuffer& code) {
        checkExecution(vm.execute(code));
    }

    void checkExecution(int state) {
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

HubProgram::HubProgram(std::shared_ptr<const HubCode> code, const json& seed) {
    ScopedPrivatePayloads payloads;
    if (!code) throw std::invalid_argument("hub: missing compiled image");
    impl_ = std::make_unique<Impl>(std::string{}, seed, std::move(code));
}

HubProgram::~HubProgram() = default;
size_t HubProgram::sharedWordCount() const { return impl_ ? impl_->sharedWords : 0; }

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
