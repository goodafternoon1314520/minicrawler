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

    // 手工拼的版本 1 文件：两篇文档 "inverted index" 和 "index inverted"，没有位置信息
    std::string v1_bytes() {
        ByteWriter w;
        w.bytes(header(1));
        w.varint(2);
        w.str("a"); w.str(""); w.varint(2);
        w.str("b"); w.str(""); w.varint(2);
        w.varint(2);
        w.str("index");    w.varint(2); w.varint(0); w.varint(1); w.varint(1); w.varint(1);
        w.str("inverted"); w.varint(2); w.varint(0); w.varint(1); w.varint(1); w.varint(1);
        return seal(w.take());
    }

// 一篇文档、一个词、一个出现记录的版本 2 文件，用来逐项破坏
    struct Craft2 {
        uint64_t doc_len = 1, body_start = 0, tf = 1, npos = 1;
        std::vector<uint64_t> pos_deltas{0};  // 第一个是位置本身，之后是差值
        std::string build() const {
            ByteWriter w;
            w.bytes(header(2));
            w.varint(1);
            w.str("u"); w.str("t"); w.varint(doc_len); w.varint(body_start);
            w.varint(1);
            w.str("a"); w.varint(1);
            w.varint(0); w.varint(tf);
            w.varint(npos);
            for (uint64_t d : pos_deltas) w.varint(d);
            return seal(w.take());
        }
    };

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
        w.bytes(header(4));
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

TEST(IndexIoTest, Version1FilesStillLoadButHaveNoPositions) {
    const std::string bytes = v1_bytes();
    Index idx;
    std::string err;
    ASSERT_TRUE(Index::deserialize(bytes, &idx, &err)) << err;
    EXPECT_FALSE(idx.has_positions());

    EXPECT_EQ(idx.search("inverted index", 10).total, 2u);
    EXPECT_FALSE(idx.search("inverted index", 10).degraded);

    const auto r = idx.search("\"inverted index\"", 10);  // 短语降级成两个词的 AND：两篇都命中
    EXPECT_TRUE(r.degraded);
    EXPECT_EQ(r.total, 2u);

    EXPECT_EQ(idx.serialize(), bytes);  // 原样写回版本 1，不会悄悄变成残缺的版本 2
    EXPECT_THROW(idx.add("c", "", "x"), std::logic_error);
}

TEST(IndexIoTest, NewIndexesAreVersion3AndKeepPhraseAndProximityResults) {
    const Index a = sample();
    const std::string bytes = a.serialize();
    EXPECT_EQ(static_cast<unsigned char>(bytes[4]), 3u);  // 魔数之后的版本号（小端）

    Index b;
    std::string err;
    ASSERT_TRUE(Index::deserialize(bytes, &b, &err)) << err;
    EXPECT_TRUE(b.has_positions());
    for (const char* q : {"\"w1 w2\"", "\"搜索引擎 数据库\"", "\"搜索引擎\"", "w1 w2 w3", "\"w3 w4\" w5", "标题 title3"}) {
        for (auto mode : {mc::QueryMode::kAnd, mc::QueryMode::kOr}) {
            for (bool prox : {true, false}) {
                const auto ra = a.search(q, 8, mode, prox);
                const auto rb = b.search(q, 8, mode, prox);
                EXPECT_EQ(ra.total, rb.total) << q;
                ASSERT_EQ(ra.hits.size(), rb.hits.size()) << q;
                for (size_t i = 0; i < ra.hits.size(); ++i) {
                    EXPECT_EQ(ra.hits[i].doc, rb.hits[i].doc);
                    EXPECT_DOUBLE_EQ(ra.hits[i].score, rb.hits[i].score);
                }
            }
        }
    }
}

