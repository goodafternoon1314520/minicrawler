#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "search/index.h"

using mc::Index;
using mc::QueryMode;

namespace {

    using Ids = std::vector<uint32_t>;

    Ids docs_of(const mc::SearchResult& r) {
        Ids v;
        for (const auto& h : r.hits) v.push_back(h.doc);
        return v;
    }

}  // namespace

TEST(PhraseTest, EnglishPhraseNeedsAdjacencyAndOrder) {
    Index idx;
    idx.add("u0", "", "an inverted index maps terms to documents");
    idx.add("u1", "", "the index is inverted by the builder");  // 两个词都有，但不是这个短语
    idx.add("u2", "", "index inverted");                         // 顺序反了
    idx.add("u3", "", "inverted the index");                     // 中间隔了一个词

    EXPECT_EQ(idx.search("inverted index", 10).total, 4u);  // 不加引号：四篇都含这两个词
    EXPECT_EQ(docs_of(idx.search("\"inverted index\"", 10)), (Ids{0}));
    EXPECT_EQ(docs_of(idx.search("\"index inverted\"", 10)), (Ids{2}));
}

TEST(PhraseTest, ChinesePhraseDoesNotMatchSeparatedBigrams) {
    // 这是 Step 11 留下的问题：东京都 会误匹配 "东京……京都"
    Index idx;
    idx.add("u0", "", "我去过东京都");
    idx.add("u1", "", "东京 京都");
    idx.add("u2", "", "东京很大，京都很美");

    EXPECT_EQ(idx.search("东京都", 10).total, 3u);  // 不加引号：每篇都同时含 东京 和 京都
    EXPECT_EQ(docs_of(idx.search("\"东京都\"", 10)), (Ids{0}));
    EXPECT_EQ(docs_of(idx.search("\"东京 京都\"", 10)), (Ids{1}));  // 中间有空格的写法，匹配的是"隔开"的那篇
}

TEST(PhraseTest, PhrasesDoNotCrossTheTitleBodyBoundary) {
    Index idx;
    idx.add("u0", "hello world", "again here");  // 标题以 world 结尾，正文以 again 开头
    idx.add("u1", "x", "hello world again");
    EXPECT_EQ(docs_of(idx.search("\"world again\"", 10)), (Ids{1}));
    EXPECT_EQ(docs_of(idx.search("\"hello world\"", 10)), (Ids{0, 1}));
}

TEST(PhraseTest, TitleOccurrencesCountMore) {
    Index idx;
    idx.add("u0", "other", "quantum computing and more words");  // 长度 3 + 5 = 8，短语在正文里：tf = 1
    idx.add("u1", "quantum computing", "other words");           // 长度 6 + 2 = 8，短语在标题里：tf = 3
    EXPECT_EQ(docs_of(idx.search("\"quantum computing\"", 10)), (Ids{1, 0}));  // u1 的文档号更大，只能靠标题加权赢
}

TEST(PhraseTest, MoreOccurrencesRankHigher) {
    Index idx;
    idx.add("u0", "", "red car x x x x x x x x x");           // 长度 11，出现 1 次
    idx.add("u1", "", "red car red car x x x x x x x");       // 长度 11，出现 2 次
    EXPECT_EQ(docs_of(idx.search("\"red car\"", 10)), (Ids{1, 0}));
}

TEST(PhraseTest, RepeatedWordsInsideAPhrase) {
    Index idx;
    idx.add("u0", "", "the cat the hat");
    idx.add("u1", "", "the cat sat");
    EXPECT_EQ(docs_of(idx.search("\"the cat the\"", 10)), (Ids{0}));
    EXPECT_EQ(docs_of(idx.search("\"a a\"", 10)), (Ids{}));
}

