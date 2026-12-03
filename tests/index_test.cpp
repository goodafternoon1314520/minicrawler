#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "search/index.h"
#include "search/tokenizer.h"

using mc::Hit;
using mc::Index;
using mc::QueryMode;

namespace {

    std::vector<uint32_t> docs_of(const mc::SearchResult& r) {
        std::vector<uint32_t> v;
        for (const Hit& h : r.hits) v.push_back(h.doc);
        return v;
    }
    using Ids = std::vector<uint32_t>;

    void expect_sorted(const mc::SearchResult& r) {
        for (size_t i = 1; i < r.hits.size(); ++i) {
            const Hit& a = r.hits[i - 1];
            const Hit& b = r.hits[i];
            EXPECT_TRUE(a.score > b.score || (a.score == b.score && a.doc < b.doc)) << "at " << i;
        }
    }

}  // namespace

TEST(IndexTest, EmptyIndexAndEmptyQueries) {
    Index idx;
    EXPECT_EQ(idx.search("anything", 10).total, 0u);

    idx.add("u0", "", "hello world");
    EXPECT_EQ(idx.search("", 10).total, 0u);
    EXPECT_EQ(idx.search("!!! ...", 10).total, 0u);
    EXPECT_EQ(idx.search("nothere", 10).total, 0u);
}

TEST(IndexTest, DocumentWithoutTextIsHarmless) {
    Index idx;
    EXPECT_EQ(idx.add("u0", "", ""), 0u);
    EXPECT_EQ(idx.add("u1", "", "hello"), 1u);
    EXPECT_EQ(docs_of(idx.search("hello", 10)), (Ids{1}));
    EXPECT_EQ(idx.num_docs(), 2u);
    EXPECT_EQ(idx.doc_freq("hello"), 1u);
    EXPECT_EQ(idx.doc_freq("nope"), 0u);
}

TEST(IndexTest, MoreOccurrencesRankHigher) {
    Index idx;
    idx.add("u0", "", "apple x x x x x x x x x");
    idx.add("u1", "", "apple apple apple x x x x x x x");  // 同样长，词频更高
    EXPECT_EQ(docs_of(idx.search("apple", 10)), (Ids{1, 0}));
}

TEST(IndexTest, ShorterDocumentRanksHigherForTheSameFrequency) {
    Index idx;
    idx.add("u0", "", "apple z z z z z z z z z z z z z z z z z z z z");
    idx.add("u1", "", "apple z z");
    EXPECT_EQ(docs_of(idx.search("apple", 10)), (Ids{1, 0}));
}

TEST(IndexTest, RareTermsOutweighCommonOnes) {
    Index idx;
    idx.add("u0", "", "common common common");
    idx.add("u1", "", "common rare");
    for (int i = 0; i < 8; ++i) idx.add("f" + std::to_string(i), "", "common filler words");
    // "rare" 只出现在 u1；"common" 到处都是。查询两个词，u1 应该排第一
    EXPECT_EQ(idx.search("common rare", 3, QueryMode::kOr).hits[0].doc, 1u);
}

TEST(IndexTest, TitleMatchesCountMore) {
    Index idx;
    idx.add("u0", "rust", "other words here");
    idx.add("u1", "other", "rust is mentioned once");
    EXPECT_EQ(docs_of(idx.search("rust", 10)), (Ids{0, 1}));
}

TEST(IndexTest, AndOrAndTieBreaking) {
    Index idx;
    idx.add("u0", "", "red apple");
    idx.add("u1", "", "green apple");
    idx.add("u2", "", "red car");

    auto both = idx.search("red apple", 10, QueryMode::kAnd);
    EXPECT_EQ(docs_of(both), (Ids{0}));
    EXPECT_EQ(both.total, 1u);

    auto any = idx.search("red apple", 10, QueryMode::kOr);
    EXPECT_EQ(any.total, 3u);
    EXPECT_EQ(docs_of(any), (Ids{0, 1, 2}));  // u1 和 u2 分数完全相同：文档号小的在前
}

TEST(IndexTest, UnknownTerms) {
    Index idx;
    idx.add("u0", "", "red apple");
    EXPECT_EQ(idx.search("red zzz", 10, QueryMode::kAnd).total, 0u);                    // AND：有一个词不存在就没有结果
    EXPECT_EQ(docs_of(idx.search("red zzz", 10, QueryMode::kOr)), (Ids{0}));            // OR：忽略它
    EXPECT_EQ(idx.search("zzz yyy", 10, QueryMode::kOr).total, 0u);
}

