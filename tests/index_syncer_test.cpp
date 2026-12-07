#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "search/index_dir.h"
#include "sync/document_source.h"
#include "sync/index_syncer.h"
#include "temp_dir.h"

using mc::IndexSyncer;
using mc::IndexWriter;
using mc::MemoryDocumentSource;
using mc::SyncOptions;
using mc::SyncReport;

namespace {

    constexpr auto npos = std::string::npos;

    struct Env {
        TempDir td;
        std::unique_ptr<IndexWriter> w;
        void open() {
            w.reset();  // 先释放目录锁
            std::string err;
            ASSERT_TRUE(IndexWriter::open(td.path, mc::WriterOptions(), &w, &err)) << err;
        }
        size_t total(const std::string& q) const { return w->snapshot()->search(q, 0, mc::QueryMode::kAnd, true).total; }
    };

    void fill(MemoryDocumentSource& src, int n) {
        for (int i = 0; i < n; ++i)
            src.upsert("u" + std::to_string(i), "t", "tok" + std::to_string(i) + " shared", 100 + i / 3);
    }

}  // namespace

TEST(WatermarkTest, ParseAndFormat) {
    auto p = mc::Watermark::parse("123:45");
    EXPECT_EQ(p.ts, 123);
    EXPECT_EQ(p.id, 45);
    EXPECT_EQ(p.str(), "123:45");
    EXPECT_EQ(mc::Watermark::parse("123").ts, 123);  // 旧格式：只有时间戳
    EXPECT_EQ(mc::Watermark::parse("123").id, 0);
    for (const char* bad : {"", "abc", "1:x", ":5", "1:", "-1:2", "99999999999999999999:1"}) {
        EXPECT_EQ(mc::Watermark::parse(bad).ts, 0) << bad;  // 解析不了就从头来：安全
        EXPECT_EQ(mc::Watermark::parse(bad).id, 0) << bad;
    }
}

TEST(SyncTest, InitialSyncCommitsPerBatchAndAQuietSystemProducesNothing) {
    Env e;
    e.open();
    MemoryDocumentSource src;
    fill(src, 7);
    SyncOptions so;
    so.batch = 3;
    IndexSyncer syncer(*e.w, src, so);
    SyncReport rep;
    std::string err;

    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;
    EXPECT_EQ(rep.fetched, 7u);
    EXPECT_EQ(rep.added, 7u);
    EXPECT_EQ(rep.commits, 3u);  // 3 + 3 + 1
    EXPECT_EQ(e.w->generation(), 3u);
    EXPECT_EQ(rep.watermark, "102:7");
    EXPECT_EQ(e.total("shared"), 7u);

    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;  // 什么都没变：不能再制造新的一代
    EXPECT_EQ(rep.fetched, 0u);
    EXPECT_EQ(rep.commits, 0u);
    EXPECT_EQ(e.w->generation(), 3u);

    e.open();  // 重启：水位线是持久的
    IndexSyncer again(*e.w, src, so);
    ASSERT_TRUE(again.sync_once(false, &rep, &err)) << err;
    EXPECT_EQ(rep.fetched, 0u);
    EXPECT_EQ(e.w->generation(), 3u);
    EXPECT_EQ(e.w->snapshot()->num_docs(), 7u);
}

TEST(SyncTest, RowsSharingASecondAreNeitherLostNorRepeatedAcrossBatches) {
    Env e;
    e.open();
    MemoryDocumentSource src;
    for (int i = 0; i < 5; ++i) src.upsert("u" + std::to_string(i), "t", "tok" + std::to_string(i), 100);  // 同一秒
    SyncOptions so;
    so.batch = 2;
    IndexSyncer syncer(*e.w, src, so);
    SyncReport rep;
    std::string err;
    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;
    EXPECT_EQ(rep.added, 5u);
    EXPECT_EQ(rep.replaced, 0u);  // 没有任何一行被重复读到
    EXPECT_EQ(e.w->snapshot()->num_docs(), 5u);
    EXPECT_EQ(rep.watermark, "100:5");

    src.upsert("late", "t", "tok-late", 100);  // 同一秒里后来的行，id 更大：下一轮能拿到
    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;
    EXPECT_EQ(rep.added, 1u);
    EXPECT_EQ(e.total("tok-late"), 1u);
}

