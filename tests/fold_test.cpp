#include <gtest/gtest.h>

#include <vector>

#include "fake_searchable.h"
#include "search/fold.h"

namespace {

    constexpr uint64_t A = 0x0123456789ABCDEFULL;
    constexpr uint64_t B = ~A;  // 与 A 相差 64 位
    constexpr uint64_t C = 0xF0F0F0F00F0F0F0FULL;

    std::vector<mc::Hit> hits_of(std::initializer_list<uint32_t> ids) {
        std::vector<mc::Hit> v;
        double score = 100;
        for (uint32_t id : ids) v.push_back(mc::Hit{id, score--});
        return v;
    }

}  // namespace

TEST(FoldTest, GroupsByHammingDistanceKeepingTheRankOrder) {
    FakeSearchable s;
    s.add("0", A);
    s.add("1", A ^ 0x1);       // 距离 1
    s.add("2", B);
    s.add("3", A ^ 0x7);       // 距离 3
    s.add("4", A ^ 0xF);       // 距离 4：不算
    s.add("5", 0);             // 未知指纹：永远自成一组
    const auto g = mc::fold_near_duplicates(s, hits_of({0, 1, 2, 3, 4, 5}), 10, 3);

    ASSERT_EQ(g.size(), 4u);
    EXPECT_EQ(g[0].rep.doc, 0u);
    EXPECT_EQ(g[0].dup_count, 2u);
    EXPECT_EQ(g[0].dup_docs, (std::vector<uint32_t>{1, 3}));
    EXPECT_EQ(g[1].rep.doc, 2u);
    EXPECT_EQ(g[2].rep.doc, 4u);
    EXPECT_EQ(g[3].rep.doc, 5u);
    EXPECT_EQ(g[0].rep.score, 100.0);  // 代表就是排名最高的那个，分数原样保留
}

TEST(FoldTest, DistanceZeroOnlyFoldsExactCopies) {
    FakeSearchable s;
    s.add("0", A);
    s.add("1", A ^ 0x1);
    s.add("2", A);
    const auto g = mc::fold_near_duplicates(s, hits_of({0, 1, 2}), 10, 0);
    ASSERT_EQ(g.size(), 2u);
    EXPECT_EQ(g[0].dup_docs, (std::vector<uint32_t>{2}));
}

TEST(FoldTest, UnknownFingerprintsNeverFold) {
    FakeSearchable s;
    s.add("0", 0);
    s.add("1", 0);
    EXPECT_EQ(mc::fold_near_duplicates(s, hits_of({0, 1}), 10, 3).size(), 2u);
}

TEST(FoldTest, GroupCapStillCountsDuplicatesOfExistingGroups) {
    FakeSearchable s;
    s.add("0", A);
    s.add("1", B);
    s.add("2", A ^ 0x1);  // 排在上限之后，但属于第 1 组：要计数
    s.add("3", C);        // 需要新开一组，但已经满了：丢弃
    const auto g = mc::fold_near_duplicates(s, hits_of({0, 1, 2, 3}), 2, 3);
    ASSERT_EQ(g.size(), 2u);
    EXPECT_EQ(g[0].dup_count, 1u);
    EXPECT_EQ(g[1].rep.doc, 1u);
}

TEST(FoldTest, ListedDuplicatesAreCappedButTheCountIsNot) {
    FakeSearchable s;
    for (int i = 0; i < 7; ++i) s.add(std::to_string(i), A);
    const auto g = mc::fold_near_duplicates(s, hits_of({0, 1, 2, 3, 4, 5, 6}), 10, 3);
    ASSERT_EQ(g.size(), 1u);
    EXPECT_EQ(g[0].dup_count, 6u);
    EXPECT_EQ(g[0].dup_docs, (std::vector<uint32_t>{1, 2, 3}));
}

TEST(ClusterTest, SingleLinkageOverLiveDocumentsOnly) {
    FakeSearchable s;
    s.add("a0", A);                // 0
    s.add("a1", A ^ 0x1);          // 1
    s.add("a2", A ^ 0x3);          // 2
    s.add("b0", B);                // 3
    s.add("b1", B ^ 0x100);        // 4
    s.add("c", C);                 // 5：孤立
    s.add("dead", A ^ 0x1);        // 6：已删除
    s.add("unknown", 0);           // 7
    s.add("a-exact", A);           // 8
    s.live.assign(s.docs.size(), true);
    s.live[6] = false;

    const auto c3 = mc::cluster_near_duplicates(s, 3);
    ASSERT_EQ(c3.size(), 2u);
    EXPECT_EQ(c3[0], (std::vector<uint32_t>{0, 1, 2, 8}));
    EXPECT_EQ(c3[1], (std::vector<uint32_t>{3, 4}));

    const auto c0 = mc::cluster_near_duplicates(s, 0);
    ASSERT_EQ(c0.size(), 1u);
    EXPECT_EQ(c0[0], (std::vector<uint32_t>{0, 8}));

    EXPECT_EQ(mc::cluster_near_duplicates(s, 99).size(), 2u);  // 上限按 3 处理
}