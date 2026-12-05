#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "search/tokenizer.h"
#include "text/charset.h"

using mc::tokenize;
using V = std::vector<std::string>;
using PV = std::vector<std::pair<std::string, uint32_t>>;

static PV TP(const std::string& s) {
    PV out;
    for (const auto& t : mc::tokenize_positions(s))
        out.emplace_back(t.term, t.pos);
    return out;
}

TEST(TokenizerTest, EnglishWordsAreLowercased) {
    EXPECT_EQ(tokenize("Hello, World! 42"), (V{"hello", "world", "42"}));
    EXPECT_EQ(tokenize("don't-stop_now"), (V{"don", "t", "stop", "now"}));
}

TEST(TokenizerTest, ChineseBecomesBigrams) {
    EXPECT_EQ(tokenize("搜索引擎"), (V{"搜索", "索引", "引擎"}));
    EXPECT_EQ(tokenize("你好"), (V{"你好"}));
}

TEST(TokenizerTest, IsolatedCjkCharacterIsATerm) {
    EXPECT_EQ(tokenize("a中b"), (V{"a", "中", "b"}));
    EXPECT_EQ(tokenize("中"), (V{"中"}));
}

TEST(TokenizerTest, MixedScripts) {
    EXPECT_EQ(tokenize("Hello世界2024年"), (V{"hello", "世界", "2024", "年"}));
}

TEST(TokenizerTest, PunctuationBreaksCjkRuns) {
    EXPECT_EQ(tokenize("你好，世界"), (V{"你好", "世界"}));  // 不会产生 "好世"
}

TEST(TokenizerTest, FullwidthLettersAndDigitsAreFolded) {
    EXPECT_EQ(tokenize("ＡＢＣ１２３"), (V{"abc123"}));
}

TEST(TokenizerTest, AccentedAndNonLatinLettersAreFolded) {
    EXPECT_EQ(tokenize("CAFÉ"), (V{"café"}));
    EXPECT_EQ(tokenize("ПРИВЕТ мир"), (V{"привет", "мир"}));
}

TEST(TokenizerTest, SymbolsEmojiAndZeroWidthAreSeparators) {
    EXPECT_EQ(tokenize("hi😀there ©2024 a×b"), (V{"hi", "there", "2024", "a", "b"}));
    EXPECT_EQ(tokenize(std::string("a\xE2\x80\x8B") + "b"), (V{"a", "b"}));  // U+200B
}

TEST(TokenizerTest, OverlongTermsAreDropped) {
    EXPECT_EQ(tokenize(std::string(64, 'a') + " ok"), (V{std::string(64, 'a'), "ok"}));  // 恰好 64：保留
    EXPECT_EQ(tokenize(std::string(65, 'a') + " ok"), (V{"ok"}));                        // 65：丢弃
    EXPECT_EQ(tokenize(std::string(1000000, 'x')), V{});                                  // 巨大的词：不吃光内存
}

TEST(TokenizerTest, InvalidUtf8IsASeparator) {
    EXPECT_EQ(tokenize(std::string("ab\xFF") + "cd"), (V{"ab", "cd"}));
    EXPECT_EQ(tokenize("\xE4\xB8x"), (V{"x"}));                               // 被截断的汉字
    EXPECT_EQ(tokenize(std::string("a\xEF\xBF\xBD") + "b"), (V{"a", "b"}));  // U+FFFD
}

TEST(TokenizerTest, EmptyAndBlank) {
    EXPECT_TRUE(tokenize("").empty());
    EXPECT_TRUE(tokenize(" \n\t ").empty());
    EXPECT_TRUE(tokenize("!!! ... ???").empty());
}

TEST(TokenizerTest, RandomBytesNeverBreakTheInvariants) {
    // 性质测试：不管输入是什么垃圾，每个词都非空、不超长、且是合法 UTF-8
    uint32_t seed = 4242;
    std::string junk(100000, '\0');
    for (auto& c : junk) {
        seed = seed * 1664525u + 1013904223u;
        c = static_cast<char>(seed >> 24);
    }
    for (const std::string& t : tokenize(junk)) {
        EXPECT_FALSE(t.empty());
        EXPECT_LE(t.size(), mc::kMaxTermBytes);
        EXPECT_TRUE(mc::is_valid_utf8(t));
    }
}

TEST(TokenizerPositionsTest, WordsAreConsecutiveAndPunctuationTakesNoSlot) {
    EXPECT_EQ(TP("a b, c!"), (PV{{"a", 0}, {"b", 1}, {"c", 2}}));
}

TEST(TokenizerPositionsTest, CjkRunsAreContiguousAndFollowedByAGap) {
    EXPECT_EQ(TP("搜索引擎"), (PV{{"搜索", 0}, {"索引", 1}, {"引擎", 2}}));
    EXPECT_EQ(TP("东京都"), (PV{{"东京", 0}, {"京都", 1}}));
    EXPECT_EQ(TP("东京 京都"), (PV{{"东京", 0}, {"京都", 2}}));  // 两段汉字：不相邻
    EXPECT_EQ(TP("东京，京都"), (PV{{"东京", 0}, {"京都", 2}}));
    EXPECT_EQ(TP("hello世界world"), (PV{{"hello", 0}, {"世界", 1}, {"world", 3}}));
    EXPECT_EQ(TP("a中b"), (PV{{"a", 0}, {"中", 1}, {"b", 3}}));
    EXPECT_TRUE(TP("").empty());
}

TEST(TokenizerPositionsTest, PositionsMatchTokenizeAndStrictlyIncrease) {
    const char* pieces[] = {"东", "京", "都", " ", "，", "hello", "World", "a", "1", "😀", "\xFF", "é"};
    uint32_t seed = 99;
    for (int iter = 0; iter < 500; ++iter) {
        std::string s;
        seed = seed * 1664525u + 1013904223u;
        for (uint32_t i = 0, n = (seed >> 24) % 60; i < n; ++i) {
            seed = seed * 1664525u + 1013904223u;
            s += pieces[(seed >> 16) % 12];
        }
        const auto pos = mc::tokenize_positions(s);
        const auto terms = mc::tokenize(s);
        ASSERT_EQ(pos.size(), terms.size());
        for (size_t i = 0; i < pos.size(); ++i) {
            EXPECT_EQ(pos[i].term, terms[i]);
            if (i > 0) EXPECT_GT(pos[i].pos, pos[i - 1].pos);
        }
    }
}