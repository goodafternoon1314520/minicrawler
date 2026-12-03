#include <gtest/gtest.h>

#include <string>

#include "text/charset.h"
#include "text/document.h"

TEST(DocumentTest, GbkPageEndToEnd) {
    if (!mc::charset_supported("gb18030")) GTEST_SKIP() << "iconv has no gb18030 on this machine";
    // <title>中文</title> ... <p>你好</p>，全部是 GBK 字节
    const std::string html =
            "<html><head><meta charset=\"gbk\"><title>\xD6\xD0\xCE\xC4</title></head>"
            "<body><nav>nav</nav><p>\xC4\xE3\xBA\xC3</p></body></html>";

    auto d = mc::build_document("text/html", html);
    EXPECT_EQ(d.charset, "gb18030");
    EXPECT_EQ(d.charset_source, "meta");
    EXPECT_TRUE(d.charset_supported);
    EXPECT_EQ(d.title, "\xE4\xB8\xAD\xE6\x96\x87");
    EXPECT_EQ(d.text, "\xE4\xBD\xA0\xE5\xA5\xBD");
    EXPECT_EQ(d.content_hash.size(), 32u);
}

TEST(DocumentTest, WrongHeaderProducesReplacementCharactersNotCrashes) {
    if (!mc::charset_supported("gb18030")) GTEST_SKIP();
    // 头里错写成 utf-8：和浏览器一样信头，出现乱码，但输出仍然是合法 UTF-8
    auto d = mc::build_document("text/html; charset=utf-8", "<p>\xC4\xE3\xBA\xC3</p>");
    EXPECT_EQ(d.charset_source, "header");
    EXPECT_TRUE(mc::is_valid_utf8(d.text));
    EXPECT_NE(d.text.find("\xEF\xBF\xBD"), std::string::npos);
}

TEST(DocumentTest, SameTextSameHashDifferentTextDifferentHash) {
    auto a = mc::build_document("text/html", "<p>hello</p>");
    auto b = mc::build_document("text/html", "<div>hello</div>");  // 标记不同，文字相同
    auto c = mc::build_document("text/html", "<p>world</p>");
    EXPECT_EQ(a.content_hash, b.content_hash);
    EXPECT_NE(a.content_hash, c.content_hash);
}

TEST(DocumentTest, LooksLikeHtml) {
    EXPECT_TRUE(mc::looks_like_html("text/html"));
    EXPECT_TRUE(mc::looks_like_html("Text/HTML; charset=GBK"));
    EXPECT_TRUE(mc::looks_like_html("application/xhtml+xml"));
    EXPECT_FALSE(mc::looks_like_html("image/png"));
    EXPECT_FALSE(mc::looks_like_html(""));
}