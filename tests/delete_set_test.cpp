#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "search/bytes.h"
#include "search/delete_set.h"

using mc::ByteWriter;
using mc::DeleteSet;

namespace {

// 手工拼一个校验和正确的删除文件，用来单独破坏某一项
    std::string craft(uint64_t capacity, uint64_t count, const std::vector<uint64_t>& deltas,
                      const std::string& trailing = "") {
        ByteWriter w;
        w.bytes(std::string_view("MCDL", 4));
        w.u32(1);
        w.varint(capacity);
        w.varint(count);
        for (uint64_t d : deltas) w.varint(d);
        w.bytes(trailing);
        const std::string body = w.take();
        ByteWriter out;
        out.bytes(body);
        out.u64(mc::fnv1a64(body));
        return out.take();
    }

    bool loads(const std::string& bytes, size_t capacity, std::string* err = nullptr) {
        DeleteSet out;
        std::string e;
        const bool ok = DeleteSet::deserialize(bytes, capacity, &out, &e);
        if (err) *err = e;
        return ok;
    }

}  // namespace

TEST(DeleteSetTest, SetTestCountAndBounds) {
    DeleteSet d(130);
    EXPECT_EQ(d.capacity(), 130u);
    EXPECT_EQ(d.count(), 0u);
    EXPECT_TRUE(d.set(0));
    EXPECT_TRUE(d.set(64));
    EXPECT_TRUE(d.set(129));
    EXPECT_FALSE(d.set(64));   // 已经标记过
    EXPECT_FALSE(d.set(130));  // 越界
    EXPECT_EQ(d.count(), 3u);
    EXPECT_TRUE(d.test(129));
    EXPECT_FALSE(d.test(1));
    EXPECT_FALSE(d.test(130));
    EXPECT_FALSE(d.test(0xFFFFFFFFu));

    std::vector<uint32_t> ids;
    d.for_each([&](uint32_t id) { ids.push_back(id); });
    EXPECT_EQ(ids, (std::vector<uint32_t>{0, 64, 129}));

    DeleteSet empty;
    EXPECT_EQ(empty.capacity(), 0u);
    EXPECT_FALSE(empty.set(0));
}

TEST(DeleteSetTest, RoundTripIsCanonical) {
    DeleteSet a(1000);
    for (uint32_t i : {3u, 4u, 500u, 999u}) a.set(i);
    const std::string bytes = a.serialize();
    EXPECT_EQ(bytes, a.serialize());

    DeleteSet b;
    std::string err;
    ASSERT_TRUE(DeleteSet::deserialize(bytes, 1000, &b, &err)) << err;
    EXPECT_EQ(b.count(), 4u);
    EXPECT_TRUE(b.test(500));
    EXPECT_EQ(b.serialize(), bytes);

    DeleteSet none(7), back;
    ASSERT_TRUE(DeleteSet::deserialize(none.serialize(), 7, &back, &err)) << err;
    EXPECT_EQ(back.count(), 0u);
}

TEST(DeleteSetTest, EveryTruncationAndByteFlipIsRejected) {
    DeleteSet a(300);
    for (uint32_t i : {1u, 70u, 299u}) a.set(i);
    const std::string bytes = a.serialize();
    for (size_t len = 0; len < bytes.size(); ++len) EXPECT_FALSE(loads(bytes.substr(0, len), 300)) << len;
    for (size_t i = 0; i < bytes.size(); ++i) {
        std::string bad = bytes;
        bad[i] = static_cast<char>(bad[i] ^ 0x01);
        EXPECT_FALSE(loads(bad, 300)) << i;
    }
}

TEST(DeleteSetTest, StructuralValidationBehindAValidChecksum) {
    std::string err;
    EXPECT_TRUE(loads(craft(10, 2, {3, 4}), 10, &err)) << err;  // 先确认手工拼的文件本身合法（删除 3 和 7）

    EXPECT_FALSE(loads(craft(10, 2, {3, 4}), 11, &err));  // 段的文档数对不上
    EXPECT_NE(err.find("document count"), std::string::npos) << err;
    EXPECT_FALSE(loads(craft(10, 2, {5, 0}), 10, &err));  // 没有严格递增
    EXPECT_NE(err.find("increasing"), std::string::npos) << err;
    EXPECT_FALSE(loads(craft(10, 1, {10}), 10, &err));  // 文档号越界
    EXPECT_NE(err.find("out of range"), std::string::npos) << err;
    EXPECT_FALSE(loads(craft(10, 1000000, {}), 10, &err));  // 声称有一百万个，文件里什么都没有：立刻拒绝
    EXPECT_NE(err.find("delete count"), std::string::npos) << err;
    EXPECT_FALSE(loads(craft(2, 3, {0, 1, 1}), 2, &err));  // 数量比容量还多
    EXPECT_FALSE(loads(craft(10, 1, {1}, "junk"), 10, &err));
    EXPECT_NE(err.find("trailing"), std::string::npos) << err;
}