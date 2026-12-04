#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "server/url_codec.h"

using mc::parse_query;
using mc::percent_decode;

TEST(UrlCodecTest, DecodesPercentAndPlus) {
    std::string out;
    ASSERT_TRUE(percent_decode("a%20b%2Fc%E4%B8%AD", false, &out));
    EXPECT_EQ(out, "a b/c\xE4\xB8\xAD");
    ASSERT_TRUE(percent_decode("a+b", true, &out));
    EXPECT_EQ(out, "a b");
    ASSERT_TRUE(percent_decode("a+b", false, &out));
    EXPECT_EQ(out, "a+b");  // 路径里的 '+' 就是加号
    ASSERT_TRUE(percent_decode("%41%4a%4A", false, &out));
    EXPECT_EQ(out, "AJJ");
    ASSERT_TRUE(percent_decode("", false, &out));
    EXPECT_EQ(out, "");
}

TEST(UrlCodecTest, RejectsBrokenEscapes) {
    std::string out;
    for (const char* bad : {"%", "%4", "%zz", "%4g", "a%", "100%"}) EXPECT_FALSE(percent_decode(bad, true, &out)) << bad;
}

TEST(UrlCodecTest, DecodedNulIsKept) {
    std::string out;
    ASSERT_TRUE(percent_decode("a%00b", false, &out));
    EXPECT_EQ(out, std::string("a\0b", 3));
}

TEST(UrlCodecTest, ParsesQueryStrings) {
    std::vector<mc::QueryParam> q;
    ASSERT_TRUE(parse_query("q=%E4%B8%AD&k=5&flag&&empty=&x=a+b", 32, &q));
    ASSERT_EQ(q.size(), 5u);
    EXPECT_EQ(q[0].key, "q");
    EXPECT_EQ(q[0].value, "\xE4\xB8\xAD");
    EXPECT_EQ(q[1].value, "5");
    EXPECT_EQ(q[2].key, "flag");
    EXPECT_EQ(q[2].value, "");
    EXPECT_EQ(q[3].key, "empty");
    EXPECT_EQ(q[3].value, "");
    EXPECT_EQ(q[4].value, "a b");
}

TEST(UrlCodecTest, QueryLimitsAndErrors) {
    std::vector<mc::QueryParam> q;
    EXPECT_TRUE(parse_query("", 4, &q));
    EXPECT_TRUE(q.empty());
    EXPECT_TRUE(parse_query("a=1&b=2&c=3&d=4", 4, &q));
    EXPECT_FALSE(parse_query("a=1&b=2&c=3&d=4&e=5", 4, &q));
    EXPECT_FALSE(parse_query("a=%zz", 4, &q));
    EXPECT_FALSE(parse_query("%zz=1", 4, &q));
}