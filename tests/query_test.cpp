#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "search/query.h"

using mc::parse_query;
using V = std::vector<std::string>;
using Offs = std::vector<uint32_t>;

TEST(QueryTest, BareTermsAreTokenizedDedupedAndSorted) {
    auto q = parse_query("World hello Hello");
    EXPECT_EQ(q.terms, (V{"hello", "world"}));
    EXPECT_TRUE(q.phrases.empty());
}

TEST(QueryTest, QuotedTextBecomesAPhrase) {
    auto q = parse_query("\"inverted index\" bm25");
    EXPECT_EQ(q.terms, (V{"bm25"}));
    ASSERT_EQ(q.phrases.size(), 1u);
    EXPECT_EQ(q.phrases[0].terms, (V{"inverted", "index"}));
    EXPECT_EQ(q.phrases[0].offsets, (Offs{0, 1}));
}

TEST(QueryTest, CjkPhraseOffsetsFollowTheTokenizerLayout) {
    auto a = parse_query("\"东京都\"");
    ASSERT_EQ(a.phrases.size(), 1u);
    EXPECT_EQ(a.phrases[0].terms, (V{"东京", "京都"}));
    EXPECT_EQ(a.phrases[0].offsets, (Offs{0, 1}));

    auto b = parse_query("\"东京 京都\"");  // 两个词，中间有空格：要求相距 2
    ASSERT_EQ(b.phrases.size(), 1u);
    EXPECT_EQ(b.phrases[0].offsets, (Offs{0, 2}));
}

TEST(QueryTest, SingleTokenPhrasesAreTermsAndEmptyOnesVanish) {
    auto q = parse_query("\"hello\" \"\" \"  \" \"!!\"");
    EXPECT_EQ(q.terms, (V{"hello"}));
    EXPECT_TRUE(q.phrases.empty());
}

TEST(QueryTest, UnbalancedQuoteTreatsTheRestAsAPhrase) {
    auto q = parse_query("a \"b c");
    EXPECT_EQ(q.terms, (V{"a"}));
    ASSERT_EQ(q.phrases.size(), 1u);
    EXPECT_EQ(q.phrases[0].terms, (V{"b", "c"}));
    EXPECT_EQ(parse_query("\"").phrases.size(), 0u);
}

TEST(QueryTest, PhrasesAreDedupedAndCapped) {
    EXPECT_EQ(parse_query("\"a b\" \"a b\" \"A  B\"").phrases.size(), 1u);
    std::string q;
    for (int i = 0; i < 12; ++i) q += "\"p" + std::to_string(i) + " q" + std::to_string(i) + "\" ";
    EXPECT_EQ(parse_query(q).phrases.size(), mc::kMaxPhrases);
}

TEST(QueryTest, TermAndPhraseLengthLimits) {
    std::string many;
    for (int i = 0; i < 100; ++i) many += "t" + std::to_string(i) + " ";
    EXPECT_EQ(parse_query(many).terms.size(), mc::kMaxQueryTerms);

    std::string longp = "\"";
    for (int i = 0; i < 40; ++i) longp += "w" + std::to_string(i) + " ";
    longp += "\"";
    auto q = parse_query(longp);
    ASSERT_EQ(q.phrases.size(), 1u);
    EXPECT_EQ(q.phrases[0].terms.size(), mc::kMaxPhraseTokens);
    EXPECT_EQ(q.phrases[0].offsets.back(), static_cast<uint32_t>(mc::kMaxPhraseTokens - 1));
}

TEST(QueryTest, EmptyAndPunctuationOnly) {
    for (const char* s : {"", "   ", "!!! ...", "\"\"", "\"!!\" ???"}) {
        auto q = parse_query(s);
        EXPECT_TRUE(q.terms.empty()) << s;
        EXPECT_TRUE(q.phrases.empty()) << s;
    }
}