TEST(SyncTest, UpdatesReplaceTheOldVersion) {
    Env e;
    e.open();
    MemoryDocumentSource src;
    fill(src, 4);
    IndexSyncer syncer(*e.w, src);
    SyncReport rep;
    std::string err;
    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;

    src.upsert("u2", "t", "rewritten shared", 500);  // 重新抓取：id 不变，时间更新
    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;
    EXPECT_EQ(rep.added, 1u);
    EXPECT_EQ(rep.replaced, 1u);
    EXPECT_EQ(e.total("rewritten"), 1u);
    EXPECT_EQ(e.total("tok2"), 0u);
    EXPECT_EQ(e.w->snapshot()->num_docs(), 4u);
}

TEST(SyncTest, AFailureMidwayKeepsTheCommittedBatchesAndResumes) {
    Env e;
    e.open();
    MemoryDocumentSource src;
    for (int i = 0; i < 6; ++i) src.upsert("u" + std::to_string(i), "t", "tok" + std::to_string(i), 100 + i);
    SyncOptions so;
    so.batch = 2;
    IndexSyncer syncer(*e.w, src, so);
    SyncReport rep;
    std::string err;

    src.fail_after_fetches = 1;  // 第二次读取就失败
    EXPECT_FALSE(syncer.sync_once(false, &rep, &err));
    EXPECT_NE(err.find("simulated"), npos) << err;
    EXPECT_EQ(e.w->generation(), 1u);  // 第一批已经提交
    EXPECT_EQ(e.w->watermark(), "101:2");
    EXPECT_EQ(e.w->snapshot()->num_docs(), 2u);

    e.open();  // 进程重启
    src.fail_after_fetches = -1;
    IndexSyncer resumed(*e.w, src, so);
    ASSERT_TRUE(resumed.sync_once(false, &rep, &err)) << err;
    EXPECT_EQ(rep.fetched, 4u);  // 只补剩下的，不重读前两行
    EXPECT_EQ(e.w->snapshot()->num_docs(), 6u);
}

TEST(SyncTest, ReconcileRemovesWhatTheSourceNoLongerHas) {
    Env e;
    e.open();
    MemoryDocumentSource src;
    fill(src, 6);
    IndexSyncer syncer(*e.w, src);
    SyncReport rep;
    std::string err;
    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;

    src.remove("u1");
    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;  // 不对账：看不到删除
    EXPECT_EQ(e.total("tok1"), 1u);
    ASSERT_TRUE(syncer.sync_once(true, &rep, &err)) << err;
    EXPECT_EQ(rep.removed, 1u);
    EXPECT_EQ(e.total("tok1"), 0u);
    EXPECT_EQ(e.w->snapshot()->num_docs(), 5u);
}

TEST(SyncTest, ReconcileRefusesMassDeletionAndNeverActsOnAFailedListing) {
    Env e;
    e.open();
    MemoryDocumentSource src;
    fill(src, 10);
    SyncOptions so;
    so.guard_min_docs = 5;
    so.max_delete_fraction = 0.5;
    IndexSyncer syncer(*e.w, src, so);
    SyncReport rep;
    std::string err;
    ASSERT_TRUE(syncer.sync_once(false, &rep, &err)) << err;

    src.fail_urls = true;  // 列表读不出来：什么都不能删
    EXPECT_FALSE(syncer.sync_once(true, &rep, &err));
    EXPECT_EQ(e.w->snapshot()->num_docs(), 10u);
    src.fail_urls = false;

    for (int i = 0; i < 8; ++i) src.remove("u" + std::to_string(i));  // 数据库"丢"了 8/10：超过上限，拒绝
    EXPECT_FALSE(syncer.sync_once(true, &rep, &err));
    EXPECT_NE(err.find("refusing"), npos) << err;
    EXPECT_EQ(e.w->snapshot()->num_docs(), 10u);

    for (int i = 0; i < 8; ++i) src.upsert("u" + std::to_string(i), "t", "tok" + std::to_string(i) + " shared", 100);  // 恢复
    for (int i = 0; i < 3; ++i) src.remove("u" + std::to_string(i));  // 正常的小规模删除：允许
    ASSERT_TRUE(syncer.sync_once(true, &rep, &err)) << err;
    EXPECT_EQ(rep.removed, 3u);
}