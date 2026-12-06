// 用法: mc-seg DIR COMMAND [ARGS] [--max-segments N] [--max-deleted-ratio R] [--batch N]
//   add-dir CORPUS_DIR        递归读取 .txt；URL 相同的文档会被替换（先打删除标记，再进新段）
//   add-file FILE...          同上，只处理指定的文件
//   add-mysql [--since TS | --full]   从 documents 表同步：只读 fetched_at >= 水位线 的文档（水位线记在 MANIFEST 里）
//   remove URL...             删除文档
//   merge                     把所有段合并成一个，并真正清掉已删除的文档
//   info                      列出各段
// --batch N：每 N 篇提交一次（让你亲眼看到段的产生和合并）
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "search/index_dir.h"
#include "storage/mysql_db.h"
#include "tools/corpus.h"

namespace fs = std::filesystem;

namespace {

    void usage() {
        std::cerr << "usage: mc-seg DIR (add-dir CORPUS | add-file FILE... | add-mysql [--since TS|--full] | remove URL... |\n"
                     "                   merge | info) [--max-segments N] [--max-deleted-ratio R] [--batch N]\n";
    }

    struct Batcher {
        mc::IndexWriter& w;
        size_t batch;
        size_t pending = 0, added = 0, replaced = 0;
        bool ok = true;
        std::string err;

        void add(const std::string& url, const std::string& title, const std::string& text) {
            if (!ok) return;
            if (w.add(url, title, text)) ++replaced;
            ++added;
            if (batch > 0 && ++pending >= batch) {
                ok = w.commit(&err);
                pending = 0;
            }
        }
        bool finish() {
            if (ok) ok = w.commit(&err);
            return ok;
        }
    };

    void print_summary(const mc::IndexWriter& w) {
        const auto snap = w.snapshot();
        std::cout << "generation " << w.generation() << ": " << snap->num_segments() << " segment(s), " << snap->num_docs()
                  << " live document(s), " << snap->deleted_docs() << " deleted but not yet merged away\n";
    }

