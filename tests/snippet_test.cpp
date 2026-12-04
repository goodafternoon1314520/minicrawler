#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "search/snippet.h"
#include "search/tokenizer.h"
#include "text/charset.h"

using mc::Snippet;
using mc::make_snippet;
using P = std::pair<std::string, bool>;
using Parts = std::vector<P>;

namespace {

    const std::string kEll = "\xE2\x80\xA6";

    std::string plain(const Snippet& s) {  // 去掉省略号之后的原文
        std::string out;
        for (const P& p : s.parts)
            if (p.first != kEll || p.second) out += p.first;
        return out;
    }
    std::vector<std::string> marked(const Snippet& s) {
        std::vector<std::string> out;
        for (const P& p : s.parts)
            if (p.second) out.push_back(p.first);
        return out;
    }
    std::string repeat(const std::string& s, int n) {
        std::string out;
        for (int i = 0; i < n; ++i) out += s;
        return out;
    }

}  // namespace

TEST(SnippetTest, HighlightsAnEnglishTermIgnoringCase) {
    const std::string text = "the quick brown fox jumps over the lazy dog";
    const Parts expected{{"the quick brown ", false}, {"fox", true}, {" jumps over the lazy dog", false}};
    EXPECT_EQ(make_snippet(text, "fox").parts, expected);
    EXPECT_EQ(make_snippet(text, "FOX").parts, expected);
}

TEST(SnippetTest, EveryOccurrenceIsMarked) {
    EXPECT_EQ(make_snippet("fox and fox", "fox").parts, (Parts{{"fox", true}, {" and ", false}, {"fox", true}}));
}

TEST(SnippetTest, CjkBigramsMergeIntoOneHighlight) {
    const Parts expected{{"这是关于", false}, {"搜索引擎", true}, {"的介绍", false}};
    EXPECT_EQ(make_snippet("这是关于搜索引擎的介绍", "搜索引擎").parts, expected);
}

TEST(SnippetTest, WhitespaceIsFlattened) {
    EXPECT_EQ(make_snippet("a\nb\tc", "b").parts, (Parts{{"a ", false}, {"b", true}, {" c", false}}));
}

TEST(SnippetTest, PrefersTheWindowWithMoreDistinctQueryTerms) {
    const std::string text = "alpha " + repeat("x ", 300) + "alpha beta " + repeat("y ", 300);
    const Snippet s = make_snippet(text, "alpha beta");
    EXPECT_EQ(marked(s), (std::vector<std::string>{"alpha", "beta"}));  // 选的是第二个 alpha 附近
    EXPECT_EQ(s.parts.front(), (P{kEll, false}));                         // 前后都被截掉了
    EXPECT_EQ(s.parts.back(), (P{kEll, false}));
}

TEST(SnippetTest, NoMatchTakesTheBeginning) {
    const std::string text = repeat("word ", 100);
    const Snippet s = make_snippet(text, "zzz");
    ASSERT_EQ(s.parts.size(), 2u);
    EXPECT_EQ(s.parts[0], (P{text.substr(0, 240), false}));
    EXPECT_EQ(s.parts[1], (P{kEll, false}));
}

TEST(SnippetTest, EmptyInputs) {
    EXPECT_TRUE(make_snippet("", "x").parts.empty());
    EXPECT_EQ(make_snippet("hello", "").parts, (Parts{{"hello", false}}));
    EXPECT_EQ(make_snippet("hello", "!!!").parts, (Parts{{"hello", false}}));  // 查询里没有词
}

TEST(SnippetTest, WindowStartMovesToAWordBoundary) {
    // 窗口起点落在一个很长的单词中间时，往后挪到下一个词的开头，不要显示半个单词
    const std::string text = repeat("supercalifragilistic ", 20) + "needle here";
    EXPECT_EQ(make_snippet(text, "needle", 60).parts,
              (Parts{{kEll, false}, {"needle", true}, {" here", false}}));
}

TEST(SnippetTest, CutsOnCharacterBoundaries) {
    const std::string zh = repeat("中", 200);  // 600 字节，没有任何空白
    Snippet s = make_snippet(zh, "none", 100);
    ASSERT_GE(s.parts.size(), 1u);
    EXPECT_EQ(s.parts[0].first.size(), 99u);  // 100 落在一个汉字中间，退到 99
    for (const P& p : s.parts) EXPECT_TRUE(mc::is_valid_utf8(p.first));

    s = make_snippet(zh, "中中", 100);  // 每个位置都命中
    for (const P& p : s.parts) EXPECT_TRUE(mc::is_valid_utf8(p.first));
    EXPECT_LE(plain(s).size(), 100u);
}

TEST(SnippetTest, AsciiPropertiesHoldOnRandomText) {
    const char* vocab[] = {"apple", "pie", "red", "green", "car", "tree", "blue", "sky", "sun", "moon", "star",
                           "rain", "snow", "wind", "fire", "water", "rock", "sand", "leaf", "root"};
    uint32_t seed = 11;
    auto rnd = [&](uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) % n;
    };
    for (int iter = 0; iter < 300; ++iter) {
        std::string text;
        for (int i = 0, n = 20 + static_cast<int>(rnd(300)); i < n; ++i) text += std::string(vocab[rnd(20)]) + " ";
        std::string query;
        for (uint32_t i = 0, n = 1 + rnd(3); i < n; ++i) query += std::string(vocab[rnd(22) % 20]) + " ";
        const auto qtokens = mc::tokenize(query);
        const std::set<std::string> qset(qtokens.begin(), qtokens.end());

        const Snippet s = make_snippet(text, query, 100);
        const std::string body = plain(s);
        EXPECT_LE(body.size(), 100u);
        EXPECT_NE(text.find(body), std::string::npos);  // 展示的一定是原文里连续的一段
        for (const P& p : s.parts) {
            EXPECT_TRUE(mc::is_valid_utf8(p.first));
            if (!p.second) continue;
            const auto toks = mc::tokenize(p.first);  // 每个高亮片段恰好是一个查询词
            ASSERT_EQ(toks.size(), 1u) << p.first;
            EXPECT_TRUE(qset.count(toks[0])) << p.first;
        }
    }
}

TEST(SnippetTest, CjkJunkNeverBreaksUtf8) {
    const char* pieces[] = {"中", "文", "搜", "索", "，", "。", " ", "a", "b", "引", "擎", "\n", "😀"};
    uint32_t seed = 5;
    auto rnd = [&](uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) % n;
    };
    for (int iter = 0; iter < 300; ++iter) {
        std::string text;
        for (int i = 0, n = 10 + static_cast<int>(rnd(400)); i < n; ++i) text += pieces[rnd(13)];
        const Snippet s = make_snippet(text, "搜索 引擎 中文", 64);
        EXPECT_LE(plain(s).size(), 64u);
        for (const P& p : s.parts) EXPECT_TRUE(mc::is_valid_utf8(p.first));
    }
}