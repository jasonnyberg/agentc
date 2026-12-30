// Root1 owns all identities, routes and native resources. Only lifecycle events
// reach the root Edict VM; service traffic stays in the native event pump.
#include "hub_runtime.h"
#include "hub_directory.h"
#include "hub_payload.h"
#include "hub_program.h"
#include "hub_publication.h"
#include "hub_resources.h"
#include "hub_readers.h"
#include "hub_transport.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <limits.h>
#include <map>
#include <poll.h>
#include <set>
#include <signal.h>
#include <string_view>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

namespace agentc::edict::hub {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Broker = root1::Root1ResourceBroker;

// Trace is diagnostic, not a control channel. Never propagate O_NONBLOCK to
// a shell's shared stdout description. A slow reader may lose whole lines.
class Trace {
    Fd output;
    bool socket = false;
    bool timing = false;
    uint64_t checkpoints = 0;
public:
    Trace() {
        struct stat st{};
        if (fstat(STDOUT_FILENO, &st) != 0) return;
        socket = S_ISSOCK(st.st_mode);
        if (S_ISREG(st.st_mode) || socket)
            output.reset(fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3));
        else
            output.reset(open("/proc/self/fd/1", O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY));
        const auto* setting = std::getenv("AGENTC_HUB_TIMING");
        timing = setting && std::string_view(setting) == "1";
    }
    void noteCheckpoint() { ++checkpoints; }
    void operator()(Json event, root1::CoordinationSlab* destination = nullptr, uint64_t participant = 0) {
        if (output.get() < 0) return;
        if (timing) {
            event["monotonic_ns"] = std::chrono::duration_cast<std::chrono::nanoseconds>(
                Clock::now().time_since_epoch()).count();
            event["checkpoints"] = checkpoints;
            // The receiver may already have consumed this descriptor.
            if (destination) {
                if (auto* slot = destination->findParticipantSlot(participant))
                    event["queued"] = slot->mailbox.approximateSize();
            }
        }
        const auto line = event.dump() + "\n";
        if (line.size() > PIPE_BUF) return;
        const auto n = socket ? send(output.get(), line.data(), line.size(), MSG_DONTWAIT | MSG_NOSIGNAL)
                              : write(output.get(), line.data(), line.size());
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n != static_cast<ssize_t>(line.size())) output.reset();
    }
};

