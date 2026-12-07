#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "json_check.h"
#include "search/index.h"
#include "search/text_source.h"
#include "server/http_parser.h"
#include "server/search_api.h"
#include "search/bytes.h"
#include "fake_searchable.h"

namespace {

    constexpr auto npos = std::string::npos;

    mc::HttpRequest req(const std::string& target) {
        auto r = mc::parse_http_request("GET " + target + " HTTP/1.1\r\n\r\n");
        EXPECT_EQ(r.status, mc::ParseStatus::kOk) << r.error;
        return r.request;
    }

    struct Fixture {
        mc::Index idx;
        mc::MapTextSource texts;
        Fixture() {
            idx.add("http://a.com/1", "Hello world", "hello world about search engines");
            idx.add("http://a.com/2", "<script>alert(\"x\")</script>", "hello again <b>bold</b> text");
            idx.add("http://a.com/3", std::string("bad\xFF") + "title", "no text stored for this one");
            texts.add("http://a.com/1", "hello world about search engines");
            texts.add("http://a.com/2", "hello again <b>bold</b> text");
            // 第 3 篇故意没有登记正文
        }
    };

    // （放进匿名命名空间）手工拼一个没有位置信息的版本 1 索引：两篇文档 "inverted index" 和 "index inverted"
    static mc::Index v1_index() {
        mc::ByteWriter w;
        w.bytes(std::string_view("MCIX", 4));
        w.u32(1);
        w.varint(2);
        w.str("a"); w.str(""); w.varint(2);
        w.str("b"); w.str(""); w.varint(2);
        w.varint(2);
        w.str("index");    w.varint(2); w.varint(0); w.varint(1); w.varint(1); w.varint(1);
        w.str("inverted"); w.varint(2); w.varint(0); w.varint(1); w.varint(1); w.varint(1);
        const std::string body = w.take();
        mc::ByteWriter all;
        all.bytes(body);
        all.u64(mc::fnv1a64(body));
        mc::Index idx;
        std::string err;
        EXPECT_TRUE(mc::Index::deserialize(all.take(), &idx, &err)) << err;
        return idx;
    }

}  // namespace

TEST(SearchApiParamsTest, Defaults) {
    mc::SearchParams p;
    std::string err;
    ASSERT_TRUE(mc::parse_search_params(req("/search?q=hello"), mc::ApiLimits(), &p, &err)) << err;
    EXPECT_EQ(p.q, "hello");
    EXPECT_EQ(p.k, 10u);
    EXPECT_EQ(p.mode, mc::QueryMode::kAnd);
    EXPECT_TRUE(p.snippets);
}

TEST(SearchApiParamsTest, ValidOverrides) {
    mc::SearchParams p;
    std::string err;
    ASSERT_TRUE(mc::parse_search_params(req("/search?q=a+b&k=50&mode=or&snippets=0"), mc::ApiLimits(), &p, &err)) << err;
    EXPECT_EQ(p.q, "a b");
    EXPECT_EQ(p.k, 50u);
    EXPECT_EQ(p.mode, mc::QueryMode::kOr);
    EXPECT_FALSE(p.snippets);
}

TEST(SearchApiParamsTest, RejectsBadValuesWithoutEchoingInput) {
    const char* bad[] = {"/search",
                         "/search?q=",
                         "/search?q=x&k=0",
                         "/search?q=x&k=51",
                         "/search?q=x&k=abc",
                         "/search?q=x&k=1234567",
                         "/search?q=x&k=-1",
                         "/search?q=x&mode=%3Cscript%3Exor",
                         "/search?q=x&snippets=2"};
    for (const char* t : bad) {
        mc::SearchParams p;
        std::string err;
        EXPECT_FALSE(mc::parse_search_params(req(t), mc::ApiLimits(), &p, &err)) << t;
        EXPECT_FALSE(err.empty()) << t;
        EXPECT_EQ(err.find("script"), npos) << err;  // 错误信息里不能出现用户输入
    }
}

TEST(SearchApiParamsTest, QueryLengthLimit) {
    mc::ApiLimits lim;
    lim.max_query_bytes = 10;
    mc::SearchParams p;
    std::string err;
    EXPECT_TRUE(mc::parse_search_params(req("/search?q=" + std::string(10, 'a')), lim, &p, &err)) << err;
    EXPECT_FALSE(mc::parse_search_params(req("/search?q=" + std::string(11, 'a')), lim, &p, &err));
}

