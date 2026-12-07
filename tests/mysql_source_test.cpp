#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

#include "storage/document_store.h"
#include "storage/mysql_document_source.h"

namespace {

    class SrcTest : public ::testing::Test {
    protected:
        void SetUp() override {
            const char* name = std::getenv("MC_TEST_DB");
            if (!name) GTEST_SKIP() << "set MC_TEST_DB (e.g. minicrawler_test) to run MySQL tests";
            const std::string n = name;
            ASSERT_TRUE(n.size() > 5 && n.compare(n.size() - 5, 5, "_test") == 0) << "refusing to run on " << n;
            cfg = mc::DbConfig::from_env();
            cfg.database = n;
            std::string err;
            ASSERT_TRUE(db.connect(cfg, &err)) << err;
            ASSERT_TRUE(mc::ensure_document_schema(db, &err)) << err;
            ASSERT_TRUE(db.exec("TRUNCATE TABLE documents", &err)) << err;
            mc::MysqlDocumentSink sink(db);
            ASSERT_TRUE(sink.save({"http://a.com/1", 0, 200, "text/html", "<title>one</title><p>first</p>"}, &err)) << err;
            ASSERT_TRUE(sink.save({"http://a.com/2", 0, 200, "text/html", "<title>two</title><p>second</p>"}, &err)) << err;
        }
        mc::Db db;
        mc::DbConfig cfg;
    };

}  // namespace

TEST_F(SrcTest, ReadsRowsInOrderAndTheLagHidesRecentOnes) {
    std::vector<mc::SourceRow> rows;
    std::string err;
    mc::MysqlDocumentSource fresh(cfg, 0);
    ASSERT_TRUE(fresh.fetch_after(0, 0, 100, &rows, &err)) << err;
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_LT(rows[0].id, rows[1].id);
    EXPECT_EQ(rows[0].url, "http://a.com/1");
    EXPECT_EQ(rows[0].title, "one");
    EXPECT_GT(rows[0].ts, 0);

    ASSERT_TRUE(fresh.fetch_after(rows[0].ts, rows[0].id, 100, &rows, &err)) << err;  // 严格排在水位线之后
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].url, "http://a.com/2");
    ASSERT_TRUE(fresh.fetch_after(rows[0].ts, rows[0].id, 100, &rows, &err)) << err;
    EXPECT_TRUE(rows.empty());

    mc::MysqlDocumentSource lagged(cfg, 3600);  // 一小时以内写入的都先不要
    ASSERT_TRUE(lagged.fetch_after(0, 0, 100, &rows, &err)) << err;
    EXPECT_TRUE(rows.empty());
}

TEST_F(SrcTest, ListsUrlsAndCreatesTheIndex) {
    mc::MysqlDocumentSource src(cfg, 0);
    std::vector<std::string> urls;
    std::string err;
    ASSERT_TRUE(src.for_each_url([&](const std::string& u) { urls.push_back(u); }, &err)) << err;
    EXPECT_EQ(urls, (std::vector<std::string>{"http://a.com/1", "http://a.com/2"}));

    auto rows = db.query(
            "SELECT COUNT(*) FROM information_schema.statistics WHERE table_schema = DATABASE() "
            "AND table_name = 'documents' AND index_name = 'idx_fetched'",
            {}, &err);
    ASSERT_TRUE(rows) << err;
    EXPECT_EQ((*rows)[0].cols[0], "2");  // (fetched_at, id) 两列
}