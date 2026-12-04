#include <gtest/gtest.h>

#include <string>

#include "server/http_parser.h"

using mc::ParseLimits;
using mc::ParseResult;
using mc::ParseStatus;
using mc::parse_http_request;

namespace {
    ParseResult P(const std::string& raw) { return parse_http_request(raw); }
    constexpr auto npos = std::string::npos;
}  // namespace

TEST(HttpParserTest, ParsesASimpleRequest) {
    const std::string raw =
            "GET /search?q=%E4%B8%AD+x&k=3 HTTP/1.1\r\nHost: example.com\r\nUser-Agent:   curl/8  \r\n"
            "Accept: a\r\nAccept:b\r\n\r\n";
    auto r = P(raw);
    ASSERT_EQ(r.status, ParseStatus::kOk) << r.error;
    EXPECT_EQ(r.request.method, "GET");
    EXPECT_EQ(r.request.path, "/search");
    EXPECT_EQ(r.request.target, "/search?q=%E4%B8%AD+x&k=3");
    EXPECT_EQ(r.request.minor_version, 1);
    ASSERT_NE(r.request.param("q"), nullptr);
    EXPECT_EQ(*r.request.param("q"), "\xE4\xB8\xAD x");
    EXPECT_EQ(*r.request.param("k"), "3");
    EXPECT_EQ(r.request.param("none"), nullptr);
    EXPECT_EQ(r.request.headers.at("host"), "example.com");
    EXPECT_EQ(r.request.headers.at("user-agent"), "curl/8");  // 首尾空白被去掉，键小写
    EXPECT_EQ(r.request.headers.at("accept"), "a, b");        // 重复的头合并
    EXPECT_EQ(r.consumed, raw.size());
}

TEST(HttpParserTest, Http10AndNoHeaders) {
    auto r = P("GET /health HTTP/1.0\r\n\r\n");
    ASSERT_EQ(r.status, ParseStatus::kOk) << r.error;
    EXPECT_EQ(r.request.minor_version, 0);
    EXPECT_TRUE(r.request.headers.empty());
}

TEST(HttpParserTest, ConsumedStopsAtTheEndOfTheHeaders) {
    const std::string first = "GET / HTTP/1.1\r\n\r\n";
    auto r = P(first + "GET /x HTTP/1.1\r\n\r\n");
    ASSERT_EQ(r.status, ParseStatus::kOk);
    EXPECT_EQ(r.consumed, first.size());
}

TEST(HttpParserTest, EveryProperPrefixNeedsMoreAndByteAtATimeAgrees) {
    const std::string raw = "GET /search?q=a%20b HTTP/1.1\r\nHost: x\r\nAccept: */*\r\n\r\n";
    for (size_t n = 0; n < raw.size(); ++n) EXPECT_EQ(P(raw.substr(0, n)).status, ParseStatus::kNeedMore) << n;

    std::string buf;
    ParseResult last;
    for (char c : raw) {  // 喂一个字节、解析一次，直到完成
        buf.push_back(c);
        last = P(buf);
        if (last.status != ParseStatus::kNeedMore) break;
    }
    ASSERT_EQ(last.status, ParseStatus::kOk);
    EXPECT_EQ(last.consumed, raw.size());
    EXPECT_EQ(*last.request.param("q"), "a b");
}

TEST(HttpParserTest, RawUtf8InTheTargetIsAcceptedAsData) {
    auto r = P("GET /search?q=\xE6\x90\x9C\xE7\xB4\xA2 HTTP/1.1\r\n\r\n");  // curl 会直接发原始 UTF-8
    ASSERT_EQ(r.status, ParseStatus::kOk) << r.error;
    EXPECT_EQ(*r.request.param("q"), "\xE6\x90\x9C\xE7\xB4\xA2");
}

TEST(HttpParserTest, RejectsMalformedRequests) {
    struct Bad {
        const char* raw;
        int status;
    };
    const Bad cases[] = {
            {"\r\n\r\n", 400},                                                // 空请求行
            {"get / HTTP/1.1\r\n\r\n", 400},                                  // 方法必须是大写字母
            {"GET  / HTTP/1.1\r\n\r\n", 400},                                 // 多余的空格
            {"GET / HTTP/1.1 extra\r\n\r\n", 400},
            {"GET /\r\n\r\n", 400},                                           // 没有版本
            {"GET / http/1.1\r\n\r\n", 400},                                  // 版本必须是大写的 HTTP/
            {"GET index.html HTTP/1.1\r\n\r\n", 400},                         // 不是 origin-form
            {"GET * HTTP/1.1\r\n\r\n", 400},
            {"GET /a\x01" "b HTTP/1.1\r\n\r\n", 400},                         // 目标里的控制字符
            {"GET /a b HTTP/1.1\r\n\r\n", 400},                               // 目标里的空格
            {"GET / HTTP/1.1\nHost: x\r\n\r\n", 400},                         // 裸 LF
            {"GET / HTTP/1.1\r\nHost: x\n\r\n", 400},
            {"GET / HTTP/1.1\r\nHost: x\rX\r\n\r\n", 400},                    // 裸 CR
            {"GET / HTTP/1.1\r\n folded\r\n\r\n", 400},                       // 行折叠
            {"GET / HTTP/1.1\r\nHost : x\r\n\r\n", 400},                      // 冒号前的空格
            {"GET / HTTP/1.1\r\nNoColon\r\n\r\n", 400},
            {"GET / HTTP/1.1\r\n: empty-name\r\n\r\n", 400},
            {"GET / HTTP/1.1\r\nBad Name: x\r\n\r\n", 400},
            {"GET / HTTP/1.1\r\nX: a\x01" "b\r\n\r\n", 400},                  // 头值里的控制字符
            {"GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", 400},
            {"GET / HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello", 400},        // 带请求体
            {"GET /%zz HTTP/1.1\r\n\r\n", 400},
            {"GET /a%00b HTTP/1.1\r\n\r\n", 400},                             // 路径里的 NUL
            {"GET /?q=%zz HTTP/1.1\r\n\r\n", 400},
            {"GET / HTTP/2.0\r\n\r\n", 505},
            {"GET / HTTP/1.9\r\n\r\n", 505},
    };
    for (const Bad& c : cases) {
        auto r = P(c.raw);
        ASSERT_EQ(r.status, ParseStatus::kError) << c.raw;
        EXPECT_EQ(r.error_status, c.status) << c.raw << " -> " << r.error;
        EXPECT_FALSE(r.error.empty());
    }
}

