// 用法: mc-index --out FILE (--from-dir DIR | --from-mysql) [--dedup-exact]
//   --from-dir     递归读取目录下所有 .txt：第一个非空行是标题，其余是正文（不用爬虫也能试搜索）
//   --from-mysql   读取 documents 表（需要 MC_DB_* 环境变量）
//   --dedup-exact  跳过正文与已收录文档完全相同的页面（按 content_hash）
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_set>

#include "search/index.h"
#include "storage/mysql_db.h"
#include "text/charset.h"

namespace fs = std::filesystem;

namespace {

    std::string trim(const std::string& s) {
        const size_t b = s.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) return "";
        return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
    }

    bool add_directory(const std::string& dir, mc::Index* idx, std::string* err) {
        std::vector<fs::path> files;
        try {
            for (const auto& e : fs::recursive_directory_iterator(dir))
                if (e.is_regular_file() && e.path().extension() == ".txt") files.push_back(e.path());
        } catch (const fs::filesystem_error& e) {
            *err = e.what();
            return false;
        }
        std::sort(files.begin(), files.end());  // 顺序固定：同样的输入得到同样的文档号和索引文件

        for (const fs::path& p : files) {
            std::ifstream f(p, std::ios::binary);
            if (!f) {
                std::cerr << "skip (cannot read): " << p << "\n";
                continue;
            }
            std::ostringstream ss;
            ss << f.rdbuf();
            const std::string raw = ss.str();
            std::string text;
            mc::to_utf8(raw, mc::detect_charset("", raw).name, &text);  // 目录里的文本可能是 GBK，和网页一样处理

            size_t pos = 0;
            std::string title;
            while (pos < text.size()) {  // 标题 = 第一个非空行
                const size_t nl = text.find('\n', pos);
                const std::string line = trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
                pos = (nl == std::string::npos) ? text.size() : nl + 1;
                if (!line.empty()) {
                    title = line;
                    break;
                }
            }
            idx->add("file://" + fs::absolute(p).string(), title, text.substr(pos));
        }
        return true;
    }

    bool add_mysql(mc::Index* idx, bool dedup, size_t* skipped, std::string* err) {
        mc::Db db;
        if (!db.connect(mc::DbConfig::from_env(), err)) return false;

        std::unordered_set<std::string> seen;
        int64_t last = 0;
        while (true) {  // 分批读：一次全读出来，正文加起来可能有几个 GB
            auto rows = db.query(
                    "SELECT id, url, title, body_text, HEX(content_hash) FROM documents WHERE id > ? ORDER BY id LIMIT 200",
                    {last}, err);
            if (!rows) return false;
            if (rows->empty()) break;
            for (const mc::Row& r : *rows) {
                last = std::stoll(r.cols[0]);
                if (dedup && !seen.insert(r.cols[4]).second) {
                    ++*skipped;
                    continue;
                }
                idx->add(r.cols[1], r.cols[2], r.cols[3]);
            }
        }
        return true;
    }

}  // namespace

int main(int argc, char** argv) {
    std::string out, dir;
    bool from_mysql = false, dedup = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a == "--from-dir" && i + 1 < argc) dir = argv[++i];
        else if (a == "--from-mysql") from_mysql = true;
        else if (a == "--dedup-exact") dedup = true;
        else out.clear();  // 不认识的参数：让下面的检查报用法
    }
    if (out.empty() || (dir.empty() == !from_mysql)) {  // 必须恰好指定一个来源
        std::cerr << "usage: mc-index --out FILE (--from-dir DIR | --from-mysql) [--dedup-exact]\n";
        return 1;
    }

    const auto t0 = std::chrono::steady_clock::now();
    mc::Index idx;
    size_t skipped = 0;
    std::string err;
    if (!(from_mysql ? add_mysql(&idx, dedup, &skipped, &err) : add_directory(dir, &idx, &err))) {
        std::cerr << "failed: " << err << "\n";
        return 2;
    }
    if (!idx.save(out, &err)) {
        std::cerr << "cannot save: " << err << "\n";
        return 2;
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::error_code ec;
    std::cout << "indexed " << idx.num_docs() << " documents, " << idx.num_terms() << " terms, skipped " << skipped
              << " duplicates; wrote " << out << " (" << fs::file_size(out, ec) << " bytes) in " << secs << " s\n";
}