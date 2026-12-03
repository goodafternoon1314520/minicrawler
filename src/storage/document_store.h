// 存储

#pragma once
#include <string>

#include "crawler/page_sink.h"
#include "storage/mysql_db.h"

namespace mc {

// 建 documents 表（幂等）
    bool ensure_document_schema(Db& db, std::string* err);

// 只处理 200 的 HTML 页面：检测字符集 -> 转 UTF-8 -> 提取正文 -> 指纹 -> upsert 进 documents。
// 其他页面（图片、404 等）直接跳过，不算失败。
// 约定：save() 只在存储线程里被调用；saved()/skipped() 在爬取结束（线程已 join）之后读取。
    class MysqlDocumentSink : public PageSink {
    public:
        explicit MysqlDocumentSink(Db& db) : db_(db) {}
        bool save(const PageRecord& page, std::string* err) override;
        size_t saved() const { return saved_; }
        size_t skipped() const { return skipped_; }

    private:
        Db& db_;
        size_t saved_ = 0;
        size_t skipped_ = 0;
    };

}  // namespace mc