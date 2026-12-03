#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "text/fingerprint.h"

using mc::hamming_distance;
using mc::simhash64;

namespace {

// 确定性的"随机"文本：随机字母组成的单词。不同种子的文本几乎没有共同的片段。
    std::vector<std::string> random_words(uint32_t seed, int n) {
        std::vector<std::string> words;
        for (int i = 0; i < n; ++i) {
            seed = seed * 1664525u + 1013904223u;
            const int len = 3 + static_cast<int>((seed >> 16) % 6);
            std::string w;
            for (int k = 0; k < len; ++k) {
                seed = seed * 1664525u + 1013904223u;
                w += static_cast<char>('a' + (seed >> 16) % 26);
            }
            words.push_back(w);
        }
        return words;
    }

    std::string join(const std::vector<std::string>& w) {
        std::string s;
        for (size_t i = 0; i < w.size(); ++i) {
            if (i) s += ' ';
            s += w[i];
        }
        return s;
    }

}  // namespace

TEST(FingerprintTest, Sha256KnownVectors) {
    EXPECT_EQ(mc::to_hex(mc::sha256_bytes("abc")),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(mc::to_hex(mc::sha256_bytes("")),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(mc::sha256_bytes("x").size(), 32u);
}

TEST(FingerprintTest, HammingAndBigEndian) {
    EXPECT_EQ(hamming_distance(0xFF, 0x0F), 4);
    EXPECT_EQ(hamming_distance(5, 5), 0);
    EXPECT_EQ(mc::u64_be(0x0102030405060708ULL), std::string("\x01\x02\x03\x04\x05\x06\x07\x08", 8));
}

TEST(FingerprintTest, IdenticalTextHasDistanceZero) {
    const std::string t = join(random_words(1, 200));
    EXPECT_EQ(hamming_distance(simhash64(t), simhash64(t)), 0);
}

TEST(FingerprintTest, OneChangedWordIsClose) {
    auto words = random_words(1, 250);
    const std::string a = join(words);
    words[100] = "zzzzzz";
    const std::string b = join(words);
    EXPECT_LE(hamming_distance(simhash64(a), simhash64(b)), 10);
}

TEST(FingerprintTest, UnrelatedTextsAreFarApart) {
    const int d = hamming_distance(simhash64(join(random_words(1, 250))), simhash64(join(random_words(2, 250))));
    EXPECT_GE(d, 14);  // 随机的 64 位之间平均相差 32 位
}

TEST(FingerprintTest, CaseAndWhitespaceAreNormalized) {
    EXPECT_EQ(simhash64("Hello World Hello World"), simhash64("hello world hello world"));
    EXPECT_EQ(simhash64("a b c d e f"), simhash64("a\nb\tc d e f"));
}

TEST(FingerprintTest, EdgeCases) {
    EXPECT_EQ(simhash64(""), 0u);
    EXPECT_NE(simhash64("ab"), 0u);                 // 比一个片段还短：整段当作一个片段
    EXPECT_EQ(simhash64("ab"), simhash64("ab"));    // 确定性
    EXPECT_EQ(simhash64("\xE4\xB8\xAD\xE6\x96\x87\xE4\xB8\xAD\xE6\x96\x87"),
              simhash64("\xE4\xB8\xAD\xE6\x96\x87\xE4\xB8\xAD\xE6\x96\x87"));  // 中文按字符而不是按字节切片
}