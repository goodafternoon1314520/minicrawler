#include <gtest/gtest.h>

#include <string>

#include "text/charset.h"
#include "text/html_text.h"

using mc::decode_entities;
using mc::extract_text;

static std::string T(const std::string& html) { return extract_text(html).text; }
static std::string Title(const std::string& html) { return extract_text(html).title; }

TEST(HtmlTextTest, TitleIsDecodedAndNormalized) {
    auto r = extract_text("<html><head><title>  Hello &amp;\n World </title></head><body>x</body></html>");
    EXPECT_EQ(r.title, "Hello & World");
    EXPECT_EQ(r.text, "x");
}

TEST(HtmlTextTest, TitleFallsBackToTheFirstLine) {
    auto r = extract_text("<body><h1>Headline</h1><p>para</p></body>");
    EXPECT_EQ(r.title, "Headline");
    EXPECT_EQ(r.text, "Headline\npara");
}

TEST(HtmlTextTest, BlocksBecomeLines) {
    EXPECT_EQ(T("<p>one</p><p>two<br>three</p>"), "one\ntwo\nthree");
    EXPECT_EQ(T("<ul><li>a</li><li>b</li></ul>"), "a\nb");
}

TEST(HtmlTextTest, InlineTagsDoNotSplitWords) {
    EXPECT_EQ(T("hel<b>lo</b> wor<i>ld</i>"), "hello world");
}

TEST(HtmlTextTest, WhitespaceIsCollapsed) {
    EXPECT_EQ(T("  a \n\t b  "), "a b");
    EXPECT_EQ(T("a&nbsp;&nbsp;b"), "a b");
    EXPECT_EQ(T(std::string("a\xE3\x80\x80") + "b"), "a b");  // 全角空格
    EXPECT_EQ(T(std::string("a\0b", 3)), "a b");               // NUL 当作空白
}

TEST(HtmlTextTest, TableCellsAreSeparatedByASpace) {
    EXPECT_EQ(T("<table><tr><td>a</td><td>b</td></tr></table>"), "a b");
}

TEST(HtmlTextTest, ScriptStyleAndCommentsAreInvisible) {
    EXPECT_EQ(T("<script>var a=\"<p>no</p>\";</script><style>p{}</style><!-- <p>hidden</p> -->keep"), "keep");
    EXPECT_EQ(T("<SCRIPT>x</SCRIPT><P>y</P>"), "y");  // 标签名不区分大小写
}

TEST(HtmlTextTest, NoiseElementsAreRemovedIncludingNestedOnes) {
    EXPECT_EQ(T("<nav>a<nav>b</nav>c</nav>after"), "after");
    EXPECT_EQ(T("<p>x</p><footer>f</footer><aside>s</aside><button>b</button><select><option>o</option></select>"),
              "x");
    EXPECT_EQ(T("<nav><script>var s='<nav>';</script>menu</nav>after"), "after");  // 脚本里的 "<nav>" 不影响配平
}

TEST(HtmlTextTest, FormWrappersAreKept) {
    // ASP.NET 站点会用一个 <form> 包住整个页面；跳过它等于丢掉全部正文
    EXPECT_EQ(T("<form id=f><p>keep me</p><input type=text><button>go</button></form>"), "keep me");
}

TEST(HtmlTextTest, EntitiesAreDecodedButNeverBecomeMarkup) {
    EXPECT_EQ(T("&lt;script&gt;alert(1)&lt;/script&gt;"), "<script>alert(1)</script>");
    EXPECT_EQ(decode_entities("&lt;b&gt; &amp; &quot;q&quot; &#65;&#x42; &#x4e2d; &unknown; &amp"),
              "<b> & \"q\" AB \xE4\xB8\xAD &unknown; &amp");
}