TEST(IndexTest, RepeatedQueryTermsCountOnce) {
    Index idx;
    idx.add("u0", "", "apple pie");
    idx.add("u1", "", "apple tart");
    auto once = idx.search("apple", 10);
    auto thrice = idx.search("apple apple Apple", 10);
    ASSERT_EQ(once.hits.size(), thrice.hits.size());
    for (size_t i = 0; i < once.hits.size(); ++i) EXPECT_DOUBLE_EQ(once.hits[i].score, thrice.hits[i].score);
}

TEST(IndexTest, ChineseBigramSearch) {
    Index idx;
    idx.add("u0", "", "搜索引擎的原理");
    idx.add("u1", "", "数据库索引");
    idx.add("u2", "", "搜索算法");

    EXPECT_EQ(idx.search("搜索", 10).total, 2u);                       // u0 u2
    EXPECT_EQ(idx.search("索引", 10).total, 2u);                       // u0（搜索引擎）和 u1（数据库索引）
    EXPECT_EQ(docs_of(idx.search("引擎", 10)), (Ids{0}));
    EXPECT_EQ(docs_of(idx.search("搜索引擎", 10)), (Ids{0}));          // 搜索 + 索引 + 引擎 都要有，只有 u0
    EXPECT_EQ(idx.search("搜索引擎", 10, QueryMode::kOr).total, 3u);
}

TEST(IndexTest, KZeroOnlyCounts) {
    Index idx;
    idx.add("u0", "", "apple");
    idx.add("u1", "", "apple");
    auto r = idx.search("apple", 0);
    EXPECT_TRUE(r.hits.empty());
    EXPECT_EQ(r.total, 2u);
}

TEST(IndexTest, TopKAgreesWithFullRankingAndBruteForce) {
    // 随机语料上的性质测试：前 k 名必须是完整排序的前缀；AND/OR 的结果集必须和暴力扫描一致
    uint32_t seed = 777;
    auto rnd = [&](uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) % n;
    };
    constexpr int kVocab = 30, kDocs = 300;
    Index idx;
    std::vector<std::set<std::string>> doc_terms;
    for (int d = 0; d < kDocs; ++d) {
        std::string text;
        const uint32_t len = 5 + rnd(40);
        for (uint32_t i = 0; i < len; ++i) text += "w" + std::to_string(rnd(kVocab)) + " ";
        idx.add("u" + std::to_string(d), "", text);
        auto toks = mc::tokenize(text);
        doc_terms.emplace_back(toks.begin(), toks.end());
    }

    const size_t kAll = std::numeric_limits<size_t>::max();
    for (int qn = 0; qn < 60; ++qn) {
        std::string q;
        std::set<std::string> qterms;
        const uint32_t nq = 1 + rnd(3);
        for (uint32_t i = 0; i < nq; ++i) {
            const std::string w = "w" + std::to_string(rnd(kVocab));
            q += w + " ";
            qterms.insert(w);
        }
        for (QueryMode mode : {QueryMode::kAnd, QueryMode::kOr}) {
            const auto full = idx.search(q, kAll, mode);
            expect_sorted(full);
            EXPECT_EQ(full.total, full.hits.size());

            std::set<uint32_t> expected;  // 暴力扫描
            for (int d = 0; d < kDocs; ++d) {
                size_t present = 0;
                for (const auto& t : qterms) present += doc_terms[static_cast<size_t>(d)].count(t);
                if (mode == QueryMode::kAnd ? present == qterms.size() : present > 0) expected.insert(static_cast<uint32_t>(d));
            }
            const auto got = docs_of(full);
            EXPECT_EQ(std::set<uint32_t>(got.begin(), got.end()), expected) << q;

            for (size_t k : {size_t{1}, size_t{3}, size_t{10}, size_t{1000}}) {
                const auto top = idx.search(q, k, mode);
                EXPECT_EQ(top.total, full.total);
                const size_t n = std::min(k, full.hits.size());
                ASSERT_EQ(top.hits.size(), n);
                for (size_t i = 0; i < n; ++i) {
                    EXPECT_EQ(top.hits[i].doc, full.hits[i].doc);
                    EXPECT_DOUBLE_EQ(top.hits[i].score, full.hits[i].score);
                }
            }
        }
    }
}