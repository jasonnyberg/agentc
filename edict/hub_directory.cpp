// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hub_directory.h"
#include "hub_json.h"

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace agentc::edict::hub {
namespace {
using nlohmann::json;
constexpr int safeOpen = O_CLOEXEC | O_NOFOLLOW;
constexpr auto catalogName = "catalog.json";
constexpr size_t maxCatalogBytes = 16 * 1024 * 1024;
constexpr size_t maxReceipts = 1024;

[[noreturn]] void fail(const std::string& operation) {
    throw std::system_error(errno, std::generic_category(), "hub: " + operation);
}

struct Fd {
    int fd;
    explicit Fd(int value) : fd(value) {}
    ~Fd() { if (fd >= 0) ::close(fd); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd(other.release()) {}
    int release() { return std::exchange(fd, -1); }
};

void syncFd(int fd) {
    if (::fsync(fd) != 0) fail("fsync");
}

void checkPrivate(int fd, const std::string& name, bool directory, bool snapshot = false) {
    struct stat st{};
    if (::fstat(fd, &st) != 0) fail("stat " + name);
    const bool valid = directory ? S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700
                                 : S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0600 &&
                                   (st.st_nlink == 1 || (snapshot && st.st_nlink == 0));
    if (!valid || st.st_uid != ::geteuid()) {
        throw std::runtime_error("hub: unsafe owner, mode or type: " + name);
    }
}

Fd directoryAt(int parent, const std::string& name, bool create = false) {
    if (create && ::mkdirat(parent, name.c_str(), 0700) != 0 && errno != EEXIST) {
        fail("mkdir " + name);
    }
    Fd dir(::openat(parent, name.c_str(), O_DIRECTORY | O_RDONLY | safeOpen));
    if (dir.fd < 0) fail("open directory " + name);
    checkPrivate(dir.fd, name, true);
    return dir;
}

// O_NOFOLLOW applies only to the final component of an openat call. Pin
// ancestors one at a time; only the hub itself and its children must be 0700.
Fd openRoot(const std::string& path, bool create) {
    if (path.empty() || path.find('\0') != std::string::npos) {
        throw std::invalid_argument("hub: invalid directory path");
    }
    const std::filesystem::path root(path);
    Fd parent(::open(root.is_absolute() ? "/" : ".", O_PATH | O_DIRECTORY | safeOpen));
    if (parent.fd < 0) fail("open path base");
    std::string leaf;
    for (const auto& part : root.relative_path()) {
        if (part.empty() || part == ".") continue;
        if (part == "..") throw std::invalid_argument("hub: path traversal");
        if (!leaf.empty()) {
            Fd next(::openat(parent.fd, leaf.c_str(), O_PATH | O_DIRECTORY | safeOpen));
            if (next.fd < 0) fail("open parent " + leaf);
            std::swap(parent.fd, next.fd);
        }
        leaf = part.string();
    }
    return directoryAt(parent.fd, leaf.empty() ? "." : leaf, create);
}

Fd privateFile(int parent, const std::string& name, int flags) {
    Fd file(::openat(parent, name.c_str(), flags | safeOpen, 0600));
    if (file.fd < 0) fail("open " + name);
    checkPrivate(file.fd, name, false);
    return file;
}

Fd exclusiveLock(int parent, const std::string& name, bool create) {
    auto file = privateFile(parent, name, O_RDWR | O_NONBLOCK | (create ? O_CREAT : 0));
    if (::flock(file.fd, LOCK_EX | LOCK_NB) != 0) fail("lock " + name);
    return file;
}

std::string readBounded(int fd) {
    std::string bytes;
    char chunk[8192];
    for (;;) {
        auto count = ::read(fd, chunk, sizeof(chunk));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) fail("read catalog");
        if (count == 0) break;
        if (bytes.size() + count > maxCatalogBytes) throw std::runtime_error("hub: oversized catalog");
        bytes.append(chunk, count);
    }
    return bytes;
}

json readCatalog(int root, bool snapshot = false) {
    Fd file(::openat(root, catalogName, O_RDONLY | O_NONBLOCK | safeOpen));
    if (file.fd < 0) {
        if (errno == ENOENT) return nullptr;
        fail("open catalog");
    }
    // A worker may have opened a valid immutable snapshot just before rename.
    checkPrivate(file.fd, catalogName, false, snapshot);
    auto doc = parseHubObject(readBounded(file.fd));
    if (!doc.contains("version") ||
        !doc.at("version").is_number_unsigned() || (doc.at("version") != 1 && doc.at("version") != 2) ||
        !doc.contains("epoch") || !doc.at("epoch").is_number_unsigned() || doc.at("epoch") == 0 ||
        !doc.contains("revision") || !doc.at("revision").is_number_unsigned() || doc.at("revision") == 0 ||
        (doc.contains("publication_floor") && !doc.at("publication_floor").is_number_unsigned()) ||
        !doc.contains("state")) {
        throw std::runtime_error("hub: malformed or unsupported catalog");
    }
    std::set<uint64_t> revisions;
    if (doc.contains("topology_receipts")) {
        const auto& receipts = doc.at("topology_receipts");
        if (!receipts.is_object() || receipts.size() > maxReceipts)
            throw std::runtime_error("hub: invalid topology receipts");
        // Each epoch consumes a revision before an installation can commit.
        // No two installations can own the same epoch or catalog revision.
        std::set<uint64_t> installed;
        for (const auto& [id, record] : receipts.items()) {
            if (!HubDirectory::validId(id) || record.size() != 2 || !record.contains("epoch") ||
                !record.at("epoch").is_number_unsigned() || !record.at("epoch").get<uint64_t>() ||
                record.at("epoch") > doc.at("epoch") || !record.contains("revision") ||
                !record.at("revision").is_number_unsigned() || record.at("revision") <= record.at("epoch") ||
                record.at("revision") > doc.at("revision") ||
                !revisions.insert(record.at("revision").get<uint64_t>()).second ||
                !installed.insert(record.at("epoch").get<uint64_t>()).second)
                throw std::runtime_error("hub: invalid topology receipt");
        }
    }
    // Older supervisors must reject, not silently discard, a withdrawal.
    if (doc.at("version") == 1) {
        if (doc.contains("reader_changes") || doc.contains("reader_change_count"))
            throw std::runtime_error("hub: unexpected reader changes");
        return doc;
    }
    const auto& changes = doc.at("reader_changes");
    if (!changes.is_array() || changes.empty() || changes.size() > maxReceipts ||
        !doc.at("reader_change_count").is_number_unsigned() || doc.at("reader_change_count") != changes.size())
        throw std::runtime_error("hub: invalid reader history");
    std::set<std::pair<std::string, std::string>> requests;
    uint64_t lastEpoch = 0, lastRevision = 0;
    for (const auto& change : changes) {
        const auto topology = change.at("topology").get<std::string>();
        const auto& origin = doc.at("topology_receipts").at(topology);
        const auto request = change.at("request_id").get<std::string>();
        const auto& epoch = change.at("epoch");
        const auto& revision = change.at("revision");
        if (change.size() != 7 || change.at("kind") != "reader_committed" ||
            (change.at("operation") != "reader_add" && change.at("operation") != "reader_remove") ||
            !HubDirectory::validId(change.at("id")) || !HubDirectory::validId(request) ||
            !requests.emplace(topology, request).second || !epoch.is_number_unsigned() ||
            epoch < origin.at("epoch") || epoch < lastEpoch || epoch > doc.at("epoch") ||
            !revision.is_number_unsigned() || revision <= origin.at("revision") || revision <= epoch ||
            revision <= lastRevision || revision > doc.at("revision") || !revisions.insert(revision.get<uint64_t>()).second)
            throw std::runtime_error("hub: invalid reader receipt");
        lastEpoch = epoch;
        lastRevision = revision;
    }
    return doc;
}

void writeSynced(int fd, const std::string& bytes) {
    size_t offset = 0;
    while (offset < bytes.size()) {
        auto n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("write");
        if (!n) throw std::runtime_error("hub: short write");
        offset += n;
    }
    syncFd(fd);
}

void writeCatalog(int root, uint64_t epoch, uint64_t& revision, uint64_t publicationFloor,
                  const json& receipts, const json& changes, const json& state) {
    if (revision == UINT64_MAX) throw std::overflow_error("hub: revision exhausted");
    json doc = {{"version", changes.empty() ? 1 : 2}, {"epoch", epoch}, {"revision", revision + 1},
                {"publication_floor", publicationFloor}, {"topology_receipts", receipts}, {"state", state}};
    if (!changes.empty()) {
        doc["reader_changes"] = changes;
        doc["reader_change_count"] = changes.size();
    }
    const auto bytes = doc.dump();
    if (bytes.size() > maxCatalogBytes) throw std::runtime_error("hub: oversized catalog");

    // Never reopen or truncate a temporary left behind by a crashed owner.
    const auto prefix = ".catalog.tmp." + std::to_string(::getpid()) + ".";
    for (unsigned i = 0; ; ++i) {
        const auto temp = prefix + std::to_string(i);
        Fd file(::openat(root, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | safeOpen, 0600));
        if (file.fd < 0 && errno == EEXIST) continue;
        if (file.fd < 0) fail("create temporary catalog");
        try {
            checkPrivate(file.fd, temp, false);
            writeSynced(file.fd, bytes);
            if (::renameat(root, temp.c_str(), root, catalogName) != 0) fail("publish catalog");
        } catch (...) {
            ::unlinkat(root, temp.c_str(), 0);
            throw;
        }
        ++revision; // rename is visible even if the durability barrier fails
        syncFd(root);
        return;
    }
}

std::string changeName(const json& change) {
    return "reader-" + std::to_string(change.at("revision").get<uint64_t>()) + ".json";
}

void verifyChange(int coordination, const json& change) {
    auto dir = directoryAt(coordination, std::to_string(change.at("epoch").get<uint64_t>()));
    auto record = privateFile(dir.fd, changeName(change), O_RDONLY | O_NONBLOCK);
    if (readBounded(record.fd) != change.dump()) throw std::runtime_error("hub: changed reader record");
}

constexpr auto controlName = "control.sock";

sockaddr_un controlAddress(int root) {
    // Anchor even long directory paths to the verified directory descriptor.
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const auto path = "/proc/self/fd/" + std::to_string(root) + "/" + controlName;
    if (path.size() >= sizeof(addr.sun_path)) throw std::runtime_error("hub: control path too long");
    path.copy(addr.sun_path, path.size());
    return addr;
}

Fd controlSocket() {
    Fd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (fd.fd < 0) fail("create control socket");
    return fd;
}

uint64_t socketInode(int root) {
    struct stat st{};
    if (::fstatat(root, controlName, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return 0;
        fail("inspect control socket");
    }
    if (!S_ISSOCK(st.st_mode) || st.st_uid != ::geteuid() || st.st_nlink != 1)
        throw std::runtime_error("hub: unsafe control socket");
    return st.st_ino;
}

Fd application(int root, const std::string& id, bool create) {
    if (!HubDirectory::validId(id)) throw std::invalid_argument("hub: invalid application id");
    auto apps = directoryAt(root, "applications");
    auto app = directoryAt(apps.fd, id, create);
    directoryAt(app.fd, "state", create);
    if (create) syncFd(apps.fd);
    return app;
}
} // namespace

HubDirectory::HubDirectory(const std::string& path) {
    auto root = openRoot(path, true);
    auto owner = exclusiveLock(root.fd, "owner.lock", true);
    const auto prior = readCatalog(root.fd);
    if (!prior.is_null()) {
        const auto previous = prior.at("epoch").get<uint64_t>();
        if (previous == UINT64_MAX) throw std::overflow_error("hub: epoch exhausted");
        epoch_ = previous + 1;
        revision_ = prior.at("revision").get<uint64_t>();
        publicationFloor_ = prior.value("publication_floor", uint64_t{0});
        receipts_ = prior.value("topology_receipts", json::object());
        changes_ = prior.value("reader_changes", json::array());
    }
    directoryAt(root.fd, "applications", true);
    auto coordination = directoryAt(root.fd, "coordination", true);
    // Only committed records count. An interrupted prepare can leave an
    // unreferenced file in an earlier epoch, which is never adopted.
    for (const auto& change : changes_) verifyChange(coordination.fd, change);
    const auto epochName = std::to_string(epoch_);
    struct stat st{};
    if (::fstatat(coordination.fd, epochName.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        throw std::runtime_error("hub: stale catalog would reuse an existing epoch");
    }
    if (errno != ENOENT) fail("check epoch");
    // Prior live bindings are not evidence of liveness. Reserve this epoch
    // durably before creating any artifacts named after it.
    writeCatalog(root.fd, epoch_, revision_, publicationFloor_, receipts_, changes_, json::object());
    if (::mkdirat(coordination.fd, epochName.c_str(), 0700) != 0) fail("create fresh epoch");
    syncFd(coordination.fd);
    root_ = root.release();
    owner_ = owner.release();
}

HubDirectory::~HubDirectory() {
    struct stat st{};
    if (socketInode_ && ::fstatat(root_, controlName, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISSOCK(st.st_mode) && st.st_ino == socketInode_) ::unlinkat(root_, controlName, 0);
    ::close(owner_);
    ::close(root_);
}

int HubDirectory::listenControl() {
    if (socketInode_) throw std::logic_error("hub: already listening");
    const auto address = controlAddress(root_);
    const auto* addr = reinterpret_cast<const sockaddr*>(&address);
    if (const auto stale = socketInode(root_)) {
        // The owner lock is held. Never unlink another live endpoint, a
        // symlink, or an entry replaced during the liveness check.
        auto probe = controlSocket();
        if (::connect(probe.fd, addr, sizeof(address)) == 0 || errno != ECONNREFUSED || socketInode(root_) != stale)
            throw std::runtime_error("hub: control socket in use");
        if (::unlinkat(root_, controlName, 0) != 0) fail("remove stale control socket");
    }
    auto fd = controlSocket();
    if (::bind(fd.fd, addr, sizeof(address)) != 0) fail("bind control socket");
    socketInode_ = socketInode(root_);
    if (!socketInode_ || ::fchmodat(root_, controlName, 0600, AT_SYMLINK_NOFOLLOW)) fail("protect control socket");
    if (socketInode(root_) != socketInode_) throw std::runtime_error("hub: control socket changed");
    if (::listen(fd.fd, 16)) fail("listen control socket");
    return fd.release();
}

int HubDirectory::connectControl(const std::string& path, uint64_t& epoch) {
    auto root = openRoot(path, false);
    auto lock = privateFile(root.fd, "owner.lock", O_RDONLY | O_NONBLOCK);
    if (::flock(lock.fd, LOCK_SH | LOCK_NB) == 0 || errno != EWOULDBLOCK)
        throw std::runtime_error("hub: no active owner");
    if (!socketInode(root.fd)) throw std::runtime_error("hub: independent admission disabled");
    const auto address = controlAddress(root.fd);
    auto fd = controlSocket();
    if (::connect(fd.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address))) fail("connect control socket");
    ucred peer{};
    socklen_t len = sizeof(peer);
    if (::getsockopt(fd.fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) || len != sizeof(peer) ||
        peer.uid != ::geteuid() || peer.pid <= 0)
        throw std::runtime_error("hub: invalid supervisor identity");
    epoch = readCatalog(root.fd, true).at("epoch").get<uint64_t>();
    return fd.release();
}

void HubDirectory::commit(const json& state) {
    std::lock_guard<std::mutex> guard(commitMutex_);
    privateFile(root_, catalogName, O_RDONLY | O_NONBLOCK);
    writeCatalog(root_, epoch_, revision_, publicationFloor_, receipts_, changes_, state);
}

json HubDirectory::checkedCatalog() const {
    const auto current = readCatalog(root_);
    if (current.at("epoch") != epoch_ || current.at("revision") != revision_ ||
        current.at("topology_receipts") != receipts_ || current.value("reader_changes", json::array()) != changes_)
        throw std::runtime_error("hub: stale catalog revision");
    return current;
}

json HubDirectory::installTopology(const std::string& requestId, const json& topology) {
    std::lock_guard<std::mutex> guard(commitMutex_);
    if (!validId(requestId)) throw std::invalid_argument("hub: invalid topology request ID");
    const auto current = checkedCatalog();
    const auto& definitions = topology.at("services");
    const auto existing = receipts_.find(requestId);
    if (existing == receipts_.end() && revision_ == UINT64_MAX)
        throw std::overflow_error("hub: revision exhausted");
    // Bind the original acknowledgment to the immutable request, not just
    // to a mutable revision number in the current catalog.
    const auto receipt = existing != receipts_.end() ? *existing :
                         json{{"epoch", epoch_}, {"revision", revision_ + 1}};
    const auto bytes = json{{"request_id", requestId}, {"receipt", receipt}, {"topology", topology}}.dump();
    if (!definitions.is_array() || definitions.empty() || bytes.size() > maxCatalogBytes)
        throw std::invalid_argument("hub: invalid topology request");
    auto coordination = directoryAt(root_, "coordination");
    if (existing != receipts_.end()) {
        // Only the committed index selects a record. Never adopt an orphan
        // by scanning the directory, or replay the old live bindings.
        const auto epoch = std::to_string(receipt.at("epoch").get<uint64_t>());
        auto dir = directoryAt(coordination.fd, epoch);
        auto request = privateFile(dir.fd, "topology.json", O_RDONLY | O_NONBLOCK);
        if (readBounded(request.fd) != bytes) throw std::runtime_error("hub: topology request ID conflict");
        for (const auto& def : definitions) {
            auto app = application(root_, def.at("id"), false);
            auto records = directoryAt(app.fd, "definitions");
            auto file = privateFile(records.fd, epoch + ".json", O_RDONLY | O_NONBLOCK);
            if (readBounded(file.fd) != def.dump()) throw std::runtime_error("hub: changed service definition");
        }
        syncFd(root_);
    } else {
        if (receipts_.size() >= maxReceipts) throw std::runtime_error("hub: topology receipt limit reached");
        if (!current.at("state").empty()) throw std::runtime_error("hub: topology install after startup");
        auto dir = directoryAt(coordination.fd, std::to_string(epoch_));
        for (const auto& def : definitions) define(def.at("id"), def);
        auto request = privateFile(dir.fd, "topology.json", O_CREAT | O_EXCL | O_WRONLY);
        writeSynced(request.fd, bytes);
        syncFd(dir.fd);
        const auto before = revision_;
        receipts_[requestId] = receipt;
        try {
            writeCatalog(root_, epoch_, revision_, publicationFloor_, receipts_, changes_, current.at("state"));
        } catch (...) {
            // Never roll back a visible rename, even if the final fsync failed.
            if (revision_ == before) receipts_.erase(requestId);
            throw;
        }
    }
    installation_ = requestId;
    auto ack = receipt;
    ack["request_id"] = requestId;
    ack["kind"] = "topology_committed";
    return ack;
}

json HubDirectory::readerChanges() const {
    std::lock_guard<std::mutex> guard(commitMutex_);
    auto result = json::array();
    for (const auto& change : changes_)
        if (change.at("topology") == installation_) result.push_back(change);
    return result;
}

json HubDirectory::changeReader(const json& action, const std::function<json()>& prepare) {
    std::lock_guard<std::mutex> guard(commitMutex_);
    const auto& operation = action.at("action");
    const auto id = action.at("id").get<std::string>();
    const auto request = action.at("request_id").get<std::string>();
    if (installation_.empty() || action.size() != 3 || !validId(id) || !validId(request) ||
        (operation != "reader_add" && operation != "reader_remove"))
        throw std::invalid_argument("hub: invalid reader change");
    checkedCatalog();
    auto coordination = directoryAt(root_, "coordination");
    for (const auto& change : changes_) {
        if (change.at("topology") != installation_ || change.at("request_id") != request) continue;
        if (change.at("operation") != operation || change.at("id") != id)
            throw std::runtime_error("hub: reader request ID conflict");
        verifyChange(coordination.fd, change);
        syncFd(root_);
        return change; // even if a later change reversed this operation
    }
    if (changes_.size() >= maxReceipts || revision_ == UINT64_MAX)
        throw std::runtime_error("hub: reader history exhausted");
    const json change = {{"kind", "reader_committed"}, {"topology", installation_}, {"operation", operation},
                         {"id", id}, {"request_id", request}, {"epoch", epoch_}, {"revision", revision_ + 1}};
    const auto state = prepare();
    auto dir = directoryAt(coordination.fd, std::to_string(epoch_));
    auto record = privateFile(dir.fd, changeName(change), O_CREAT | O_EXCL | O_WRONLY);
    writeSynced(record.fd, change.dump());
    syncFd(dir.fd);
    const auto before = revision_;
    changes_.push_back(change);
    try {
        writeCatalog(root_, epoch_, revision_, publicationFloor_, receipts_, changes_, state);
    } catch (...) {
        if (revision_ == before) changes_.erase(changes_.end() - 1);
        throw;
    }
    return change;
}

bool HubDirectory::validId(const std::string& id) {
    constexpr std::string_view allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
    return !id.empty() && id.size() <= 64 && id.find_first_of("_.-") != 0 &&
           id.find_first_not_of(allowed) == std::string::npos;
}

void HubDirectory::define(const std::string& id, const json& definition) {
    auto app = application(root_, id, true);
    privateFile(app.fd, "state.lock", O_RDWR | O_NONBLOCK | O_CREAT);
    auto definitions = directoryAt(app.fd, "definitions", true);
    auto bytes = definition.dump();
    auto file = privateFile(definitions.fd, std::to_string(epoch_) + ".json", O_CREAT | O_EXCL | O_WRONLY);
    writeSynced(file.fd, bytes);
    syncFd(definitions.fd);
    syncFd(app.fd);
}

int HubDirectory::createInbox(uint64_t incarnation) {
    auto coordination = directoryAt(root_, "coordination");
    auto epochDir = directoryAt(coordination.fd, std::to_string(epoch_));
    auto inbox = privateFile(epochDir.fd, std::to_string(incarnation) + ".slab", O_CREAT | O_EXCL | O_RDWR);
    syncFd(epochDir.fd);
    return inbox.release();
}

std::string HubDirectory::writePublicationManifest(uint32_t layer, uint64_t version, const std::string& bytes) {
    std::lock_guard<std::mutex> guard(commitMutex_);
    const auto epoch = std::to_string(epoch_);
    const auto name = std::to_string(layer) + "-" + std::to_string(version) + ".json";
    auto publications = directoryAt(root_, "publications", true);
    auto dir = directoryAt(publications.fd, epoch, true);
    auto file = privateFile(dir.fd, name, O_CREAT | O_EXCL | O_WRONLY);
    writeSynced(file.fd, bytes);
    syncFd(dir.fd);
    syncFd(publications.fd);
    // Versions share the hub's correlation space. Independent producers can
    // finish out of order, so a late commit must never lower the restart floor.
    publicationFloor_ = std::max(publicationFloor_, version);
    return "/proc/self/fd/" + std::to_string(root_) + "/publications/" + epoch + "/" + name;
}

int HubDirectory::lockState(const std::string& path, const std::string& id, uint64_t expectedEpoch) {
    auto root = openRoot(path, false);
    auto app = application(root.fd, id, false);
    auto writer = exclusiveLock(app.fd, "state.lock", false);
    // A delayed WELCOME can still match its old slab after the hub has
    // restarted. Check the committed epoch under the app lock before load.
    if (expectedEpoch && readCatalog(root.fd, true).at("epoch") != expectedEpoch)
        throw std::runtime_error("hub: stale writer epoch");
    return writer.release();
}

} // namespace agentc::edict::hub
