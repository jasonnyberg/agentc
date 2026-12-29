// SPDX-License-Identifier: LGPL-3.0-or-later
#include "hub_payload.h"

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace agentc::edict::hub {
namespace {
constexpr int extentSeals = F_SEAL_GROW | F_SEAL_SHRINK;
constexpr int finalSeals = F_SEAL_WRITE | F_SEAL_SEAL;

[[noreturn]] void fail(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

struct stat inspect(int fd, int requiredSeals) {
    // Check the extent seals before fstat: a concurrent truncate must not
    // invalidate the size between validation and access to the mapping.
    const int seals = ::fcntl(fd, F_GET_SEALS);
    if (seals < 0) fail("get payload seals");
    if ((seals & requiredSeals) != requiredSeals)
        throw std::runtime_error("missing payload seals");
    struct stat st{};
    if (::fstat(fd, &st) < 0) fail("stat payload");
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 || uint64_t(st.st_size) > kMaxPayloadBytes)
        throw std::runtime_error("invalid payload extent");
    return st;
}

size_t validate(int fd, const Json& meta, int requiredSeals) {
    if (!meta.is_object() || meta.size() != 5 || !meta.contains("abi") || meta.at("abi") != "bytes-v1" ||
        !meta.contains("digest") || !meta.at("digest").is_string())
        throw std::runtime_error("invalid payload metadata");
    for (auto key : {"size", "dev", "ino"}) {
        if (!meta.contains(key) || !meta.at(key).is_number_unsigned())
            throw std::runtime_error("invalid payload metadata integer");
    }
    const auto& digest = meta.at("digest").get_ref<const std::string&>();
    if (digest.size() != 24 || digest.compare(0, 8, "fnv1a64:") != 0 ||
        digest.find_first_not_of("0123456789abcdef", 8) != std::string::npos)
        throw std::runtime_error("invalid payload digest format");

    const auto st = inspect(fd, requiredSeals);
    if (meta.at("size").get<uint64_t>() != uint64_t(st.st_size) ||
        meta.at("dev").get<uint64_t>() != st.st_dev || meta.at("ino").get<uint64_t>() != st.st_ino)
        throw std::runtime_error("payload extent or identity mismatch");
    return static_cast<size_t>(st.st_size);
}

std::string digest(std::string_view bytes) {
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    char result[25];
    std::snprintf(result, sizeof(result), "fnv1a64:%016" PRIx64, hash);
    return result;
}

struct Unmap {
    size_t size;
    void operator()(char* p) const { ::munmap(p, size); }
};
using Mapping = std::unique_ptr<char, Unmap>;

Mapping mapPayload(int fd, size_t size, int protection) {
    void* p = ::mmap(nullptr, size, protection, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) fail("map payload");
    return Mapping(static_cast<char*>(p), Unmap{size});
}

Mapping verifiedMapping(int fd, size_t size, const Json& meta) {
    auto mapping = mapPayload(fd, size, PROT_READ);
    if (digest({mapping.get(), size}) != meta.at("digest"))
        throw std::runtime_error("payload digest mismatch");
    return mapping;
}
} // namespace

int createPayload(size_t size) {
    if (!size || size > kMaxPayloadBytes) throw std::runtime_error("invalid payload size");
    const int fd = ::memfd_create("hub-payload", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    if (fd < 0) fail("create payload");
    if (::ftruncate(fd, static_cast<off_t>(size)) < 0 || ::fcntl(fd, F_ADD_SEALS, extentSeals) < 0) {
        Fd cleanup(fd);
        fail("fix payload extent");
    }
    return fd;
}

Json writePayload(int fd, std::string_view data, size_t repeat) {
    if (data.empty() || !repeat || repeat > kMaxPayloadBytes / data.size())
        throw std::runtime_error("invalid repeated payload size");
    const size_t size = data.size() * repeat;
    const auto st = inspect(fd, extentSeals);
    if (size != uint64_t(st.st_size)) throw std::runtime_error("payload write extent mismatch");
    auto mapping = mapPayload(fd, size, PROT_READ | PROT_WRITE);
    for (size_t offset = 0; offset < size; offset += data.size())
        std::memcpy(mapping.get() + offset, data.data(), data.size());
    const auto hash = digest({mapping.get(), size});
    mapping.reset();
    return {{"abi", "bytes-v1"}, {"size", uint64_t(size)}, {"dev", uint64_t(st.st_dev)},
            {"ino", uint64_t(st.st_ino)}, {"digest", hash}};
}

int sealPayload(int fd, const Json& metadata) {
    const auto size = validate(fd, metadata, extentSeals);
    if (::fcntl(fd, F_ADD_SEALS, finalSeals) < 0) fail("seal payload");
    verifiedMapping(fd, size, metadata);
    const auto path = "/proc/self/fd/" + std::to_string(fd);
    const int reader = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (reader < 0) fail("reopen payload read-only");
    return reader;
}

PayloadView::PayloadView(int fd, const Json& metadata) {
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0) fail("get payload access mode");
    if ((flags & O_ACCMODE) != O_RDONLY) throw std::runtime_error("payload descriptor is not read-only");
    size_ = validate(fd, metadata, extentSeals | finalSeals);
    mapping_ = verifiedMapping(fd, size_, metadata).release();
}

PayloadView::~PayloadView() { ::munmap(mapping_, size_); }

std::string PayloadView::slice(size_t offset, size_t length) const {
    if (length > kMaxSliceBytes || offset > size_ || length > size_ - offset)
        throw std::out_of_range("invalid payload slice");
    return {mapping_ + offset, length};
}
} // namespace agentc::edict::hub