TEST(HttpParserTest, ContentLengthZeroIsFine) {
    EXPECT_EQ(P("GET / HTTP/1.1\r\nContent-Length: 0\r\n\r\n").status, ParseStatus::kOk);
}

TEST(HttpParserTest, PathDecodingKeepsPlusAndHeaderTabsAreFine) {
    auto r = P("GET /a+b%20c?x=a+b HTTP/1.1\r\nX-T: a\tb\r\n\r\n");
    ASSERT_EQ(r.status, ParseStatus::kOk) << r.error;
    EXPECT_EQ(r.request.path, "/a+b c");          // 路径里的 '+' 就是加号
    EXPECT_EQ(*r.request.param("x"), "a b");      // 查询串里的 '+' 是空格
    EXPECT_EQ(r.request.headers.at("x-t"), "a\tb");
    EXPECT_EQ(P("GET / HTTP/1.1\r\nX: a\x7F" "b\r\n\r\n").status, ParseStatus::kError);  // DEL 不允许
}

TEST(HttpParserTest, DuplicateParametersTakeTheFirst) {
    auto r = P("GET /s?q=1&q=2 HTTP/1.1\r\n\r\n");
    ASSERT_EQ(r.status, ParseStatus::kOk);
    EXPECT_EQ(*r.request.param("q"), "1");
}

TEST(HttpParserTest, LimitsAreEnforcedAsSoonAsPossible) {
    ParseLimits lim;
    lim.max_headers = 3;
    lim.max_header_bytes = 200;
    lim.max_request_line = 40;
    lim.max_query_params = 2;

    // 请求行太长：还没收到换行就已经可以报告
    auto r = parse_http_request("GET /" + std::string(60, 'a'), lim);
    EXPECT_EQ(r.status, ParseStatus::kError);
    EXPECT_EQ(r.error_status, 414);
    r = parse_http_request("GET /" + std::string(60, 'a') + " HTTP/1.1\r\n\r\n", lim);  // 换行收到了，但行太长
    EXPECT_EQ(r.error_status, 414);

    // 头太多
    r = parse_http_request("GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\nC: 3\r\nD: 4\r\n\r\n", lim);
    EXPECT_EQ(r.status, ParseStatus::kError);
    EXPECT_EQ(r.error_status, 431);

    // 头部总字节太多：没收完就报告，收完了也报告
    r = parse_http_request("GET / HTTP/1.1\r\nX: " + std::string(300, 'a'), lim);
    EXPECT_EQ(r.error_status, 431);
    r = parse_http_request("GET / HTTP/1.1\r\nX: " + std::string(250, 'a') + "\r\n\r\n", lim);
    EXPECT_EQ(r.error_status, 431);

    // 查询参数太多
    r = parse_http_request("GET /?a=1&b=2&c=3 HTTP/1.1\r\n\r\n", lim);
    EXPECT_EQ(r.error_status, 400);
    EXPECT_EQ(parse_http_request("GET /?a=1&b=2 HTTP/1.1\r\n\r\n", lim).status, ParseStatus::kOk);
}

TEST(HttpParserTest, RandomInputKeepsTheContract) {
    // 确定性的"模糊测试"：用容易让解析器出错的片段随机拼接，检查返回值始终满足约定
    const char* pieces[] = {"GET ", "POST ", "/", "/search", "?q=", "&", "%", "%41", "%zz", " ", "HTTP/1.1",
                            "HTTP/1.0", "\r\n", "\r\n\r\n", "\n", "\r", ":", "Host", "X", "\t", "\x01", "\xFF",
                            "a", "1", "=", "+", "#"};
    const size_t np = sizeof pieces / sizeof pieces[0];
    uint32_t seed = 2025;
    for (int iter = 0; iter < 5000; ++iter) {
        std::string s;
        seed = seed * 1664525u + 1013904223u;
        const uint32_t n = (seed >> 24) % 40;
        for (uint32_t k = 0; k < n; ++k) {
            seed = seed * 1664525u + 1013904223u;
            s += pieces[(seed >> 16) % np];
        }
        auto r = P(s);
        if (r.status == ParseStatus::kOk) {
            EXPECT_LE(r.consumed, s.size());
            EXPECT_FALSE(r.request.method.empty());
            ASSERT_FALSE(r.request.path.empty());
            EXPECT_EQ(r.request.path[0], '/');
        } else if (r.status == ParseStatus::kError) {
            EXPECT_TRUE(r.error_status == 400 || r.error_status == 414 || r.error_status == 431 ||
                        r.error_status == 505)
                                << r.error_status;
        }
    }
}