TEST(PhraseTest, OverlappingOccurrencesAreCounted) {
    Index idx;
    idx.add("u0", "", "a a a x x x x x");  // "a a" 在位置 0 和 1 各出现一次
    idx.add("u1", "", "a a x x x x x x");  // 出现一次，长度相同
    EXPECT_EQ(docs_of(idx.search("\"a a\"", 10)), (Ids{0, 1}));
}

TEST(PhraseTest, CombinesWithBareTermsAndOrMode) {
    Index idx;
    idx.add("u0", "", "inverted index and bm25 ranking");
    idx.add("u1", "", "inverted index only");
    idx.add("u2", "", "bm25 only");
    EXPECT_EQ(docs_of(idx.search("\"inverted index\" bm25", 10)), (Ids{0}));

    const auto any = idx.search("\"inverted index\" bm25", 10, QueryMode::kOr);
    EXPECT_EQ(any.total, 3u);
    EXPECT_EQ(any.hits[0].doc, 0u);  // 两个条件都满足的排第一
}

TEST(PhraseTest, UnknownWordsInAPhrase) {
    Index idx;
    idx.add("u0", "", "red car");
    EXPECT_EQ(idx.search("\"red zzz\"", 10).total, 0u);
    EXPECT_EQ(idx.search("\"red zzz\" car", 10).total, 0u);                              // AND：短语不成立就没有结果
    EXPECT_EQ(docs_of(idx.search("\"red zzz\" car", 10, QueryMode::kOr)), (Ids{0}));      // OR：忽略它
}

TEST(PhraseTest, AgreesWithBruteForceOnARandomCorpus) {
    // 词表只有 6 个词，所以偶然出现的短语很多。结果集必须和暴力扫描一致；前 k 名必须是完整排序的前缀
    uint32_t seed = 4711;
    auto rnd = [&](uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) % n;
    };
    constexpr int kVocab = 6, kDocs = 200;
    Index idx;
    std::vector<std::vector<std::string>> docs;
    for (int d = 0; d < kDocs; ++d) {
        std::vector<std::string> words;
        std::string text;
        for (uint32_t i = 0, n = 5 + rnd(25); i < n; ++i) {
            words.push_back("w" + std::to_string(rnd(kVocab)));
            text += words.back() + " ";
        }
        idx.add("u" + std::to_string(d), "", text);
        docs.push_back(words);
    }

    const size_t kAll = std::numeric_limits<size_t>::max();
    for (int qn = 0; qn < 100; ++qn) {
        std::vector<std::string> ph;
        for (uint32_t i = 0, m = 2 + rnd(2); i < m; ++i) ph.push_back("w" + std::to_string(rnd(kVocab)));
        std::string query = "\"";
        for (size_t i = 0; i < ph.size(); ++i) query += (i ? " " : "") + ph[i];
        query += "\"";

        std::set<uint32_t> expected;
        for (int d = 0; d < kDocs; ++d) {
            const auto& w = docs[static_cast<size_t>(d)];
            for (size_t i = 0; i + ph.size() <= w.size(); ++i)
                if (std::equal(ph.begin(), ph.end(), w.begin() + static_cast<std::ptrdiff_t>(i))) {
                    expected.insert(static_cast<uint32_t>(d));
                    break;
                }
        }
        for (QueryMode mode : {QueryMode::kAnd, QueryMode::kOr}) {
            const auto full = idx.search(query, kAll, mode);
            const Ids got = docs_of(full);
            EXPECT_EQ(std::set<uint32_t>(got.begin(), got.end()), expected) << query;
            EXPECT_EQ(full.total, expected.size()) << query;
            for (size_t i = 1; i < full.hits.size(); ++i) {
                const auto& a = full.hits[i - 1];
                const auto& b = full.hits[i];
                EXPECT_TRUE(a.score > b.score || (a.score == b.score && a.doc < b.doc));
            }
            const auto top = idx.search(query, 3, mode);
            ASSERT_EQ(top.hits.size(), std::min<size_t>(3, full.hits.size()));
            for (size_t i = 0; i < top.hits.size(); ++i) {
                EXPECT_EQ(top.hits[i].doc, full.hits[i].doc);
                EXPECT_DOUBLE_EQ(top.hits[i].score, full.hits[i].score);
            }
        }
    }
}