std::string readSource(int directory, const std::string& file) {
    Fd fd(openat(directory, file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    struct stat st{};
    if (fd.get() < 0 || fstat(fd.get(), &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 49152)
        throw std::runtime_error("invalid hub script: " + file);
    std::string text(st.st_size, '\0');
    size_t offset = 0;
    while (offset < text.size()) {
        const auto n = read(fd.get(), text.data() + offset, text.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("short hub script: " + file);
        offset += n;
    }
    return text;
}

enum class Phase { Hello, Loading, Ready, Running };
struct CodeImage {
    Fd file;
    Json metadata;

    explicit CodeImage(const std::string& source) {
        const auto bytes = compileHubCode(source);
        Fd staging(createPayload(bytes.size()));
        metadata = writePayload(staging.get(), bytes, 1);
        file.reset(sealPayload(staging.get(), metadata));
    }
};

struct Service {
    const std::string id;
    const CodeImage& code;
    const Json input;
    Broker& broker;
    Fd control, file, pidFd;
    std::unique_ptr<root1::CoordinationSlab> slab;
    uint64_t incarnation = 0, participant = 0, sequence = 0, request = 0;
    pid_t pid = -1;
    Phase phase = Phase::Hello;
    Clock::time_point deadline;
    unsigned restarts = 0;

    Service(const std::string& name, const CodeImage& image, Json seed, Broker& owner)
        : id(name), code(image), input(std::move(seed)), broker(owner) {}

    // A possibly live writer must never share backing with its replacement.
    // Reap only our own unreaped PID, then detach BEFORE destroying the mapping.
    int reap(bool force) {
        int status = 0;
        if (pid > 0) {
            if (force) kill(pid, SIGKILL);
            pid_t result;
            do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
            pid = -1;
            if (result < 0) status = -1;
        }
        if (participant) broker.detachRemoteParticipant(participant);
        participant = 0;
        pidFd.reset();
        control.reset();
        file.reset();
        slab.reset();
        return status;
    }
    ~Service() {
        // Normal retirement propagates failures. During stack unwinding a
        // successor's failed wake must not prevent reaping the other children.
        try { reap(true); } catch (const std::exception&) {}
    }
};

struct Request {
    Service* sender;
    uint64_t responder;
    Clock::time_point deadline;
};

class Supervisor {
public:
    Supervisor(const std::string& directory, HubProgram& root, int scripts)
        : path(directory), store(path), policy(root), epoll(epoll_create1(EPOLL_CLOEXEC)) {
        if (epoll.get() < 0) throw std::runtime_error("hub epoll creation failed");
        auto topology = root.topology();
        const auto& definitions = topology.at("services");
        if (!definitions.is_array() || definitions.empty() || definitions.size() > 64)
            throw std::runtime_error("expected 1 to 64 services");
        for (const auto& def : definitions) {
            auto id = def.at("id").get<std::string>();
            auto entry = def.at("entry").get<std::string>();
            if (!HubDirectory::validId(id) || id.size() > 48 || !HubDirectory::validId(entry) || services.count(id))
                throw std::runtime_error("invalid or duplicate service definition");
            auto image = images.find(entry);
            if (image == images.end()) image = images.try_emplace(entry, readSource(scripts, entry)).first;
            services.try_emplace(id, id, image->second, def.value("input", Json::object()), broker);
        }
        const auto routes = topology.value("routes", Json::array());
        if (!routes.is_array() || routes.size() > 1024) throw std::runtime_error("invalid hub routes");
        for (const auto& route : routes) {
            auto from = route.at("from").get<std::string>();
            auto to = route.at("to").get<std::string>();
            auto op = route.at("op").get<std::string>();
            const auto reply = route.value("reply", Json(false));
            const auto publication = route.value("publication", Json(false));
            const auto replace = route.value("replace", Json(false));
            const auto key = std::make_tuple(from, to, op);
            if (!services.count(from) || !services.count(to) || !HubDirectory::validId(op) ||
                !reply.is_boolean() || !publication.is_boolean() || !replace.is_boolean() ||
                (replace == true && publication != true))
                throw std::runtime_error("invalid hub route");
            if (publication == true) {
                if (reply == true || publicationGrants.count(key))
                    throw std::runtime_error("invalid or duplicate publication route");
                publicationGrants.emplace(key, replace == true ? publications.leaseStream() : 0);
            } else if (!grants.emplace(key, reply.get<bool>()).second)
                throw std::runtime_error("invalid or duplicate hub route");
        }
        const auto resources = topology.value("resources", Json::array());
        std::set<std::string> ids;
        for (const auto& [id, service] : services) ids.insert(id);
        leases.configure(resources, ids);
        state = {{"services", definitions}, {"routes", routes}, {"resources", resources}};
        if (topology.contains("readers")) {
            readers.configure(topology.at("readers"), ids);
            state["readers"] = topology.at("readers");
        }
        if (topology.contains("reader_candidates")) {
            if (!topology.contains("request_id")) throw std::runtime_error("reader candidates require a topology request ID");
            readers.configure(topology.at("reader_candidates"), ids, false);
            state["reader_candidates"] = topology.at("reader_candidates");
        }
        readers.checkpoint = [this] { checkpoint("running"); };
        readers.report = [this](const Json& event) { report(event); };
        if (topology.contains("request_id")) {
            // The receipt covers durable declarations only. Starting live
            // services always requires a new epoch, even on a retry.
            const auto ack = store.installTopology(topology.at("request_id"), state);
            state["definition_epoch"] = ack.at("epoch");
            state["request_id"] = ack.at("request_id");
            readers.restoreMembership();
            report(ack);
        } else {
            for (const auto& def : definitions) store.define(def.at("id"), def);
        }
        checkpoint("starting");
    }

    int run() {
        try {
            for (auto& [id, service] : services) launch(service);
            while (!stopping) pump();
            readers.closeAll();
            stopChildren();
            checkpoint("stopped");
            return 0;
        } catch (...) {
            readers.closeAll();
            for (auto& [id, service] : services) if (service.pid > 0) retire(service, true);
            readers.restoreMembership(); // discard any uncommitted policy change
            checkpoint("failed");
            throw;
        }
    }
private:
    const std::string path;
    HubDirectory store;
    HubProgram& policy;
    Trace report;
    Broker broker;
    HubPublications publications{broker, store};
    // Declared before services: state words must outlive every detach.
    HubResources leases{broker, store.epoch()};
    Fd epoll;
    HubReaders readers{store, broker, publications};
    Json state;
    // One sealed code image per entry, including replacements. Images outlive
    // services borrowing them; no seed or live bindings enter the image.
    std::map<std::string, const CodeImage> images;
    std::map<std::string, Service> services;
    std::map<std::tuple<std::string, std::string, std::string>, bool> grants;
    // Zero requests a fresh one-shot layer; nonzero layers belong to one route.
    std::map<std::tuple<std::string, std::string, std::string>, uint32_t> publicationGrants;
    std::map<uint64_t, Request> outstanding;
    uint64_t nextIncarnation = 0, nextCorrelation = store.publicationFloor();
    bool stopping = false;

    Channel channel(const Service& s) const { return {s.control.get(), store.epoch(), s.incarnation}; }
    void snapshot(const char* status) {
        if (state.contains("readers") || state.contains("reader_candidates")) state["readers"] = readers.definitions();
        state["publications"] = publications.catalog();
        state["owners"] = leases.owners();
        state["live"] = Json::object();
        readers.appendLive(state["live"]);
        state["status"] = status;
        for (const auto& [id, s] : services) {
            if (s.pid > 0 && s.phase == Phase::Running)
                state["live"][id] = {{"incarnation", s.incarnation}, {"participant", s.participant},
                                     {"generation", s.slab->findParticipantSlot(s.participant)->generation.load()}};
        }
    }

    void checkpoint(const char* status) {
        snapshot(status);
        store.commit(state);
        report.noteCheckpoint();
    }

    void launch(Service& s) {
        s.incarnation = ++nextIncarnation;
        s.sequence = s.request = 0;
        s.phase = Phase::Hello;
        s.file.reset(store.createInbox(s.incarnation));
        s.slab = root1::CoordinationSlab::createFromFd(s.file.get(), true);
        s.slab->header().epoch.store(store.epoch());
        s.participant = broker.registerRemoteParticipant(*s.slab);
        leases.bind(s.id, s.participant);
        s.pid = spawnService(s.control);
#ifdef SYS_pidfd_open
        s.pidFd.reset(static_cast<int>(syscall(SYS_pidfd_open, s.pid, 0)));
#endif
        s.deadline = Clock::now() + std::chrono::milliseconds(kStartupMs);
        epoll_event event{};
        event.events = EPOLLIN | EPOLLRDHUP;
        event.data.u64 = s.incarnation;
        if (epoll_ctl(epoll.get(), EPOLL_CTL_ADD, s.control.get(), &event) != 0)
            throw std::runtime_error("hub epoll registration failed");
    }

    void bootstrap(Service& s) {
        if (s.phase == Phase::Hello) {
            const auto hello = Channel{s.control.get(), 0, 0}.receive();
            if (hello.at("kind") != "hello") throw std::runtime_error("expected hello");
            const auto* slot = s.slab->findParticipantSlot(s.participant);
            channel(s).send({{"kind", "welcome"}, {"directory", path}, {"id", s.id}, {"input", s.input},
                             {"participant", s.participant}, {"generation", slot->generation.load()}},
                            {s.file.get(), broker.participantEventFd(s.participant)});
            channel(s).send({{"kind", "code"}, {"metadata", s.code.metadata}}, {s.code.file.get()});
            s.phase = Phase::Loading;
            return;
        }
        if (s.phase != Phase::Loading) throw std::runtime_error("expected loading service");
        const auto ready = channel(s).receive();
        if (ready.at("kind") != "ready" || !ready.at("shared_words").is_number_unsigned())
            throw std::runtime_error("expected ready");
        s.phase = Phase::Ready;
        report({{"kind", "ready"}, {"id", s.id}, {"pid", s.pid}, {"incarnation", s.incarnation},
                {"code_dev", s.code.metadata.at("dev")}, {"code_ino", s.code.metadata.at("ino")},
                {"shared_words", ready.at("shared_words")}});
        for (auto& [id, peer] : services)
            if (peer.phase != Phase::Ready && peer.phase != Phase::Running) return;
        auto action = policy.turn({{"kind", "ready"}, {"from", s.id}});
        if (action.at("action") != "start") throw std::runtime_error("root did not authorize start");
        std::vector<Service*> starting;
        for (auto& [id, peer] : services) {
            if (peer.phase == Phase::Ready) {
                peer.phase = Phase::Running;
                starting.push_back(&peer);
            }
        }
        checkpoint("running");
        for (auto* peer : starting) channel(*peer).send({{"kind", "start"}});
        if (readers.start(epoll.get())) report({{"kind", "listening"}, {"epoch", store.epoch()}});
    }

    void error(Service& s, const std::string& reason, uint64_t correlation, bool reservation = false,
               const std::string& target = {}) {
        Json trace = {{"kind", "error"}, {"id", s.id}, {"payload", reason}, {"correlation", correlation}};
        Json event = {{"kind", "error"}, {"payload", reason}, {"correlation", std::to_string(correlation)}};
        if (reservation) event["reservation"] = correlation;
        if (!target.empty()) {
            trace["target"] = target;
            event["target"] = target;
        }
        report(trace);
        channel(s).send(event);
    }

    uint64_t allocateCorrelation() {
        if (nextCorrelation == UINT64_MAX) throw std::overflow_error("hub correlation space exhausted");
        return ++nextCorrelation;
    }

    void route(Service& from, const Json& body, uint64_t correlation, bool reply) {
        Service* to = nullptr;
        std::string op;
        bool expectReply = false;
        if (reply) {
            auto it = outstanding.find(correlation);
            if (it == outstanding.end() || it->second.responder != from.incarnation || it->second.deadline <= Clock::now())
                return error(from, "stale_reply", correlation);
            to = it->second.sender;
        } else {
            op = body.at("op").get<std::string>();
            const auto target = body.at("to").get<std::string>();
            correlation = allocateCorrelation();
            const auto grant = grants.find({from.id, target, op});
            if (grant == grants.end()) return error(from, "denied", correlation);
            to = &services.at(target);
            expectReply = grant->second;
            if (expectReply && outstanding.size() >= 1024) return error(from, "would_block", correlation);
        }
        if (to->phase != Phase::Running) return error(from, "unavailable", correlation);
        root1::MailboxDescriptor d;
        d.sequence = to->sequence + 1;
        d.correlationId = correlation;
        if (!encodeMessage(d, from.participant, from.id, op, body.value("payload", ""), reply))
            return error(from, "needs_publication", correlation);
        if (!broker.sendMailboxDescriptor(to->participant, d)) return error(from, "would_block", correlation);
        ++to->sequence;
        if (expectReply) outstanding.emplace(correlation, Request{&from, to->incarnation, Clock::now() + 5s});
        if (reply) outstanding.erase(correlation);
        report({{"kind", "route"}, {"from", from.id}, {"to", to->id}, {"correlation", correlation},
                {"sequence", d.sequence}, {"incarnation", to->incarnation}}, to->slab.get(), to->participant);
    }

    void reserve(Service& s, const Json& frame) {
        const auto op = frame.at("op").get<std::string>();
        const auto request = frame.at("request").get<uint64_t>();
        std::vector<HubPublications::RecipientSpec> recipients;
        uint32_t stream = 0;
        if (frame.contains("targets")) {
            if (!frame.at("targets").is_array() || frame.at("targets").size() < 2 ||
                frame.contains("to") || frame.contains("reader_incarnation"))
                return error(s, "invalid_targets", request, true);
            std::set<std::string> unique;
            for (const auto& value : frame.at("targets")) {
                if (!value.is_string()) return error(s, "invalid_targets", request, true);
                const auto target = value.get<std::string>();
                if (!unique.insert(target).second) return error(s, "invalid_targets", request, true);
                const auto grant = publicationGrants.find({s.id, target, op});
                if (grant == publicationGrants.end()) return error(s, "denied", request, true);
                if (grant->second != 0) return error(s, "fanout_replace_unsupported", request, true);
                const auto service = services.find(target);
                if (service == services.end() || service->second.phase != Phase::Running)
                    return error(s, "unavailable", request, true);
                recipients.push_back({service->second.incarnation, target});
            }
        } else {
            const auto target = frame.at("to").get<std::string>();
            const auto grant = publicationGrants.find({s.id, target, op});
            uint64_t recipient;
            if (frame.contains("reader_incarnation")) {
                recipient = readers.destination(s.id, target, op, frame.at("reader_incarnation"));
                if (!recipient) return error(s, "peer_lost", request, true);
            } else {
                if (grant == publicationGrants.end()) return error(s, "denied", request, true);
                const auto service = services.find(target);
                if (service == services.end() || service->second.phase != Phase::Running)
                    return error(s, "unavailable", request, true);
                recipient = service->second.incarnation;
                stream = grant->second;
            }
            recipients.push_back({recipient, target});
        }
        root1::MailboxDescriptor d;
        d.correlationId = allocateCorrelation();
        if (!encodeMessage(d, s.participant, s.id, op, "", false)) return error(s, "operation_too_long", request, true);
        const auto* item = publications.reserve(s.incarnation, recipients, frame.at("size").get<size_t>(), d, stream);
        if (!item) return error(s, "would_block", request, true);
        channel(s).send({{"kind", "stage"}, {"request", request}, {"layer", item->notification.payloadHandle.layerId},
                         {"publication", item->version}}, {item->backing.get()});
    }

    void publicationFrame(Service& s, const Json& frame) {
        const auto& kind = frame.at("kind");
        if (kind == "reserve") return reserve(s, frame);
        const auto layer = frame.at("layer").get<uint32_t>();
        const auto version = frame.at("publication").get<uint64_t>();
        if (kind == "publish") {
            auto* item = publications.publish(s.incarnation, layer, version, frame.at("metadata"));
            if (!item) return error(s, "peer_lost", version);
            checkpoint("running"); // visibility must precede notification
            const auto metadata = item->metadata;
            const auto size = item->size;
            std::vector<std::pair<uint64_t, std::string>> targets;
            for (const auto& [recipient, grant] : item->recipients)
                targets.emplace_back(recipient, grant.target);
            for (const auto& [recipient, targetName] : targets) {
                const auto target = services.find(targetName);
                bool sent = false;
                if (target != services.end() && target->second.phase == Phase::Running &&
                    target->second.incarnation == recipient) {
                    auto descriptor = publications.notification(recipient, layer, version);
                    descriptor.sequence = target->second.sequence + 1;
                    sent = broker.sendMailboxDescriptor(target->second.participant, descriptor);
                    if (sent) ++target->second.sequence;
                } else if (target == services.end() && targets.size() == 1) {
                    sent = readers.deliver(*item);
                }
                if (!sent) {
                    publications.abandon(recipient, layer, version);
                    error(s, target == services.end() ? "peer_lost" : "would_block", version, false, targetName);
                }
            }
            report({{"kind", "published"}, {"pid", s.pid}, {"layer", layer}, {"version", version},
                    {"dev", metadata.at("dev")}, {"ino", metadata.at("ino")}, {"size", size}});
        } else if (kind == "acquire") {
            const auto* item = publications.acquire(s.incarnation, layer, version, frame.at("generation"));
            if (!item) return error(s, "stale_publication", version);
            checkpoint("running");
            channel(s).send({{"kind", "view"}, {"layer", layer}, {"publication", version},
                             {"metadata", item->metadata}, {"origin", item->origin}}, {item->backing.get()});
        } else if (kind == "mapped") {
            const auto& item = publications.pinned(s.incarnation, layer, version);
            if (frame.at("dev") != item.metadata.at("dev") || frame.at("ino") != item.metadata.at("ino") ||
                frame.at("size") != item.size) throw std::runtime_error("reader mapped different backing");
            report({{"kind", "mapped"}, {"pid", s.pid}, {"layer", layer}, {"version", version},
                    {"dev", frame.at("dev")}, {"ino", frame.at("ino")}, {"size", frame.at("size")}});
        } else if (kind == "release") {
            publications.pinned(s.incarnation, layer, version);
            publications.release(s.incarnation, layer, version);
            report({{"kind", "released"}, {"pid", s.pid}, {"layer", layer}, {"version", version}});
            channel(s).send({{"kind", "released"}, {"view", std::to_string(version)}});
        } else throw std::runtime_error("unknown publication command");
    }

    void resourceResponse(Service& s, Json response) {
        if (response.is_null()) {
            checkpoint("running"); // ownership changed; the ring carries the only grant
            return;
        }
        if (response.at("kind") == "error") return error(s, response.at("payload"), s.request);
        if (response.at("kind") == "resource_released") checkpoint("running");
        channel(s).send(response);
        response["id"] = s.id;
        response["incarnation"] = s.incarnation;
        report(response);
    }

    void expireResources() {
        const auto now = Clock::now();
        if (leases.deadline() > now) return;
        for (const auto& event : leases.expire(now)) report(event);
        checkpoint("running");
    }

    void dispatch(Service& s) {
        if (s.phase != Phase::Running) return bootstrap(s);
        const auto frame = channel(s).receive();
        if (frame.at("request") != ++s.request)
            throw std::runtime_error("invalid service action sequence");
        if (frame.at("kind") == "claim_grant") {
            if (!frame.at("slot").is_number_unsigned() || !frame.at("token").is_number_unsigned())
                throw std::runtime_error("invalid grant claim");
            return resourceResponse(s, leases.claim(s.participant, frame.at("slot"), frame.at("token")));
        }
        if (frame.at("kind") != "action") return publicationFrame(s, frame);
        const auto& body = frame.at("body");
        const auto name = body.at("action").get<std::string>();
        if (body.contains("from") || body.contains("correlation") || body.contains("incarnation"))
            throw std::runtime_error("service attempted to supply broker identity");
        if (name == "send" || name == "reply") {
            route(s, body, frame.at("correlation").get<uint64_t>(), name == "reply");
        } else if (name == "resource_acquire" || name == "resource_release" || name == "resource_renew") {
            resourceResponse(s, leases.action(s.participant, body));
        } else if (name == "complete") {
            Json event = {{"kind", "complete"}, {"from", s.id}, {"payload", body.value("payload", "")}};
            report(event);
            auto decision = policy.turn(event);
            if (decision.at("action") == "reader_add" || decision.at("action") == "reader_remove") {
                // Only the root's returned decision is authoritative. Neither
                // a worker completion payload nor a client frame is a command.
                const auto receipt = store.changeReader(decision, [&] {
                    readers.setEnabled(decision.at("id"), decision.at("action") == "reader_add");
                    snapshot("running");
                    return state;
                });
                report(receipt);
                decision = policy.turn(receipt);
            }
            if (decision.at("action") == "stop") stopping = true;
            else if (decision.at("action") != "none") throw std::runtime_error("invalid root completion decision");
        } else if (name == "fail") {
            throw std::runtime_error(s.id + ": " + body.value("payload", "service failed"));
        } else throw std::runtime_error("unsupported service action: " + name);
    }

    int retire(Service& s, bool force) {
        const auto pid = s.pid;
        const auto participant = s.participant;
        epoll_ctl(epoll.get(), EPOLL_CTL_DEL, s.control.get(), nullptr);
        const int status = s.reap(force);
        leases.detached(participant);
        readers.producerDetached(s.id);
        const auto pins = publications.detach(s.incarnation);
        report({{"kind", "reaped"}, {"id", s.id}, {"pid", pid}, {"status", status}, {"pins_reclaimed", pins}});
        return status;
    }

    void disconnected(Service& s) {
        const bool running = s.phase == Phase::Running;
        retire(s, true);
        if (!running) throw std::runtime_error(s.id + ": startup failed");
        checkpoint("recovering");
        for (auto it = outstanding.begin(); it != outstanding.end();) {
            if (it->second.sender == &s) it = outstanding.erase(it);
            else if (it->second.responder == s.incarnation) {
                error(*it->second.sender, "peer_lost", it->first);
                it = outstanding.erase(it);
            } else ++it;
        }
        const auto decision = policy.turn({{"kind", "exit"}, {"from", s.id}});
        if (decision.at("action") != "restart" || ++s.restarts > 3)
            throw std::runtime_error(s.id + ": service exited");
        launch(s);
    }

    void pump() {
        expireResources();
        const auto now = Clock::now();
        // Expire a stalled independent reader before testing its later offer
        // deadline. Use the same instant even if the supervisor is descheduled.
        if (readers.expire(now)) checkpoint("running");
        auto deadline = publications.deadline();
        if (deadline <= now) {
            // Supersedable offers can age out like a replacement. A delayed
            // reader gets stale_publication; writable stages still fail closed.
            if (publications.expireStreamOffers(now)) checkpoint("running");
            deadline = publications.deadline();
            if (deadline <= now) throw std::runtime_error("hub publication transfer timed out");
        }
        for (auto& [id, s] : services) {
            if (s.phase == Phase::Hello || s.phase == Phase::Loading) {
                if (s.deadline <= Clock::now()) throw std::runtime_error(id + ": startup timeout");
                deadline = std::min(deadline, s.deadline);
            }
        }
        for (auto it = outstanding.begin(); it != outstanding.end();) {
            if (it->second.deadline <= Clock::now()) {
                error(*it->second.sender, "timeout", it->first);
                it = outstanding.erase(it);
            } else {
                deadline = std::min(deadline, it->second.deadline);
                ++it;
            }
        }
        deadline = std::min(deadline, leases.deadline());
        deadline = std::min(deadline, readers.deadline());
        const int timeout = deadline == Clock::time_point::max() ? -1 :
            std::max(0, static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count()));
        epoll_event events[16];
        int n = epoll_wait(epoll.get(), events, 16, timeout);
        if (n < 0 && errno != EINTR) throw std::runtime_error("hub epoll wait failed");
        for (int i = 0; i < n && !stopping; ++i) {
            // A ready socket never extends a lease past the root's deadline.
            expireResources();
            if (events[i].data.u64 & HubReaders::tag) {
                readers.handle(events[i].data.u64, events[i].events, nextIncarnation,
                    [&](const std::string& id, const Json& event) {
                        const auto& producer = services.at(id);
                        if (producer.phase != Phase::Running) return false;
                        try { channel(producer).send(event); }
                        catch (const std::system_error&) { return false; }
                        return true;
                    });
                continue;
            }
            for (auto& [id, s] : services) {
                if (events[i].data.u64 != s.incarnation) continue;
                if (events[i].events & (EPOLLHUP | EPOLLERR | EPOLLRDHUP)) disconnected(s);
                else dispatch(s);
                break;
            }
        }
    }

    void stopChildren() {
        checkpoint("stopping");
        for (auto& [id, s] : services) {
            if (s.phase == Phase::Running) channel(s).send({{"kind", "stop"}});
            else retire(s, true); // no STOP frame before WELCOME/READY/START
        }
        const auto deadline = Clock::now() + 2s;
        for (auto& [id, s] : services) {
            if (s.pid <= 0) continue;
            for (;;) {
                const auto ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
                pollfd fd{s.control.get(), POLLIN, 0};
                if (ms <= 0 || poll(&fd, 1, ms) <= 0) throw std::runtime_error(id + ": stop timeout");
                const auto frame = channel(s).receive();
                if (frame.at("kind") == "stopped") break;
                // Cancel queued work during drain, but never swallow a failure.
                if (frame.at("request") != ++s.request)
                    throw std::runtime_error(id + ": unexpected shutdown frame");
                const auto& kind = frame.at("kind");
                if (kind == "reserve" || kind == "publish" || kind == "acquire" || kind == "release" ||
                    kind == "mapped" || kind == "claim_grant") continue;
                if (kind != "action") throw std::runtime_error(id + ": invalid shutdown command");
                const auto& body = frame.at("body");
                const auto& action = body.at("action");
                if (action != "send" && action != "reply" && action != "complete" &&
                    action != "resource_acquire" && action != "resource_release" && action != "resource_renew")
                    throw std::runtime_error(id + ": " + body.value("payload", "failed during shutdown"));
            }
            if (s.pidFd.get() >= 0) {
                pollfd exited{s.pidFd.get(), POLLIN, 0};
                const auto ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
                if (ms <= 0 || poll(&exited, 1, ms) <= 0) throw std::runtime_error(id + ": exit timeout");
            }
            if (retire(s, false) != 0) throw std::runtime_error(id + ": unclean stop");
        }
    }
};
} // namespace

int runHub(const std::string& directory, const std::string& rootFile) {
    // SIG_IGN survives exec. Keep our children waitable (and their PIDs reserved)
    // until the supervisor explicitly reaps them, even under such a launcher.
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR || signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        throw std::system_error(errno, std::generic_category(), "hub signal setup");
    const auto rootPath = std::filesystem::absolute(rootFile);
    Fd scripts(open(rootPath.parent_path().c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC));
    HubProgram root(readSource(scripts.get(), rootPath.filename().string()), Json::object());
    Supervisor supervisor(directory, root, scripts.get());
    return supervisor.run();
}
} // namespace agentc::edict::hub
