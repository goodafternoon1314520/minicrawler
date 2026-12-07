// 同步逻辑

#pragma once
#include <cstdint>
#include <string>

#include "search/index_dir.h"
#include "sync/document_source.h"

namespace mc {

// "ts:id"：已经索引了所有 (fetched_at, id) <= 这个值的行。旧格式（只有时间戳）按 id = 0 处理；解析不了就当作 0:0（全量重来，安全）
    struct Watermark {
        int64_t ts = 0, id = 0;
        static Watermark parse(const std::string& s);
        std::string str() const { return std::to_string(ts) + ":" + std::to_string(id); }
    };

    struct SyncOptions {
        size_t batch = 200;               // 每批行数；每批提交一次
        double max_delete_fraction = 0.5; // 对账时一次最多删多大比例……
        size_t guard_min_docs = 100;      // ……但删的不超过这么多篇时不检查
    };

    struct SyncReport {
        size_t fetched = 0, added = 0, replaced = 0, removed = 0, commits = 0;
        std::string watermark;
    };

    class IndexSyncer {
    public:
        IndexSyncer(IndexWriter& w, DocumentSource& src, SyncOptions opt = SyncOptions()) : w_(w), src_(src), opt_(opt) {}

        // 把数据源里水位线之后的行同步进索引，每批一次提交（水位线和文档在同一次提交里落盘）。
        // reconcile：之后再对比 URL 全集，把数据源里已经不存在的文档从索引里删掉。
        // 失败时已经提交的批次保留，下次从水位线接着做。
        bool sync_once(bool reconcile, SyncReport* rep, std::string* err);

    private:
        IndexWriter& w_;
        DocumentSource& src_;
        SyncOptions opt_;
    };

}  // namespace mc