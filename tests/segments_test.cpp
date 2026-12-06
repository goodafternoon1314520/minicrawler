#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "search/bytes.h"
#include "search/delete_set.h"
#include "search/index.h"
#include "search/segments.h"
#include "search_compare.h"

using mc::DeleteSet;
using mc::Index;
using mc::IndexSnapshot;
using mc::QueryMode;

namespace {

    struct Doc {
        std::string url, title, text;
    };

    std::vector<Doc> random_docs(uint32_t seed, int n) {
        auto rnd = [&seed](uint32_t m) {
            seed = seed * 1664525u + 1013904223u;
            return (seed >> 8) % m;
        };
        const char* cjk[] = {"搜索引擎", "数据库", "东京都", "京都"};
        std::vector<Doc> docs;
        for (int d = 0; d < n; ++d) {
            Doc doc;
            doc.url = "u" + std::to_string(d);
            if (d % 3 == 0) doc.title = "w" + std::to_string(rnd(12)) + " w" + std::to_string(rnd(12));
            for (uint32_t i = 0, len = 4 + rnd(26); i < len; ++i) {
                if (rnd(10) == 0) doc.text += std::string(cjk[rnd(4)]) + " ";
                else doc.text += "w" + std::to_string(rnd(12)) + " ";
            }
            docs.push_back(std::move(doc));
        }
        return docs;
    }

    std::shared_ptr<const Index> build(const std::vector<Doc>& docs, size_t from, size_t to) {
        auto idx = std::make_shared<Index>();
        for (size_t i = from; i < to; ++i) idx->add(docs[i].url, docs[i].title, docs[i].text);
        return idx;
    }

    struct Layout {
        std::shared_ptr<const IndexSnapshot> snap;
        Index mono;  // 从"活着的文档"按快照里的顺序重新建的一份整体索引
    };

// cuts：段的边界。kill_one_in：平均每多少篇删一篇（0 = 不删），用确定性的伪随机挑
    Layout make_layout(const std::vector<Doc>& docs, const std::vector<size_t>& cuts, uint32_t kill_seed,
                       uint32_t kill_one_in) {
        std::vector<IndexSnapshot::Segment> segs;
        std::vector<size_t> live;
        uint32_t seed = kill_seed;
        for (size_t s = 0; s + 1 < cuts.size(); ++s) {
            IndexSnapshot::Segment seg;
            seg.id = s + 1;
            seg.index = build(docs, cuts[s], cuts[s + 1]);
            auto dead = std::make_shared<DeleteSet>(seg.index->num_docs());
            for (size_t local = 0; local < seg.index->num_docs(); ++local) {
                seed = seed * 1664525u + 1013904223u;
                if (kill_one_in != 0 && (seed >> 8) % kill_one_in == 0) dead->set(static_cast<uint32_t>(local));
                else live.push_back(cuts[s] + local);
            }
            if (dead->count() > 0) seg.dead = dead;
            segs.push_back(std::move(seg));
        }
        Layout out;
        std::string err;
        out.snap = IndexSnapshot::build(std::move(segs), 1, &err);
        EXPECT_TRUE(out.snap) << err;
        for (size_t i : live) out.mono.add(docs[i].url, docs[i].title, docs[i].text);
        return out;
    }

    Index v1_index() {  // 手工拼的版本 1 索引（没有位置信息）
        mc::ByteWriter w;
        w.bytes(std::string_view("MCIX", 4));
        w.u32(1);
        w.varint(1);
        w.str("a");
        w.str("");
        w.varint(1);
        w.varint(1);
        w.str("x");
        w.varint(1);
        w.varint(0);
        w.varint(1);
        const std::string body = w.take();
        mc::ByteWriter all;
        all.bytes(body);
        all.u64(mc::fnv1a64(body));
        Index idx;
        std::string err;
        EXPECT_TRUE(Index::deserialize(all.take(), &idx, &err)) << err;
        return idx;
    }

}  // namespace

TEST(SegmentedSearchTest, EqualsAMonolithBuiltFromTheLiveDocuments) {
    const auto docs = random_docs(1, 150);
    auto L = make_layout(docs, {0, 10, 60, 61, 150}, 77, 4);  // 4 个段（其中一个只有 1 篇），约四分之一被删除
    ASSERT_TRUE(L.snap);
    EXPECT_EQ(L.snap->num_segments(), 4u);
    EXPECT_EQ(L.snap->num_docs(), L.mono.num_docs());
    EXPECT_GT(L.snap->deleted_docs(), 0u);

    for (const std::string& q : standard_queries()) {
        expect_same_results(*L.snap, L.mono, q);
        if (HasFatalFailure()) return;
    }
    for (const std::string& q : generated_queries(5, 60)) {
        expect_same_results(*L.snap, L.mono, q);
        if (HasFatalFailure()) return;
    }
}