TEST(ProximityTest, CloserTermsRankHigher) {
    Index idx;
    idx.add("far", "", "apple x x x x x x x x x banana");   // 长度 11，词频相同：BM25 分数逐位相同
    idx.add("near", "", "apple banana x x x x x x x x x");
    EXPECT_EQ(docs_of(idx.search("apple banana", 10)), (Ids{1, 0}));
    EXPECT_EQ(docs_of(idx.search("apple banana", 10, QueryMode::kAnd, false)), (Ids{0, 1}));  // 关掉：平局，文档号小的在前
}

TEST(ProximityTest, OrderOfTheWordsInTheDocumentDoesNotMatter) {
    Index idx;
    idx.add("far", "", "apple x x x x x x x x x banana");
    idx.add("near-reversed", "", "banana apple x x x x x x x x x");
    EXPECT_EQ(docs_of(idx.search("apple banana", 10)), (Ids{1, 0}));
}

TEST(ProximityTest, BonusDecaysWithDistance) {
    Index idx;
    auto doc = [](int gap) {  // a、gap 个 x、b，再补 x 到总共 24 个词：BM25 分数完全一样
        std::string t = "a ";
        for (int i = 0; i < gap; ++i) t += "x ";
        t += "b ";
        for (int i = gap + 2; i < 24; ++i) t += "x ";
        return t;
    };
    for (int gap : {20, 5, 0}) idx.add("g" + std::to_string(gap), "", doc(gap));
    EXPECT_EQ(docs_of(idx.search("a b", 10)), (Ids{2, 1, 0}));
}

TEST(ProximityTest, OnlyAddsAndOnlyForMultiTermQueries) {
    Index idx;
    idx.add("u0", "", "apple banana cherry");
    idx.add("u1", "", "apple x banana y cherry");

    const auto with = idx.search("apple banana", 10);
    const auto without = idx.search("apple banana", 10, QueryMode::kAnd, false);
    ASSERT_EQ(with.hits.size(), without.hits.size());
    for (size_t i = 0; i < with.hits.size(); ++i) {
        EXPECT_GT(with.hits[i].score, 0.0);
        const auto find = [&](uint32_t d, const mc::SearchResult& r) {
            for (const auto& h : r.hits)
                if (h.doc == d) return h.score;
            return -1.0;
        };
        EXPECT_GT(find(with.hits[i].doc, with), find(with.hits[i].doc, without));  // 只会加分，不会扣分
    }

    const auto a = idx.search("apple", 10);
    const auto b = idx.search("apple", 10, QueryMode::kAnd, false);
    ASSERT_EQ(a.hits.size(), b.hits.size());
    for (size_t i = 0; i < a.hits.size(); ++i) EXPECT_DOUBLE_EQ(a.hits[i].score, b.hits[i].score);  // 单个词：没有邻近度
}

TEST(ProximityTest, TermsInDifferentFieldsAreNeverClose) {
    Index idx;
    idx.add("split", "apple", "banana");  // 一个在标题一个在正文：位置相差 129 以上
    idx.add("joined", "other", "apple banana");
    const auto with = idx.search("apple banana", 10);
    const auto without = idx.search("apple banana", 10, QueryMode::kAnd, false);
    double split_bonus = 0, joined_bonus = 0;
    for (const auto& h : with.hits) {
        double base = 0;
        for (const auto& g : without.hits)
            if (g.doc == h.doc) base = g.score;
        (h.doc == 0 ? split_bonus : joined_bonus) = h.score - base;
    }
    EXPECT_GT(joined_bonus, 10 * split_bonus);  // 跨字段的加分几乎为零
}