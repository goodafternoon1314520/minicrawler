// 用法: mc-server --index FILE [--port N] [--bind ADDR] [--workers N] [--queue N] [--max-conn N]
//                 [--text-dir DIR | --mysql-text] [--header-timeout-ms N] [--max-k N] [--index-dir DIR | --index FILE]
//   --text-dir     用于摘要：读取 file:// URL 对应的文件（只允许 DIR 之内）。配合 mc-index --from-dir 使用
//   --mysql-text   用于摘要：从 MySQL 的 documents 表取正文（需要 MC_DB_* 环境变量）
//   SIGHUP 重新加载索引文件；SIGINT / SIGTERM 优雅退出
//   --watch-ms N（每 N 毫秒检查一次段目录有没有新的一代，有就热加载；仅 --index-dir）、--fold-distance N
#include <pthread.h>
#include <signal.h>

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <chrono>

#include "search/index.h"
#include "search/text_source.h"
#include "server/search_server.h"
#include "storage/mysql_db.h"
#include "storage/mysql_text_source.h"
#include "search/index_dir.h"

namespace {

    void usage() {
        std::cerr << "usage: mc-server --index FILE [--port N] [--bind ADDR] [--workers N] [--queue N] [--max-conn N]\n"
                     "                 [--text-dir DIR | --mysql-text] [--header-timeout-ms N] [--max-k N] [--index-dir DIR | --index FILE]\n";
    }

    bool to_long(const char* s, long* out) {
        char* end = nullptr;
        const long v = std::strtol(s, &end, 10);
        if (*s == '\0' || *end != '\0') return false;
        *out = v;
        return true;
    }

}  // namespace