TEST(SegmentedSearchTest, ResultsDoNotDependOnHowTheDocumentsAreSplitIntoSegments) {
    const auto docs = random_docs(2, 120);
    auto one = make_layout(docs, {0, 120}, 0, 0);
    auto many = make_layout(docs, {0, 7, 30, 31, 90, 120}, 0, 0);
    ASSERT_TRUE(one.snap);
    ASSERT_TRUE(many.snap);
    for (const std::string& q : standard_queries()) {
        expect_same_results(*many.snap, *one.snap, q);  // 同一篇文档不管落在哪个段，分数都一样
        if (HasFatalFailure()) return;
    }
}

TEST(SegmentedSearchTest, DeletedDocumentsNeitherMatchNorCount) {
    auto idx = std::make_shared<Index>();
    idx->add("a", "", "apple banana");
    idx->add("b", "", "apple");
    idx->add("c", "", "cherry only here");
    auto dead = std::make_shared<DeleteSet>(3);
    dead->set(0);
    dead->set(2);
    IndexSnapshot::Segment seg;
    seg.id = 1;
    seg.index = idx;
    seg.dead = dead;
    std::string err;
    auto snap = IndexSnapshot::build({seg}, 1, &err);
    ASSERT_TRUE(snap) << err;

    EXPECT_EQ(snap->num_docs(), 1u);
    const auto r = snap->search("apple", 10, QueryMode::kAnd, true);
    ASSERT_EQ(r.total, 1u);
    EXPECT_EQ(snap->doc(r.hits[0].doc).url, "b");
    EXPECT_EQ(snap->search("banana", 10, QueryMode::kAnd, true).total, 0u);  // 只在已删除的文档里出现
    EXPECT_EQ(snap->search("cherry", 10, QueryMode::kOr, true).total, 0u);
    EXPECT_EQ(snap->search("apple banana", 10, QueryMode::kOr, true).total, 1u);
}

TEST(SnapshotTest, GlobalDocumentNumbersMapBackToTheRightDocuments) {
    std::vector<Doc> docs;
    for (int i = 0; i < 9; ++i) docs.push_back({"u" + std::to_string(i), "", "tok" + std::to_string(i) + " common"});
    auto L = make_layout(docs, {0, 3, 5, 9}, 3, 3);
    ASSERT_TRUE(L.snap);
    EXPECT_EQ(L.snap->segment(0).base, 0u);
    EXPECT_EQ(L.snap->segment(1).base, 3u);  // 已删除的文档也占着全局文档号
    EXPECT_EQ(L.snap->segment(2).base, 5u);

    size_t found = 0;
    for (int i = 0; i < 9; ++i) {
        const auto r = L.snap->search("tok" + std::to_string(i), 5, QueryMode::kAnd, true);
        if (r.total == 0) continue;  // 这篇被删除了
        ASSERT_EQ(r.total, 1u);
        EXPECT_EQ(L.snap->doc(r.hits[0].doc).url, "u" + std::to_string(i));
        ++found;
    }
    EXPECT_EQ(found, L.snap->num_docs());
    EXPECT_EQ(L.snap->search("common", 0, QueryMode::kAnd, true).total, L.snap->num_docs());
}

TEST(SnapshotTest, EmptyAndOutOfRange) {
    std::string err;
    auto empty = IndexSnapshot::build({}, 0, &err);
    ASSERT_TRUE(empty) << err;
    EXPECT_EQ(empty->num_docs(), 0u);
    EXPECT_EQ(empty->search("x", 10, QueryMode::kAnd, true).total, 0u);
    EXPECT_TRUE(empty->doc(0).url.empty());
    EXPECT_TRUE(empty->doc(0xFFFFFFFFu).url.empty());
}

TEST(SnapshotTest, BuildRejectsInconsistentInputs) {
    std::string err;
    IndexSnapshot::Segment none;  // 没有索引
    EXPECT_FALSE(IndexSnapshot::build({none}, 1, &err));

    IndexSnapshot::Segment mismatch;  // 删除标记的容量和文档数对不上
    mismatch.index = build(random_docs(1, 5), 0, 5);
    mismatch.dead = std::make_shared<DeleteSet>(4);
    EXPECT_FALSE(IndexSnapshot::build({mismatch}, 1, &err));
    EXPECT_NE(err.find("document count"), std::string::npos) << err;

    IndexSnapshot::Segment old;  // 没有位置信息的旧索引
    old.id = 9;
    old.index = std::make_shared<Index>(v1_index());
    EXPECT_FALSE(IndexSnapshot::build({old}, 1, &err));
    EXPECT_NE(err.find("position"), std::string::npos) << err;
}

