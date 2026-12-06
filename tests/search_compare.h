#pragma once
#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

#include "search/searchable.h"

// 两个 Searchable 对同一个查询必须给出完全相同的结果：同样的文档、同样的顺序、逐位相同的分数
inline void expect_same_results(const mc::Searchable& a, const mc::Searchable& b, const std::string& q) {
    const size_t kAll = std::numeric_limits<size_t>::max();
    for (mc::QueryMode mode : {mc::QueryMode::kAnd, mc::QueryMode::kOr}) {
        for (bool prox : {true, false}) {
            const mc::SearchResult ra = a.search(q, kAll, mode, prox);
            const mc::SearchResult rb = b.search(q, kAll, mode, prox);
            ASSERT_EQ(ra.total, rb.total) << q;
            ASSERT_EQ(ra.hits.size(), rb.hits.size()) << q;
            for (size_t i = 0; i < ra.hits.size(); ++i) {
                ASSERT_EQ(a.doc(ra.hits[i].doc).url, b.doc(rb.hits[i].doc).url) << q << " #" << i;
                ASSERT_EQ(ra.hits[i].score, rb.hits[i].score) << q << " #" << i;
            }
            const mc::SearchResult top = a.search(q, 4, mode, prox);  // 前 k 名是完整排序的前缀
            ASSERT_EQ(top.total, ra.total) << q;
            ASSERT_EQ(top.hits.size(), std::min<size_t>(4, ra.hits.size())) << q;
            for (size_t i = 0; i < top.hits.size(); ++i) {
                ASSERT_EQ(top.hits[i].doc, ra.hits[i].doc) << q;
                ASSERT_EQ(top.hits[i].score, ra.hits[i].score) << q;
            }
        }
    }
}

inline std::vector<std::string> standard_queries() {
    return {"w1",         "w1 w2",         "w3 w4 w5",  "\"w1 w2\"",      "\"w1 w2\" w3",  "\"w3 w4 w5\"", "搜索引擎",
            "\"东京都\"", "\"东京 京都\"", "数据库 w2", "w1 w2 w3 w4 w5 w6", "nothere",   "w1 nothere",   "\"w1 nothere\""};
}

inline std::vector<std::string> generated_queries(uint32_t seed, int n) {
    auto rnd = [&seed](uint32_t m) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) % m;
    };
    std::vector<std::string> out;
    for (int i = 0; i < n; ++i) {
        std::string q;
        for (uint32_t t = 0, k = 1 + rnd(3); t < k; ++t) {
            const std::string w = "w" + std::to_string(rnd(12));
            if (rnd(4) == 0) q += "\"" + w + " w" + std::to_string(rnd(12)) + "\" ";
            else q += w + " ";
        }
        out.push_back(q);
    }
    return out;
}