TEST(HtmlTextTest, InvalidNumericEntitiesBecomeReplacementCharacters) {
    EXPECT_EQ(decode_entities("&#0;&#xD800;&#x110000;"), "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");
    EXPECT_EQ(decode_entities("&#;&#x;&#12a;"), "&#;&#x;&#12a;");  // 不是合法数字：原样保留
}

TEST(HtmlTextTest, LoneAngleBracketsAreText) {
    EXPECT_EQ(T("1 < 2 and 3 > 2"), "1 < 2 and 3 > 2");
}

TEST(HtmlTextTest, AttributeParsing) {
    EXPECT_EQ(T("<a title=\"x>y\">link</a>"), "link");   // 引号里的 '>' 不结束标签
    EXPECT_EQ(T("<p don't>text</p>"), "text");           // 不是紧跟 '=' 的撇号不算引号
}

TEST(HtmlTextTest, UnclosedTagsAreHarmless) {
    EXPECT_EQ(T("<p>a<div>b<span>c"), "a\nbc");
    EXPECT_EQ(T("<b>never closed"), "never closed");
}

TEST(HtmlTextTest, NonAsciiTextPassesThrough) {
    EXPECT_EQ(T("<p>\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C</p>"),
              "\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C");
}

TEST(HtmlTextTest, TextIsCappedOnACharacterBoundary) {
    mc::ExtractOptions o;
    o.max_text_bytes = 10;
    auto r = extract_text("<p>aaaa</p><p>bbbb</p><p>cccc</p>", o);
    EXPECT_EQ(r.text, "aaaa\nbbbb");
    EXPECT_TRUE(r.truncated);

    o.max_text_bytes = 7;  // 7 落在第三个汉字的中间
    r = extract_text("<p>\xE4\xB8\xAD\xE6\x96\x87\xE4\xB8\xAD\xE6\x96\x87</p>", o);
    EXPECT_EQ(r.text, "\xE4\xB8\xAD\xE6\x96\x87");
    EXPECT_TRUE(r.truncated);
}

TEST(HtmlTextTest, LongTitleIsCappedOnACharacterBoundary) {
    std::string zh;
    for (int i = 0; i < 400; ++i) zh += "\xE4\xB8\xAD";
    auto r = extract_text("<title>" + zh + "</title><p>x</p>");
    EXPECT_LE(r.title.size(), 500u);
    EXPECT_EQ(r.title.size() % 3, 0u);
    EXPECT_TRUE(mc::is_valid_utf8(r.title));
}

TEST(HtmlTextTest, MillionsOfNestedTagsDoNotOverflowTheStack) {
    std::string html;
    for (int i = 0; i < 200000; ++i) html += "<div>";
    html += "x";
    EXPECT_EQ(T(html), "x");
}

TEST(HtmlTextTest, RandomMarkupSoupNeverHangsAndStaysValidUtf8) {
    // 确定性的"模糊测试"：用一组容易让扫描器出错的片段随机拼接
    const char* pieces[] = {"<", ">", "/", "\"", "'", "=", "&", "#", ";", "!", "-->", "<!--", "<p>", "</p>",
                            "<script>", "</script", "<nav>", "</nav>", "<title>", "</title", "&amp;", "&#x",
                            "&#1114112;", " ", "\n", "a", "b", "<a href=\"", "<br/>", "<?xml", "<!DOCTYPE", "<td>"};
    const size_t np = sizeof pieces / sizeof pieces[0];
    uint32_t seed = 2024;
    for (int iter = 0; iter < 3000; ++iter) {
        std::string html;
        seed = seed * 1664525u + 1013904223u;
        const int len = static_cast<int>(seed >> 24) + 1;
        for (int k = 0; k < len; ++k) {
            seed = seed * 1664525u + 1013904223u;
            html += pieces[(seed >> 16) % np];
        }
        auto r = extract_text(html);
        ASSERT_TRUE(mc::is_valid_utf8(r.text)) << html;
        ASSERT_TRUE(mc::is_valid_utf8(r.title)) << html;
    }
}