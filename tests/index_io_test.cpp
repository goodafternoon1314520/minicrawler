#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "search/bytes.h"
#include "search/index.h"

using mc::ByteWriter;
using mc::Index;

namespace {

    Index sample(int docs = 40) {
        uint32_t seed = 99;
        auto rnd = [&](uint32_t n) {
            seed = seed * 1664525u + 1013904223u;
            return (seed >> 8) % n;
        };
        Index idx;
        for (int d = 0; d < docs; ++d) {
            std::string text;
            for (uint32_t i = 0, n = 5 + rnd(30); i < n; ++i) text += "w" + std::to_string(rnd(25)) + " ";
            if (d % 7 == 0) text += "搜索引擎 数据库";
            idx.add("http://a.com/" + std::to_string(d), d % 3 == 0 ? "标题 title" + std::to_string(d) : "", text);
        }
        return idx;
    }

// 把前面所有字节的校验和重新补到末尾
    std::string seal(const std::string& body) {
        ByteWriter w;
        w.bytes(body);
        w.u64(mc::fnv1a64(body));
        return w.take();
    }

    std::string header(uint32_t version = 1) {
        ByteWriter w;
        w.bytes("MCIX");
        w.u32(version);
        return w.take();
    }

// 手工拼一个"校验和正确但内容可能不合理"的文件：1 篇文档（url "u"，标题 "t"）和 num_terms 个词条
    struct Craft {
        uint64_t doc_len = 1;
        std::string term = "a";
        uint64_t df = 1, delta = 0, tf = 1;
        uint64_t num_docs = 1, num_terms = 1;
        std::string trailing;
        std::string build() const {
            ByteWriter w;
            w.bytes(header());
            w.varint(num_docs);
            for (uint64_t i = 0; i < std::min<uint64_t>(num_docs, 1); ++i) {
                w.str("u");
                w.str("t");
                w.varint(doc_len);
            }
            w.varint(num_terms);
            for (uint64_t i = 0; i < std::min<uint64_t>(num_terms, 1); ++i) {
                w.str(term);
                w.varint(df);
                w.varint(delta);
                w.varint(tf);
            }
            w.bytes(trailing);
            return seal(w.take());
        }
    };

    bool loads(const std::string& bytes, std::string* err = nullptr) {
        Index out;
        std::string e;
        const bool ok = Index::deserialize(bytes, &out, &e);
        if (err) *err = e;
        return ok;
    }

}  // namespace

TEST(IndexIoTest, RoundTripKeepsEverythingAndIsCanonical) {
    const Index a = sample();
    const std::string bytes = a.serialize();
    EXPECT_EQ(bytes, a.serialize());  // 确定性

    Index b;
    std::string err;
    ASSERT_TRUE(Index::deserialize(bytes, &b, &err)) << err;
    EXPECT_EQ(b.num_docs(), a.num_docs());
    EXPECT_EQ(b.num_terms(), a.num_terms());
    EXPECT_EQ(b.total_length(), a.total_length());
    for (uint32_t d = 0; d < a.num_docs(); ++d) {
        EXPECT_EQ(b.doc(d).url, a.doc(d).url);
        EXPECT_EQ(b.doc(d).title, a.doc(d).title);
        EXPECT_EQ(b.doc(d).length, a.doc(d).length);
    }
    EXPECT_EQ(b.serialize(), bytes);  // 读进来再写出去，字节完全相同

    for (const char* q : {"w1", "w1 w2", "w3 w4 w5", "搜索", "搜索引擎", "title3", "nothere"}) {
        for (auto mode : {mc::QueryMode::kAnd, mc::QueryMode::kOr}) {
            const auto ra = a.search(q, 8, mode);
            const auto rb = b.search(q, 8, mode);
            EXPECT_EQ(ra.total, rb.total) << q;
            ASSERT_EQ(ra.hits.size(), rb.hits.size()) << q;
            for (size_t i = 0; i < ra.hits.size(); ++i) {
                EXPECT_EQ(ra.hits[i].doc, rb.hits[i].doc);
                EXPECT_DOUBLE_EQ(ra.hits[i].score, rb.hits[i].score);
            }
        }
    }
}

TEST(IndexIoTest, EmptyIndexRoundTrips) {
    Index a, b;
    std::string err;
    ASSERT_TRUE(Index::deserialize(a.serialize(), &b, &err)) << err;
    EXPECT_EQ(b.num_docs(), 0u);
}

