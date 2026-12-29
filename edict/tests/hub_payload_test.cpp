// SPDX-License-Identifier: LGPL-3.0-or-later
#include "../hub_payload.h"

#include <gtest/gtest.h>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>

namespace agentc::edict::hub {
namespace {
static_assert(!std::is_copy_constructible_v<PayloadView>);
static_assert(!std::is_copy_assignable_v<PayloadView>);
constexpr size_t maxSize = std::numeric_limits<size_t>::max();
constexpr int extentSeals = F_SEAL_GROW | F_SEAL_SHRINK;
constexpr int allSeals = extentSeals | F_SEAL_WRITE | F_SEAL_SEAL;

TEST(HubPayloadTest, PublishesMultiPageBinaryPayloadReadOnly) {
    const std::string pattern("a\0\xff" "b", 4);
    const size_t size = pattern.size() * 4097;
    Fd writer(createPayload(size));
    struct stat st{};
    ASSERT_EQ(::fstat(writer.get(), &st), 0);
    EXPECT_EQ(st.st_size, static_cast<off_t>(size));
    EXPECT_EQ(::fcntl(writer.get(), F_GETFD), FD_CLOEXEC);
    EXPECT_EQ(::fcntl(writer.get(), F_GET_SEALS) & allSeals, extentSeals);
    EXPECT_EQ(::ftruncate(writer.get(), size - 1), -1);
    EXPECT_EQ(::ftruncate(writer.get(), size + 1), -1);

    const auto meta = writePayload(writer.get(), pattern, 4097);
    const Json expected = {{"abi", "bytes-v1"}, {"size", size}, {"dev", st.st_dev},
                           {"ino", st.st_ino}, {"digest", "fnv1a64:6aa7edfbf66aee99"}};
    EXPECT_EQ(meta, expected);
    for (auto key : {"size", "dev", "ino"}) EXPECT_TRUE(meta.at(key).is_number_unsigned());
    Fd reader(sealPayload(writer.get(), Json::parse(meta.dump())));
    EXPECT_NE(reader.get(), writer.get());
    EXPECT_EQ(::fcntl(reader.get(), F_GETFD), FD_CLOEXEC);
    EXPECT_EQ(::fcntl(reader.get(), F_GETFL) & O_ACCMODE, O_RDONLY);
    EXPECT_EQ(::fcntl(reader.get(), F_GET_SEALS) & allSeals, allSeals);
    EXPECT_EQ(::pwrite(writer.get(), "x", 1, 0), -1);
    for (int fd : {reader.get(), writer.get()}) {
        void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        EXPECT_EQ(p, MAP_FAILED);
        if (p != MAP_FAILED) ::munmap(p, size);
    }
    const PayloadView view(reader.get(), meta);
    EXPECT_EQ(view.size(), size);
    EXPECT_EQ(view.slice(4092, 8), pattern + pattern);
    EXPECT_EQ(view.slice(size - 4, 4), pattern);
}

TEST(HubPayloadTest, ChecksExtentAndMultiplicationBeforeWriting) {
    EXPECT_THROW(createPayload(0), std::exception);
    EXPECT_THROW(createPayload(kMaxPayloadBytes + 1), std::exception);
    Fd writer(createPayload(4));
    EXPECT_THROW(writePayload(writer.get(), "", 1), std::exception);
    EXPECT_THROW(writePayload(writer.get(), "a", 0), std::exception);
    EXPECT_THROW(writePayload(writer.get(), "ab", 1), std::exception);
    EXPECT_THROW(writePayload(writer.get(), "ab", 3), std::exception);
    EXPECT_THROW(writePayload(writer.get(), "ab", maxSize / 2 + 3), std::exception);
    Fd raw(::memfd_create("raw", MFD_ALLOW_SEALING | MFD_CLOEXEC));
    ASSERT_EQ(::ftruncate(raw.get(), 4), 0);
    EXPECT_THROW(writePayload(raw.get(), "abcd", 1), std::exception);
}

TEST(HubPayloadTest, SliceBoundsAndOverflowAtMaximumPayloadSize) {
    Fd writer(createPayload(kMaxPayloadBytes));
    const std::string block(kMaxSliceBytes, 'z');
    const auto meta = writePayload(writer.get(), block, kMaxPayloadBytes / block.size());
    Fd reader(sealPayload(writer.get(), meta));
    const PayloadView view(reader.get(), meta);
    EXPECT_EQ(view.slice(view.size() - block.size(), block.size()), block);
    EXPECT_EQ(view.slice(view.size(), 0), "");
    EXPECT_THROW(view.slice(0, kMaxSliceBytes + 1), std::exception);
    EXPECT_THROW(view.slice(view.size(), 1), std::exception);
    EXPECT_THROW(view.slice(view.size() + 1, 0), std::exception);
    EXPECT_THROW(view.slice(maxSize, 2), std::exception);
    EXPECT_THROW(view.slice(1, maxSize), std::exception);
}

TEST(HubPayloadTest, RejectsInvalidSchemaAndMismatchedExtentOrIdentity) {
    Fd writer(createPayload(3));
    const auto meta = writePayload(writer.get(), "abc", 1);
    Fd other(createPayload(3));
    const auto sameBytes = writePayload(other.get(), "abc", 1);
    Fd reader(sealPayload(other.get(), sameBytes));
    EXPECT_THROW(sealPayload(writer.get(), sameBytes), std::exception);
    EXPECT_THROW(PayloadView(reader.get(), meta), std::exception);

    const auto reject = [&](const Json& changes) {
        SCOPED_TRACE(changes.dump());
        auto a = meta, b = sameBytes;
        a.merge_patch(changes);
        b.merge_patch(changes);
        EXPECT_THROW(sealPayload(writer.get(), a), std::exception);
        EXPECT_THROW(PayloadView(reader.get(), b), std::exception);
    };
    reject({{"abi", "bytes-v2"}});
    reject({{"extra", 0}});
    reject({{"digest", nullptr}});
    reject({{"digest", 1}});
    reject({{"digest", "fnv1a64:ABCDEF0123456789"}});
    reject({{"size", 3.0}});
    reject({{"size", 3}});
    reject({{"size", 2u}});
    reject({{"size", maxSize}});
    reject({{"dev", "1"}});
    reject({{"dev", meta.at("dev").get<uint64_t>() + 1}});
    reject({{"ino", -1}});
    EXPECT_EQ(::fcntl(writer.get(), F_GET_SEALS) & allSeals, extentSeals);
}

TEST(HubPayloadTest, VerifiesActualBytesAfterSealingAndOnView) {
    Fd writer(createPayload(3));
    const auto meta = writePayload(writer.get(), "abc", 1);
    ASSERT_EQ(::pwrite(writer.get(), "x", 1, 2), 1);
    EXPECT_THROW(sealPayload(writer.get(), meta), std::exception);
    EXPECT_EQ(::fcntl(writer.get(), F_GET_SEALS) & allSeals, allSeals);
    Fd reader(::open(("/proc/self/fd/" + std::to_string(writer.get())).c_str(), O_RDONLY | O_CLOEXEC));
    ASSERT_GE(reader.get(), 0);
    EXPECT_THROW(PayloadView(reader.get(), meta), std::exception);
}

TEST(HubPayloadTest, RejectsUnsealedReaderLiveWritableMappingAndWriterAlias) {
    Fd writer(createPayload(3));
    const auto meta = writePayload(writer.get(), "abc", 1);
    Fd early(::open(("/proc/self/fd/" + std::to_string(writer.get())).c_str(), O_RDONLY | O_CLOEXEC));
    ASSERT_GE(early.get(), 0);
    EXPECT_THROW(PayloadView(early.get(), meta), std::exception);
    void* p = ::mmap(nullptr, 3, PROT_READ | PROT_WRITE, MAP_SHARED, writer.get(), 0);
    ASSERT_NE(p, MAP_FAILED);
    EXPECT_THROW(sealPayload(writer.get(), meta), std::exception);
    ASSERT_EQ(::munmap(p, 3), 0);
    Fd reader(sealPayload(writer.get(), meta));
    EXPECT_THROW(PayloadView(writer.get(), meta), std::exception);
    EXPECT_EQ(PayloadView(reader.get(), meta).slice(0, 3), "abc");
}

TEST(HubPayloadTest, RetainsOldViewAfterClosingAndReplacingDescriptors) {
    Fd writer(createPayload(3));
    const auto meta = writePayload(writer.get(), "old", 1);
    Fd reader(sealPayload(writer.get(), meta));
    const PayloadView old(reader.get(), meta);
    reader.reset();
    writer.reset();
    writer.reset(createPayload(3));
    const auto next = writePayload(writer.get(), "new", 1);
    reader.reset(sealPayload(writer.get(), next));
    const PayloadView current(reader.get(), next);
    reader.reset();
    writer.reset();
    EXPECT_EQ(old.slice(0, 3), "old");
    EXPECT_EQ(current.slice(0, 3), "new");
}
} // namespace
} // namespace agentc::edict::hub
