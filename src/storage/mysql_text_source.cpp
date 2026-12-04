#include "storage/mysql_text_source.h"

#include <iostream>

namespace mc {

    bool MysqlTextSource::get(const std::string& url, std::string* text) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!connected_) {
                const auto now = std::chrono::steady_clock::now();
                if (now < next_try_) return false;
                std::string err;
                if (!db_.connect(cfg_, &err)) {
                    next_try_ = now + std::chrono::seconds(5);
                    std::cerr << "[text] mysql connect failed: " << err << "\n";
                    return false;
                }
                connected_ = true;
            }
            std::string err;
            auto rows = db_.query("SELECT body_text FROM documents WHERE url_hash = UNHEX(MD5(?))", {url}, &err);
            if (rows) {
                if (rows->empty()) return false;
                *text = std::move((*rows)[0].cols[0]);
                return true;
            }
            connected_ = false;  // 查询失败：连接多半已经断了，下一轮循环重连一次
        }
        return false;
    }

}  // namespace mc