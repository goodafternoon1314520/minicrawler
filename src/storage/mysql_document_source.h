#pragma once
#include "storage/mysql_db.h"
#include "sync/document_source.h"

namespace mc {

// 从 documents 表读。连接是第一次用到时才建的，断了会重连一次。
// lag_sec：只返回 fetched_at <= NOW() - lag 的行（让最近这几秒内还在写入的行先沉淀下来）。
    class MysqlDocumentSource : public DocumentSource {
    public:
        MysqlDocumentSource(DbConfig cfg, int lag_sec) : cfg_(std::move(cfg)), lag_(lag_sec < 0 ? 0 : lag_sec) {}
        bool fetch_after(int64_t ts, int64_t id, size_t limit, std::vector<SourceRow>* out, std::string* err) override;
        bool for_each_url(const std::function<void(const std::string&)>& cb, std::string* err) override;

    private:
        bool ensure_connected(std::string* err);
        void ensure_index();  // 没有 (fetched_at, id) 索引就补上：否则每轮同步都是全表扫描

        DbConfig cfg_;
        int lag_;
        Db db_;
        bool connected_ = false;
    };

}  // namespace mc