TEST(IndexIoTest, SaveAndLoadThroughAFile) {
    const std::string path = "/tmp/mc_index_test_" + std::to_string(::getpid()) + ".bin";
    const Index a = sample();
    std::string err;
    ASSERT_TRUE(a.save(path, &err)) << err;
    EXPECT_NE(::access((path + ".tmp").c_str(), F_OK), 0);  // 临时文件已经被 rename 掉了

    Index b;
    ASSERT_TRUE(Index::load(path, &b, &err)) << err;
    EXPECT_EQ(b.serialize(), a.serialize());
    std::remove(path.c_str());

    EXPECT_FALSE(Index::load("/tmp/definitely/not/here.bin", &b, &err));
    EXPECT_NE(err.find("cannot open"), std::string::npos);
}

TEST(IndexIoTest, EveryTruncationIsRejected) {
    const std::string bytes = sample(10).serialize();
    for (size_t len = 0; len < bytes.size(); ++len) {
        std::string err;
        EXPECT_FALSE(loads(bytes.substr(0, len), &err)) << "length " << len;
        EXPECT_FALSE(err.empty());
    }
}

TEST(IndexIoTest, EverySingleByteFlipIsRejected) {
    // FNV-1a 的每一步对"当前状态"是一一映射，所以改动任何一个字节，最终的哈希一定不同
    const std::string bytes = sample(10).serialize();
    for (size_t i = 0; i < bytes.size(); ++i) {
        std::string bad = bytes;
        bad[i] = static_cast<char>(bad[i] ^ 0x01);
        EXPECT_FALSE(loads(bad)) << "byte " << i;
    }
}

TEST(IndexIoTest, StructuralValidationBehindAValidChecksum) {
    std::string err;
    EXPECT_TRUE(loads(Craft{}.build(), &err)) << err;  // 先确认手工拼的文件本身是合法的

    {  // 魔数和版本
        std::string b = Craft{}.build();
        b[0] = 'X';
        std::string body = b.substr(0, b.size() - 8);
        EXPECT_FALSE(loads(seal(body), &err));
        EXPECT_NE(err.find("magic"), std::string::npos) << err;
    }
    {
        ByteWriter w;
        w.bytes(header(2));
        w.varint(0);
        w.varint(0);
        EXPECT_FALSE(loads(seal(w.take()), &err));
        EXPECT_NE(err.find("version"), std::string::npos) << err;
    }
    {
        Craft c;
        c.delta = 5;  // 文档号 5，但只有 1 篇文档
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("out of range"), std::string::npos) << err;
    }
    {
        Craft c;
        c.tf = 0;
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("frequency"), std::string::npos) << err;
    }
    {
        Craft c;
        c.doc_len = 7;  // 文档长度和它的词频总和对不上
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("length"), std::string::npos) << err;
    }
    {
        Craft c;
        c.df = 2;  // df 大于文档数
        EXPECT_FALSE(loads(c.build(), &err));
    }
    {
        Craft c;
        c.term.clear();  // 空词
        EXPECT_FALSE(loads(c.build(), &err));
    }
    {
        Craft c;
        c.trailing = "junk";
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("trailing"), std::string::npos) << err;
    }
    {
        Craft c;
        c.num_docs = 1000000000;  // 声称有 10 亿篇文档，文件却只有几十字节：必须立刻拒绝，而不是去分配内存
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("document count"), std::string::npos) << err;
    }
    {
        Craft c;
        c.num_terms = 1000000000;
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("term count"), std::string::npos) << err;
    }
}

TEST(IndexIoTest, RandomBodiesWithAValidChecksumNeverCrash) {
    // 校验和对得上，内容是随机垃圾：解析器必须安全地失败（ASan/UBSan 会抓住越界读写和整数溢出）
    uint32_t seed = 31337;
    auto rnd = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    const unsigned char interesting[] = {0, 1, 2, 3, 5, 0x7F, 0x80, 0x81, 0xFF};
    for (int iter = 0; iter < 3000; ++iter) {
        ByteWriter w;
        w.bytes(header());
        for (uint32_t i = 0, n = rnd() % 200; i < n; ++i) {
            const uint32_t r = rnd();
            const unsigned char byte = (r % 3 == 0) ? static_cast<unsigned char>(r >> 4)
                                                    : interesting[(r >> 4) % sizeof interesting];
            w.bytes(std::string_view(reinterpret_cast<const char*>(&byte), 1));
        }
        Index out;
        std::string err;
        if (Index::deserialize(seal(w.take()), &out, &err)) out.search("a b", 5);  // 万一解析成功了，搜索也不能崩
    }
}