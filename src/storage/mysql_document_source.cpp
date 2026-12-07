#include "storage/mysql_document_source.h"

#include <cstdlib>
#include <iostream>
#include <optional>

namespace mc {

    bool MysqlDocumentSource::ensure_connected(std::string* err) {
        if (connected_) return true;
        if (!db_.connect(cfg_, err)) return false;
        connected_ = true;
        ensure_index();
        return true;
    }

    void MysqlDocumentSource::ensure_index() {
        std::string err;
        auto rows = db_.query(
                "SELECT COUNT(*) FROM information_schema.statistics "
                "WHERE table_schema = DATABASE() AND table_name = 'documents' AND index_name = 'idx_fetched'",
                {}, &err);
        if (!rows || rows->empty() || (*rows)[0].cols[0] != "0") return;
        if (!db_.exec("ALTER TABLE documents ADD KEY idx_fetched (fetched_at, id)", &err))
            std::cerr << "[sync] warning: cannot create index idx_fetched, every sync will scan the whole table: " << err << "\n";
    }

    bool MysqlDocumentSource::fetch_after(int64_t ts, int64_t id, size_t limit, std::vector<SourceRow>* out,
                                          std::string* err) {
        // lag 和 limit 是我们自己的数字，不是用户输入，直接写进语句
        const std::string sql =
                "SELECT id, UNIX_TIMESTAMP(fetched_at), url, title, body_text FROM documents "
                "WHERE (fetched_at > FROM_UNIXTIME(?) OR (fetched_at = FROM_UNIXTIME(?) AND id > ?)) "
                "AND fetched_at <= NOW() - INTERVAL " + std::to_string(lag_) + " SECOND "
                                                                               "ORDER BY fetched_at, id LIMIT " + std::to_string(limit);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!ensure_connected(err)) return false;
            auto rows = db_.query(sql, {ts, ts, id}, err);
            if (rows) {
                out->clear();
                for (mc::Row& r : *rows) {
                    SourceRow s;
                    s.id = std::strtoll(r.cols[0].c_str(), nullptr, 10);
                    s.ts = std::strtoll(r.cols[1].c_str(), nullptr, 10);
                    s.url = std::move(r.cols[2]);
                    s.title = std::move(r.cols[3]);
                    s.text = std::move(r.cols[4]);
                    out->push_back(std::move(s));
                }
                return true;
            }
            connected_ = false;  // 查询失败：连接多半断了，重连再试一次
        }
        return false;
    }

    bool MysqlDocumentSource::for_each_url(const std::function<void(const std::string&)>& cb, std::string* err) {
        int64_t last = 0;
        while (true) {  // 分页：一次读出几百万个 URL 会撑爆内存
            auto rows = std::optional<std::vector<Row>>();
            for (int attempt = 0; attempt < 2 && !rows; ++attempt) {
                if (!ensure_connected(err)) return false;
                rows = db_.query("SELECT id, url FROM documents WHERE id > ? ORDER BY id LIMIT 1000", {last}, err);
                if (!rows) connected_ = false;
            }
            if (!rows) return false;
            if (rows->empty()) return true;
            for (const Row& r : *rows) {
                last = std::strtoll(r.cols[0].c_str(), nullptr, 10);
                cb(r.cols[1]);
            }
        }
    }

}  // namespace mc