TEST(SearchApiRenderTest, ProducesValidJsonWithHighlightedSnippets) {
    Fixture f;
    mc::SearchParams p;
    p.q = "hello";
    uint64_t took = 12345;
    const std::string json = mc::render_search_json(f.idx, &f.texts, p, mc::ApiLimits(), &took);

    ASSERT_TRUE(jsoncheck::is_valid_json(json)) << json;
    EXPECT_NE(json.find("\"query\":\"hello\""), npos);
    EXPECT_NE(json.find("\"mode\":\"and\""), npos);
    EXPECT_NE(json.find("\"total\":2"), npos);
    EXPECT_NE(json.find("\"rank\":1"), npos);
    EXPECT_NE(json.find("http://a.com/1"), npos);
    EXPECT_NE(json.find("[\"hello\",1]"), npos);  // 命中的词作为单独的片段，标记为 1
    EXPECT_NE(took, 12345u);                      // took_us 被写入了（哪怕是 0）
}

TEST(SearchApiRenderTest, UntrustedTextIsEscaped) {
    Fixture f;
    mc::SearchParams p;
    p.q = "hello";
    const std::string json = mc::render_search_json(f.idx, &f.texts, p, mc::ApiLimits(), nullptr);

    EXPECT_EQ(json.find("<script>"), npos);  // 标题里的标签被转义
    EXPECT_EQ(json.find("<b>"), npos);       // 摘要里的标签也一样
    EXPECT_NE(json.find("\\u003cscript\\u003e"), npos);
    EXPECT_NE(json.find("\\u003cb\\u003e"), npos);
}

TEST(SearchApiRenderTest, InvalidUtf8InTitlesBecomesAnEscape) {
    Fixture f;
    mc::SearchParams p;
    p.q = "title";
    const std::string json = mc::render_search_json(f.idx, &f.texts, p, mc::ApiLimits(), nullptr);
    ASSERT_TRUE(jsoncheck::is_valid_json(json)) << json;
    EXPECT_NE(json.find("bad\\ufffdtitle"), npos);
}

TEST(SearchApiRenderTest, MissingTextGivesNullAndNoTextSourceGivesNoField) {
    Fixture f;
    mc::SearchParams p;
    p.q = "title";
    std::string json = mc::render_search_json(f.idx, &f.texts, p, mc::ApiLimits(), nullptr);
    EXPECT_NE(json.find("\"snippet\":null"), npos);  // 第 3 篇没有正文

    json = mc::render_search_json(f.idx, nullptr, p, mc::ApiLimits(), nullptr);
    EXPECT_EQ(json.find("snippet"), npos);
    ASSERT_TRUE(jsoncheck::is_valid_json(json));

    p.snippets = false;
    json = mc::render_search_json(f.idx, &f.texts, p, mc::ApiLimits(), nullptr);
    EXPECT_EQ(json.find("snippet"), npos);
}

TEST(SearchApiRenderTest, QueryIsEchoedSafely) {
    Fixture f;
    mc::SearchParams p;
    p.q = "a\"b\\c<d>\n";
    const std::string json = mc::render_search_json(f.idx, &f.texts, p, mc::ApiLimits(), nullptr);
    ASSERT_TRUE(jsoncheck::is_valid_json(json)) << json;
    EXPECT_NE(json.find("\"query\":\"a\\\"b\\\\c\\u003cd\\u003e\\n\""), npos);
    EXPECT_NE(json.find("\"total\":0"), npos);
    EXPECT_NE(json.find("\"results\":[]"), npos);
}

TEST(SearchApiRenderTest, KLimitsTheResultsButNotTheTotal) {
    Fixture f;
    mc::SearchParams p;
    p.q = "hello";
    p.k = 1;
    const std::string json = mc::render_search_json(f.idx, &f.texts, p, mc::ApiLimits(), nullptr);
    EXPECT_NE(json.find("\"total\":2"), npos);
    EXPECT_NE(json.find("\"rank\":1"), npos);
    EXPECT_EQ(json.find("\"rank\":2"), npos);
}