TEST(IndexIoTest, PositionalStructureIsValidatedBehindAValidChecksum) {
    std::string err;
    EXPECT_TRUE(loads(Craft2{}.build(), &err)) << err;  // 先确认手工拼的文件本身是合法的

    {
        Craft2 c;  // 标题里的一次出现算 3：位置 0 落在标题区（正文从 130 开始），所以词频必须是 3
        c.body_start = 130;
        c.tf = 3;
        c.doc_len = 3;
        EXPECT_TRUE(loads(c.build(), &err)) << err;
        c.tf = 1;  // 词频和位置对不上
        c.doc_len = 1;
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("does not match"), std::string::npos) << err;
    }
    {
        Craft2 c;
        c.body_start = 5;  // 非零但不可能由 add() 产生
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("body offset"), std::string::npos) << err;
    }
    {
        Craft2 c;
        c.npos = 0;
        c.pos_deltas = {};
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("position count"), std::string::npos) << err;
    }
    {
        Craft2 c;  // 位置数比词频还多
        c.npos = 2;
        c.pos_deltas = {0, 1};
        EXPECT_FALSE(loads(c.build(), &err));
    }
    {
        Craft2 c;  // 位置没有严格递增
        c.tf = c.doc_len = c.npos = 2;
        c.pos_deltas = {5, 0};
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("strictly"), std::string::npos) << err;
    }
    {
        Craft2 c;  // 位置超出 32 位
        c.tf = c.doc_len = c.npos = 2;
        c.pos_deltas = {0xFFFFFFFFull, 1};
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("out of range"), std::string::npos) << err;
    }
    {
        Craft2 c;  // 声称有一百万个位置，文件却只有几十字节：必须立刻拒绝，而不是去分配内存
        c.tf = c.doc_len = c.npos = 1000000;
        c.pos_deltas = {0};
        EXPECT_FALSE(loads(c.build(), &err));
        EXPECT_NE(err.find("position count"), std::string::npos) << err;
    }
}

TEST(IndexIoTest, RandomVersion2BodiesWithAValidChecksumNeverCrash) {
    uint32_t seed = 271828;
    auto rnd = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    const unsigned char interesting[] = {0, 1, 2, 3, 5, 0x7F, 0x80, 0x81, 0xFF};
    for (int iter = 0; iter < 3000; ++iter) {
        ByteWriter w;
        w.bytes(header(2));
        for (uint32_t i = 0, n = rnd() % 200; i < n; ++i) {
            const uint32_t r = rnd();
            const unsigned char byte = (r % 3 == 0) ? static_cast<unsigned char>(r >> 4)
                                                    : interesting[(r >> 4) % sizeof interesting];
            w.bytes(std::string_view(reinterpret_cast<const char*>(&byte), 1));
        }
        Index out;
        std::string err;
        if (Index::deserialize(seal(w.take()), &out, &err)) out.search("a \"b c\"", 5);  // 万一解析成功了，搜索也不能崩
    }
}

TEST(IndexIoTest, SimhashSurvivesTheRoundTripAndShortTextsHaveNone) {
    Index a;
    std::string longtext;
    for (int i = 0; i < 40; ++i) longtext += "word" + std::to_string(i) + " ";  // 远超 128 字节
    a.add("long", "", longtext);
    a.add("short", "", "tiny");
    EXPECT_NE(a.doc(0).simhash, 0u);
    EXPECT_EQ(a.doc(1).simhash, 0u);  // 太短：未知

    Index b;
    std::string err;
    ASSERT_TRUE(Index::deserialize(a.serialize(), &b, &err)) << err;
    EXPECT_TRUE(b.has_simhash());
    EXPECT_EQ(b.doc(0).simhash, a.doc(0).simhash);
    EXPECT_EQ(b.doc(1).simhash, 0u);
}

TEST(IndexIoTest, Version2FilesStillLoadWithoutFingerprintsAndRoundTripAsVersion2) {
    const std::string bytes = Craft2{}.build();  // 手工拼的版本 2 文件
    Index idx;
    std::string err;
    ASSERT_TRUE(Index::deserialize(bytes, &idx, &err)) << err;
    EXPECT_TRUE(idx.has_positions());
    EXPECT_FALSE(idx.has_simhash());
    EXPECT_EQ(idx.doc(0).simhash, 0u);
    EXPECT_EQ(idx.serialize(), bytes);  // 原样写回版本 2，不会悄悄升级
}