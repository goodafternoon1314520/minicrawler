#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "search/tokenizer.h"
#include "text/charset.h"

using mc::tokenize;
using V = std::vector<std::string>;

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