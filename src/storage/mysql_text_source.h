// MySQL取正文

#pragma once
#include <chrono>
#include <string>

#include "search/text_source.h"
#include "storage/mysql_db.h"

namespace mc {

// 从 documents 表按 URL 取正文。第一次用到时才连接，连接断了会重连一次；连不上时 5 秒内不再尝试，
// 这期间 get() 直接返回 false（摘要显示为 null，搜索本身照常工作）。每个工作线程一个实例，所以每个线程一条连接。
    class MysqlTextSource : public TextSource {
    public:
        explicit MysqlTextSource(DbConfig cfg) : cfg_(std::move(cfg)) {}
        bool get(const std::string& url, std::string* text) override;

    private:
        DbConfig cfg_;
        Db db_;
        bool connected_ = false;
        std::chrono::steady_clock::time_point next_try_{};
    };

}  // namespace mc