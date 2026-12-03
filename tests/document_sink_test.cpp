// 需要MySQL，没配置MC_TEST_DB时自动跳过
#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

#include "storage/document_store.h"
#include "storage/mysql_db.h"
#include "text/charset.h"

namespace {

    class DocTest : public ::testing::Test {
    protected:
        void SetUp() override {
            const char* name = std::getenv("MC_TEST_DB");
            if (!name) GTEST_SKIP() << "set MC_TEST_DB (e.g. minicrawler_test) to run MySQL tests";
            std::string n = name;
            ASSERT_TRUE(n.size() > 5 && n.compare(n.size() - 5, 5, "_test") == 0)  // 会 TRUNCATE，只允许在 *_test 库上跑
                                                                                           << "refusing to run on a non-test database: " << n;

            auto cfg = mc::DbConfig::from_env();
            cfg.database = n;
            std::string err;
            ASSERT_TRUE(db.connect(cfg, &err)) << err;
            ASSERT_TRUE(mc::ensure_document_schema(db, &err)) << err;
            ASSERT_TRUE(db.exec("TRUNCATE TABLE documents", &err)) << err;
        }
        mc::Db db;
    };

}  // namespace

TEST_F(DocTest, SchemaIsIdempotent) {
    std::string err;
    EXPECT_TRUE(mc::ensure_document_schema(db, &err)) << err;
}

TEST_F(DocTest, GbkPageBecomesAUtf8Document) {
    if (!mc::charset_supported("gb18030")) GTEST_SKIP() << "iconv has no gb18030 on this machine";
    mc::MysqlDocumentSink sink(db);
    std::string err;
    mc::PageRecord p{"http://a.com/x", 1, 200, "text/html; charset=gbk",
                     "<html><head><title>\xD6\xD0\xCE\xC4</title></head><body><p>\xC4\xE3\xBA\xC3</p></body></html>"};
    ASSERT_TRUE(sink.save(p, &err)) << err;
    EXPECT_EQ(sink.saved(), 1u);

    auto rows = db.query(
            "SELECT title, body_text, charset, text_bytes, LENGTH(content_hash), LENGTH(simhash) "
            "FROM documents WHERE url = ?",
            {std::string("http://a.com/x")}, &err);
    ASSERT_TRUE(rows) << err;
    ASSERT_EQ(rows->size(), 1u);
    const auto& r = (*rows)[0].cols;
    EXPECT_EQ(r[0], "\xE4\xB8\xAD\xE6\x96\x87");
    EXPECT_EQ(r[1], "\xE4\xBD\xA0\xE5\xA5\xBD");
    EXPECT_EQ(r[2], "gb18030");
    EXPECT_EQ(r[3], "6");
    EXPECT_EQ(r[4], "32");
    EXPECT_EQ(r[5], "8");
}

TEST_F(DocTest, UpsertIsIdempotent) {
    mc::MysqlDocumentSink sink(db);
    std::string err;
    mc::PageRecord p{"http://a.com/x", 0, 200, "text/html", "<title>v1</title><p>one</p>"};
    ASSERT_TRUE(sink.save(p, &err)) << err;
    p.body = "<title>v2</title><p>two</p>";
    ASSERT_TRUE(sink.save(p, &err)) << err;  // 同一个 URL：更新，不是新增

    auto rows = db.query("SELECT COUNT(*), MAX(title), MAX(body_text) FROM documents", {}, &err);
    ASSERT_TRUE(rows) << err;
    EXPECT_EQ((*rows)[0].cols[0], "1");
    EXPECT_EQ((*rows)[0].cols[1], "v2");
    EXPECT_EQ((*rows)[0].cols[2], "two");
}

TEST_F(DocTest, NonHtmlAndNon200AreSkippedWithoutError) {
    mc::MysqlDocumentSink sink(db);
    std::string err;
    EXPECT_TRUE(sink.save({"http://a.com/i.png", 0, 200, "image/png", "\x89PNG"}, &err)) << err;
    EXPECT_TRUE(sink.save({"http://a.com/gone", 0, 404, "text/html", "<p>not found</p>"}, &err)) << err;
    EXPECT_EQ(sink.saved(), 0u);
    EXPECT_EQ(sink.skipped(), 2u);

    auto rows = db.query("SELECT COUNT(*) FROM documents", {}, &err);
    ASSERT_TRUE(rows) << err;
    EXPECT_EQ((*rows)[0].cols[0], "0");
}

TEST_F(DocTest, SameTextOnTwoUrlsSharesTheContentHash) {
    mc::MysqlDocumentSink sink(db);
    std::string err;
    ASSERT_TRUE(sink.save({"http://a.com/1", 0, 200, "text/html", "<p>same words</p>"}, &err)) << err;
    ASSERT_TRUE(sink.save({"http://a.com/2", 0, 200, "text/html", "<div>same words</div>"}, &err)) << err;

    auto rows = db.query("SELECT COUNT(*), COUNT(DISTINCT content_hash) FROM documents", {}, &err);
    ASSERT_TRUE(rows) << err;
    EXPECT_EQ((*rows)[0].cols[0], "2");
    EXPECT_EQ((*rows)[0].cols[1], "1");
}