TEST(SearchApiParamsTest, ProxParameter) {
    mc::SearchParams p;
    std::string err;
    EXPECT_TRUE(mc::parse_search_params(req("/search?q=x"), mc::ApiLimits(), &p, &err));
    EXPECT_TRUE(p.proximity);
    ASSERT_TRUE(mc::parse_search_params(req("/search?q=x&prox=0"), mc::ApiLimits(), &p, &err)) << err;
    EXPECT_FALSE(p.proximity);
    EXPECT_FALSE(mc::parse_search_params(req("/search?q=x&prox=maybe"), mc::ApiLimits(), &p, &err));
    EXPECT_EQ(err.find("maybe"), npos);  // 不回显用户的输入
}

TEST(SearchApiRenderTest, PhraseQueriesWorkAndWarnOnlyForIndexesWithoutPositions) {
    Fixture f;
    mc::SearchParams p;
    p.q = "\"hello world\"";
    std::string json = mc::render_search_json(f.idx, &f.texts, p, mc::ApiLimits(), nullptr);
    ASSERT_TRUE(jsoncheck::is_valid_json(json)) << json;
    EXPECT_NE(json.find("\"total\":1"), npos);
    EXPECT_EQ(json.find("warning"), npos);

    const mc::Index old = v1_index();
    p.q = "\"inverted index\"";
    json = mc::render_search_json(old, nullptr, p, mc::ApiLimits(), nullptr);
    ASSERT_TRUE(jsoncheck::is_valid_json(json)) << json;
    EXPECT_NE(json.find("\"warning\":"), npos);
    EXPECT_NE(json.find("\"total\":2"), npos);

    p.q = "inverted index";  // 没有引号：不需要位置信息，也就没有警告
    json = mc::render_search_json(old, nullptr, p, mc::ApiLimits(), nullptr);
    EXPECT_EQ(json.find("warning"), npos);
}

TEST(SearchApiParamsTest, FoldParameter) {
    mc::SearchParams p;
    std::string err;
    ASSERT_TRUE(mc::parse_search_params(req("/search?q=x"), mc::ApiLimits(), &p, &err));
    EXPECT_TRUE(p.fold);
    ASSERT_TRUE(mc::parse_search_params(req("/search?q=x&fold=0"), mc::ApiLimits(), &p, &err)) << err;
    EXPECT_FALSE(p.fold);
    EXPECT_FALSE(mc::parse_search_params(req("/search?q=x&fold=yes"), mc::ApiLimits(), &p, &err));
    EXPECT_EQ(err.find("yes"), npos);
}

TEST(SearchApiRenderTest, NearDuplicatesAreFoldedUnderTheTopRankedCopy) {
    FakeSearchable s;
    const uint64_t A = 0x0123456789ABCDEFULL;
    s.add("http://x/a", A, "Original");
    s.add("http://x/b", A ^ 0x1, "Copy");
    s.add("http://x/c", ~A, "Other");
    s.canned = {{0, 3.0}, {1, 2.0}, {2, 1.0}};

    mc::SearchParams p;
    p.q = "anything";
    p.k = 2;
    p.snippets = false;
    std::string json = mc::render_search_json(s, nullptr, p, mc::ApiLimits(), nullptr);
    ASSERT_TRUE(jsoncheck::is_valid_json(json)) << json;
    EXPECT_NE(json.find("\"total\":3"), npos);  // total 是折叠之前的文档数
    EXPECT_NE(json.find("\"folded\":1"), npos);
    EXPECT_NE(json.find("\"duplicates\":1"), npos);
    EXPECT_NE(json.find("\"duplicate_urls\":[\"http://x/b\"]"), npos);
    EXPECT_NE(json.find("http://x/c"), npos);   // 折叠之后空出来的位置由后面的结果补上
    EXPECT_EQ(json.find("\"rank\":3"), npos);

    p.fold = false;
    p.k = 3;
    json = mc::render_search_json(s, nullptr, p, mc::ApiLimits(), nullptr);
    ASSERT_TRUE(jsoncheck::is_valid_json(json)) << json;
    EXPECT_EQ(json.find("duplicates"), npos);
    EXPECT_EQ(json.find("folded"), npos);
    EXPECT_NE(json.find("\"rank\":3"), npos);
}