TEST(SnapshotTest, FindSegmentById) {
    const auto docs = random_docs(8, 20);
    auto L = make_layout(docs, {0, 10, 20}, 0, 0);
    ASSERT_TRUE(L.snap);
    ASSERT_NE(L.snap->find_segment(2), nullptr);
    EXPECT_EQ(L.snap->find_segment(2)->base, 10u);
    EXPECT_EQ(L.snap->find_segment(99), nullptr);
    EXPECT_EQ(L.snap->generation(), 1u);
}

TEST(HitCollectorTest, KeepsTheBestKWithDeterministicTies) {
    mc::HitCollector c(2);
    c.offer(5, 1.0);
    c.offer(3, 1.0);
    c.offer(9, 2.0);
    c.offer(1, 1.0);
    EXPECT_EQ(c.total(), 4u);
    const auto hits = c.take();
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_EQ(hits[0].doc, 9u);  // 分数最高
    EXPECT_EQ(hits[1].doc, 1u);  // 三个并列的里，文档号最小的留下

    mc::HitCollector zero(0);
    zero.offer(1, 1.0);
    EXPECT_EQ(zero.total(), 1u);
    EXPECT_TRUE(zero.take().empty());
}

TEST(MergeTest, ProducesTheSameBytesAsBuildingFromTheLiveDocuments) {
    const auto docs = random_docs(3, 100);
    auto L = make_layout(docs, {0, 30, 31, 100}, 11, 3);  // 约三分之一被删除，其中有个只有 1 篇的段
    ASSERT_TRUE(L.snap);
    std::vector<Index::MergeSource> srcs;
    for (size_t i = 0; i < L.snap->num_segments(); ++i) {
        const auto& s = L.snap->segment(i);
        srcs.push_back({s.index.get(), s.dead.get()});
    }
    Index merged;
    std::string err;
    ASSERT_TRUE(Index::merge(srcs, &merged, &err)) << err;
    EXPECT_EQ(merged.num_docs(), L.snap->num_docs());
    EXPECT_EQ(merged.serialize(), L.mono.serialize());  // 合并不需要原文，结果与"整体重建"字节相同
}

TEST(MergeTest, MergedIndexSearchesLikeTheSegmentsItCameFrom) {
    const auto docs = random_docs(6, 120);
    auto L = make_layout(docs, {0, 40, 41, 120}, 5, 4);
    ASSERT_TRUE(L.snap);
    std::vector<Index::MergeSource> srcs;
    for (size_t i = 0; i < L.snap->num_segments(); ++i)
        srcs.push_back({L.snap->segment(i).index.get(), L.snap->segment(i).dead.get()});
    IndexSnapshot::Segment one;
    one.id = 1;
    auto merged = std::make_shared<Index>();
    std::string err;
    ASSERT_TRUE(Index::merge(srcs, merged.get(), &err)) << err;
    one.index = merged;
    auto single = IndexSnapshot::build({one}, 1, &err);
    ASSERT_TRUE(single) << err;
    for (const std::string& q : standard_queries()) {
        expect_same_results(*L.snap, *single, q);
        if (HasFatalFailure()) return;
    }
}

TEST(MergeTest, FullyDeletedSourcesVanishAndEmptyInputGivesAnEmptyIndex) {
    const auto docs = random_docs(4, 5);
    auto a = build(docs, 0, 3);
    auto b = build(docs, 3, 5);
    DeleteSet all(3);
    for (uint32_t i = 0; i < 3; ++i) all.set(i);
    Index merged;
    std::string err;
    ASSERT_TRUE(Index::merge({{a.get(), &all}, {b.get(), nullptr}}, &merged, &err)) << err;
    EXPECT_EQ(merged.serialize(), b->serialize());

    Index empty;
    ASSERT_TRUE(Index::merge({}, &empty, &err)) << err;
    EXPECT_EQ(empty.num_docs(), 0u);
}

TEST(MergeTest, RejectsBadInputs) {
    const auto docs = random_docs(5, 3);
    auto a = build(docs, 0, 3);
    Index v1 = v1_index();
    Index out;
    std::string err;
    EXPECT_FALSE(Index::merge({{&v1, nullptr}}, &out, &err));  // 没有位置信息，没法合并
    EXPECT_NE(err.find("position"), std::string::npos) << err;
    DeleteSet wrong(2);  // 容量和段的文档数对不上
    EXPECT_FALSE(Index::merge({{a.get(), &wrong}}, &out, &err));
    EXPECT_FALSE(Index::merge({{nullptr, nullptr}}, &out, &err));
}