int main(int argc, char** argv) {
    // 必须在创建任何线程之前屏蔽这几个信号：线程继承屏蔽状态，之后由专门的信号线程用 sigtimedwait 接收。
    // 否则默认动作（终止进程）会在任意一个线程里触发，优雅关闭和热加载都无从谈起。
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGHUP);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);

    std::string index_path, index_dir, text_dir;
    long watch_ms = 0;
    bool mysql_text = false;
    mc::ServerOptions opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        long v = 0;
        if (a == "--index" && i + 1 < argc) index_path = argv[++i];
        else if (a == "--bind" && i + 1 < argc) opt.bind_addr = argv[++i];
        else if (a == "--text-dir" && i + 1 < argc) text_dir = argv[++i];
        else if (a == "--index-dir" && i + 1 < argc) index_dir = argv[++i];
        else if (a == "--mysql-text") mysql_text = true;
        else if (a == "--watch-ms" && i + 1 < argc && to_long(argv[i + 1], &v) && v >= 0) { watch_ms = v; ++i; }
        else if (a == "--fold-distance" && i + 1 < argc && to_long(argv[i + 1], &v) && v >= 0) {
            opt.api.fold_distance = static_cast<int>(std::min(v, 16L));
            ++i;
        }
        else if ((a == "--port" || a == "--workers" || a == "--queue" || a == "--max-conn" ||
                  a == "--header-timeout-ms" || a == "--max-k") && i + 1 < argc && to_long(argv[i + 1], &v) && v >= 0) {
            ++i;
            if (a == "--port") opt.port = static_cast<int>(v);
            else if (a == "--workers") opt.workers = static_cast<int>(std::max(1L, v));
            else if (a == "--queue") opt.max_queue = static_cast<size_t>(std::max(1L, v));
            else if (a == "--max-conn") opt.max_connections = static_cast<size_t>(std::max(1L, v));
            else if (a == "--header-timeout-ms") opt.header_timeout_ms = static_cast<int>(std::max(1L, v));
            else opt.api.max_k = static_cast<size_t>(std::max(1L, v));
        } else {
            usage();
            return 1;
        }
    }
    if ((index_path.empty() == index_dir.empty()) || (mysql_text && !text_dir.empty())) {  // 必须恰好指定一个索引来源
        usage();
        return 1;
    }

    // 加载索引。热加载时用同一个函数（它在加载线程里执行）
    std::shared_ptr<const mc::Searchable> index;
    mc::SearchServer::IndexLoader loader;
    std::string err;
    if (!index_dir.empty()) {
        // 段目录：热加载只读新增或变化的段，没变的段直接复用上一份快照里的
        auto last = std::make_shared<std::shared_ptr<const mc::IndexSnapshot>>();
        loader = [index_dir, last](std::shared_ptr<const mc::Searchable>* out, std::string* e) {
            std::shared_ptr<const mc::IndexSnapshot> snap;
            mc::ReloadReport rep;
            if (!mc::read_index_dir(index_dir, *last, &snap, e, &rep)) return false;
            *last = snap;
            *out = snap;
            std::cerr << "[server] generation " << rep.generation << ": reused " << rep.reused << " segment(s), loaded "
                      << rep.loaded << " segment(s) and " << rep.deletes_loaded << " delete file(s)\n";
            return true;
        };
    } else {
        loader = [index_path](std::shared_ptr<const mc::Searchable>* out, std::string* e) {
            auto idx = std::make_shared<mc::Index>();
            if (!mc::Index::load(index_path, idx.get(), e)) return false;
            *out = idx;
            return true;
        };
    }
    if (!loader(&index, &err)) {
        std::cerr << "cannot load " << (index_dir.empty() ? index_path : index_dir) << ": " << err << "\n";
        return 2;
    }
    if (!index->has_positions())
        std::cerr << "warning: " << index_path
                  << " has no position data (version-1 file): phrase queries are degraded to plain terms and "
                     "proximity ranking is off. Rebuild it with mc-index.\n";

    mc::SearchServer::TextSourceFactory factory;
    if (mysql_text) {
        const mc::DbConfig cfg = mc::DbConfig::from_env();
        factory = [cfg]() -> std::unique_ptr<mc::TextSource> { return std::make_unique<mc::MysqlTextSource>(cfg); };
    } else if (!text_dir.empty()) {
        factory = [text_dir]() -> std::unique_ptr<mc::TextSource> { return std::make_unique<mc::DirTextSource>(text_dir); };
    }

    uint64_t initial_gen = 0;
    if (!index_dir.empty()) {
        mc::Manifest m;
        std::string e;
        if (mc::read_manifest_file(index_dir + "/" + mc::kManifestName, &m, &e))
            initial_gen = m.generation;
    }
    mc::SearchServer server(opt, index, loader, factory);
    if (!server.start(&err)) {
        std::cerr << "cannot start: " << err << "\n";
        return 2;
    }
    std::cerr << "listening on " << opt.bind_addr << ":" << server.port() << " (" << index->num_docs()
              << " documents, " << opt.workers << " workers)\n";

    std::atomic<bool> quit{false};
    std::thread signal_thread([&] {
        uint64_t last_gen = initial_gen;
        auto next_check = std::chrono::steady_clock::now();
        while (!quit) {
            timespec ts{0, 200 * 1000 * 1000};  // 每 200ms 醒来看一眼 quit
            const int s = sigtimedwait(&sigs, nullptr, &ts);
            if (s == SIGHUP) {
                std::cerr << "SIGHUP: reloading index\n";
                server.request_reload();
            } else if (s == SIGINT || s == SIGTERM) {
                std::cerr << "shutting down\n";
                server.stop();
            }
            // 轮询 MANIFEST：写入者每次提交都会换一个新的代数。读一个几十字节的文件，比信号和 pid 文件省心
            if (watch_ms > 0 && !index_dir.empty() && std::chrono::steady_clock::now() >= next_check) {
                next_check = std::chrono::steady_clock::now() + std::chrono::milliseconds(watch_ms);
                mc::Manifest m;
                std::string e;
                if (mc::read_manifest_file(index_dir + "/" + mc::kManifestName, &m, &e) && m.generation != last_gen) {
                    last_gen = m.generation;
                    std::cerr << "[server] generation " << m.generation << " detected, reloading\n";
                    server.request_reload();
                }
            }
        }
    });

    server.run();
    quit = true;
    signal_thread.join();

    const mc::ServerStats& st = server.stats();
    std::cerr << "served " << st.requests.load() << " requests (" << st.by_class[2].load() << " 2xx, "
              << st.by_class[4].load() << " 4xx, " << st.by_class[5].load() << " 5xx), "
              << st.rejected_busy.load() << " rejected as busy\n";
}