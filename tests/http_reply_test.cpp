#include <gtest/gtest.h>

#include <string>

#include "json_check.h"
#include "server/http_reply.h"
#include "server/json.h"

namespace {

    std::string J(const std::string& s) {
        std::string out;
        mc::json_escape_append(&out, s);
        return out;
    }
    constexpr auto npos = std::string::npos;

}  // namespace

TEST(JsonEscapeTest, EscapesSpecialCharacters) {
    EXPECT_EQ(J("a\"b"), "\"a\\\"b\"");
    EXPECT_EQ(J("a\\b"), "\"a\\\\b\"");
    EXPECT_EQ(J("a\nb\r\t"), "\"a\\nb\\r\\t\"");
    EXPECT_EQ(J(std::string("\x01", 1)), "\"\\u0001\"");
    EXPECT_EQ(J("\x7F"), "\"\\u007f\"");
    EXPECT_EQ(J(std::string("\0", 1)), "\"\\u0000\"");
}

TEST(JsonEscapeTest, MarkupCharactersAreEscapedSoTheResponseIsSafeInsideHtml) {
    EXPECT_EQ(J("<script>&"), "\"\\u003cscript\\u003e\\u0026\"");
    EXPECT_EQ(J("\xE2\x80\xA8"), "\"\\u2028\"");  // U+2028 / U+2029 在 JavaScript 里是行结束符
    EXPECT_EQ(J("\xE2\x80\xA9"), "\"\\u2029\"");
}

TEST(JsonEscapeTest, ValidUtf8PassesThrough) {
    EXPECT_EQ(J("中文"), "\"中文\"");
    EXPECT_EQ(J("\xF0\x9F\x98\x80"), "\"\xF0\x9F\x98\x80\"");  // 表情
}

TEST(JsonEscapeTest, InvalidUtf8BecomesReplacementEscapes) {
    EXPECT_EQ(J("\xFF"), "\"\\ufffd\"");
    EXPECT_EQ(J("\xE4\xB8"), "\"\\ufffd\\ufffd\"");          // 被截断的汉字：每个字节各一个
    EXPECT_EQ(J("\xC0\x80"), "\"\\ufffd\\ufffd\"");          // 过长编码
    EXPECT_EQ(J(std::string("a\xFF") + "b"), "\"a\\ufffdb\"");
}

TEST(JsonEscapeTest, AnyBytesProduceValidJson) {
    uint32_t seed = 7;
    for (int iter = 0; iter < 2000; ++iter) {
        std::string s;
        seed = seed * 1664525u + 1013904223u;
        for (uint32_t i = 0, n = (seed >> 24); i < n; ++i) {
            seed = seed * 1664525u + 1013904223u;
            s.push_back(static_cast<char>(seed >> 24));
        }
        ASSERT_TRUE(jsoncheck::is_valid_json(J(s)));
    }
}

TEST(HttpReplyTest, SerializesStatusLineHeadersAndBody) {
    mc::ServerResponse r;
    r.status = 404;
    r.body = "{}";
    r.headers.emplace_back("Retry-After", "1");
    const std::string out = mc::serialize_response(r, false);

    EXPECT_EQ(out.rfind("HTTP/1.1 404 Not Found\r\n", 0), 0u);
    for (const char* h : {"Content-Length: 2\r\n", "Connection: close\r\n", "Cache-Control: no-store\r\n",
                          "X-Content-Type-Options: nosniff\r\n", "Retry-After: 1\r\n",
                          "Content-Type: application/json; charset=utf-8\r\n"})
        EXPECT_NE(out.find(h), npos) << h;
    ASSERT_GE(out.size(), 6u);
    EXPECT_EQ(out.compare(out.size() - 6, 6, "\r\n\r\n{}"), 0);
}

TEST(HttpReplyTest, HeadKeepsContentLengthButDropsTheBody) {
    mc::ServerResponse r;
    r.body = "hello";
    const std::string out = mc::serialize_response(r, true);
    EXPECT_NE(out.find("Content-Length: 5\r\n"), npos);
    EXPECT_EQ(out.find("\r\n\r\n") + 4, out.size());  // 空行之后什么都没有
}

TEST(HttpReplyTest, HeaderInjectionIsNeutralized) {
    mc::ServerResponse r;
    r.headers.emplace_back("X-Test", "a\r\nX-Evil: 1");
    r.headers.emplace_back("Bad\r\nName", "v");
    r.content_type = "text/plain\r\nX-Evil2: 1";
    const std::string out = mc::serialize_response(r, false);
    EXPECT_EQ(out.find("\r\nX-Evil"), npos);
    EXPECT_EQ(out.find("\r\nName"), npos);
}

TEST(HttpReplyTest, ErrorResponsesAreJson) {
    const auto r = mc::error_response(431, "too \"big\"");
    EXPECT_EQ(r.status, 431);
    EXPECT_TRUE(jsoncheck::is_valid_json(r.body)) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"too \\\"big\\\"\"}");
}

TEST(HttpReplyTest, ReasonPhrases) {
    EXPECT_STREQ(mc::reason_phrase(200), "OK");
    EXPECT_STREQ(mc::reason_phrase(503), "Service Unavailable");
    EXPECT_STREQ(mc::reason_phrase(999), "Unknown");
}