    int cmd_info(const std::string& dir) {
        mc::Manifest m;
        std::string err;
        if (!mc::read_manifest_file(dir + "/" + mc::kManifestName, &m, &err)) {
            std::cerr << "cannot read manifest: " << err << "\n";
            return 2;
        }
        std::shared_ptr<const mc::IndexSnapshot> snap;
        if (!mc::read_index_dir(dir, nullptr, &snap, &err)) {
            std::cerr << "cannot load index: " << err << "\n";
            return 2;
        }
        std::cout << "generation " << m.generation << ", next segment id " << m.next_id << ", watermark '" << m.watermark
                  << "'\n";
        std::cout << std::setw(8) << "segment" << std::setw(10) << "docs" << std::setw(10) << "deleted" << std::setw(10)
                  << "live" << std::setw(10) << "terms" << std::setw(12) << "bytes" << "\n";
        for (size_t i = 0; i < snap->num_segments(); ++i) {
            const auto& s = snap->segment(i);
            std::error_code ec;
            const auto size = fs::file_size(dir + "/" + mc::segment_file_name(s.id), ec);
            std::cout << std::setw(8) << s.id << std::setw(10) << s.index->num_docs() << std::setw(10)
                      << (s.dead ? s.dead->count() : 0) << std::setw(10) << s.live_docs << std::setw(10)
                      << s.index->num_terms() << std::setw(12) << (ec ? 0 : size) << "\n";
        }
        std::cout << "total: " << snap->num_docs() << " live document(s)\n";
        return 0;
    }

// 从 documents 表同步。水位线是 fetched_at 的 UNIX 时间戳；用 >= 比较，所以边界那一秒的文档会被重复读到，
// 而重复读到是无害的（URL 相同就是替换）
    bool sync_mysql(Batcher* b, mc::IndexWriter* w, long long since_override, bool have_override, bool full,
                    std::string* err) {
        mc::Db db;
        if (!db.connect(mc::DbConfig::from_env(), err)) return false;
        long long since = 0;
        if (!full) {
            if (have_override) since = since_override;
            else if (!w->watermark().empty()) since = std::strtoll(w->watermark().c_str(), nullptr, 10);
        }
        long long max_ts = since, last_id = 0;
        while (true) {
            auto rows = db.query(
                    "SELECT id, url, title, body_text, UNIX_TIMESTAMP(fetched_at) FROM documents "
                    "WHERE id > ? AND fetched_at >= FROM_UNIXTIME(?) ORDER BY id LIMIT 200",
                    {static_cast<int64_t>(last_id), static_cast<int64_t>(since)}, err);
            if (!rows) return false;
            if (rows->empty()) break;
            for (const mc::Row& r : *rows) {
                last_id = std::strtoll(r.cols[0].c_str(), nullptr, 10);
                max_ts = std::max(max_ts, std::strtoll(r.cols[4].c_str(), nullptr, 10));
                b->add(r.cols[1], r.cols[2], r.cols[3]);
            }
        }
        if (b->added > 0) w->set_watermark(std::to_string(max_ts));  // 和这批文档在同一次提交里落盘
        return true;
    }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        usage();
        return 1;
    }
    const std::string dir = argv[1], cmd = argv[2];
    mc::WriterOptions wo;
    size_t batch = 0;
    bool full = false, have_since = false;
    long long since = 0;
    std::vector<std::string> args;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--max-segments" && i + 1 < argc) wo.max_segments = std::max<size_t>(1, std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--max-deleted-ratio" && i + 1 < argc) wo.max_deleted_ratio = std::strtod(argv[++i], nullptr);
        else if (a == "--batch" && i + 1 < argc) batch = std::strtoul(argv[++i], nullptr, 10);
        else if (a == "--since" && i + 1 < argc) { since = std::strtoll(argv[++i], nullptr, 10); have_since = true; }
        else if (a == "--full") full = true;
        else args.push_back(a);
    }
    if (cmd == "info") return cmd_info(dir);

    std::unique_ptr<mc::IndexWriter> w;
    std::string err;
    if (!mc::IndexWriter::open(dir, wo, &w, &err)) {
        std::cerr << "cannot open " << dir << ": " << err << "\n";
        return 2;
    }
    Batcher b{*w, batch};

    if (cmd == "add-dir" && args.size() == 1) {
        std::string e;
        const auto cb = [&](const std::string& u, const std::string& t, const std::string& x) { b.add(u, t, x); };
        if (!mc::for_each_txt(args[0], cb, &e) && !e.empty()) std::cerr << e << "\n";
    } else if (cmd == "add-file" && !args.empty()) {
        for (const std::string& f : args)
            if (!mc::read_txt_file(f, [&](const std::string& u, const std::string& t, const std::string& x) { b.add(u, t, x); }))
                std::cerr << "skip (cannot read): " << f << "\n";
    } else if (cmd == "add-mysql" && args.empty()) {
        std::string e;
        if (!sync_mysql(&b, w.get(), since, have_since, full, &e)) {
            std::cerr << "mysql sync failed: " << e << "\n";
            return 2;
        }
    } else if (cmd == "remove" && !args.empty()) {
        size_t removed = 0;
        for (const std::string& u : args) removed += w->remove(u) ? 1 : 0;
        std::cout << "removed " << removed << " of " << args.size() << " document(s)\n";
        if (!w->commit(&err)) {
            std::cerr << "commit failed: " << err << "\n";
            return 2;
        }
        print_summary(*w);
        return 0;
    } else if (cmd == "merge" && args.empty()) {
        if (!w->force_merge(&err)) {
            std::cerr << "merge failed: " << err << "\n";
            return 2;
        }
        print_summary(*w);
        return 0;
    } else {
        usage();
        return 1;
    }

    if (!b.finish()) {
        std::cerr << "commit failed: " << b.err << "\n";
        return 2;
    }
    std::cout << "added " << b.added << " document(s), " << b.replaced << " replaced an older version\n";
    print_summary(*w);
    return 0;
}