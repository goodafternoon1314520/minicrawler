// 用法: mc-indexd --dir DIR [--interval S] [--lag S] [--max-segments N] [--batch N]
//                 [--reconcile-every N] [--once] [--full]
//   从 MySQL 的 documents 表持续同步到段目录。SIGUSR1 = 立刻同步一次；SIGINT / SIGTERM = 退出。
//   --reconcile-every N   每 N 轮做一次删除对账（0 = 不做）
//   --full                忽略水位线，从头同步一遍
//   --once                同步一轮就退出
#include <pthread.h>
#include <signal.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>

#include "search/index_dir.h"
#include "storage/mysql_document_source.h"
#include "sync/index_syncer.h"

int main(int argc, char** argv) {
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);

    std::string dir;
    long interval = 5, lag = 2, reconcile_every = 0;
    bool once = false, full = false;
    mc::WriterOptions wo;
    mc::SyncOptions so;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto num = [&](long* out) { return i + 1 < argc && (*out = std::strtol(argv[++i], nullptr, 10), true); };
        long v = 0;
        if (a == "--dir" && i + 1 < argc) dir = argv[++i];
        else if (a == "--interval" && num(&v)) interval = std::max(1L, v);
        else if (a == "--lag" && num(&v)) lag = std::max(0L, v);
        else if (a == "--max-segments" && num(&v)) wo.max_segments = static_cast<size_t>(std::max(1L, v));
        else if (a == "--batch" && num(&v)) so.batch = static_cast<size_t>(std::max(1L, v));
        else if (a == "--reconcile-every" && num(&v)) reconcile_every = std::max(0L, v);
        else if (a == "--once") once = true;
        else if (a == "--full") full = true;
        else dir.clear();
    }
    if (dir.empty()) {
        std::cerr << "usage: mc-indexd --dir DIR [--interval S] [--lag S] [--max-segments N] [--batch N]\n"
                     "                 [--reconcile-every N] [--once] [--full]\n";
        return 1;
    }

    std::unique_ptr<mc::IndexWriter> w;
    std::string err;
    if (!mc::IndexWriter::open(dir, wo, &w, &err)) {
        std::cerr << "cannot open " << dir << ": " << err << "\n";
        return 2;
    }
    mc::MysqlDocumentSource src(mc::DbConfig::from_env(), static_cast<int>(lag));
    mc::IndexSyncer syncer(*w, src, so);
    if (full) w->set_watermark("");

    int failures = 0;
    for (long cycle = 0;; ++cycle) {
        const bool reconcile = reconcile_every > 0 && cycle % reconcile_every == 0;
        mc::SyncReport rep;
        const bool ok = syncer.sync_once(reconcile, &rep, &err);
        if (ok && (rep.fetched > 0 || rep.removed > 0)) {
            std::cout << "[indexd] generation " << w->generation() << ": fetched " << rep.fetched << " (" << rep.replaced
                      << " replaced), removed " << rep.removed << ", " << rep.commits << " commit(s), "
                      << w->snapshot()->num_docs() << " live docs in " << w->snapshot()->num_segments()
                      << " segment(s), watermark " << rep.watermark << std::endl;
        } else if (!ok) {
            std::cerr << "[indexd] sync failed: " << err << std::endl;
        }
        failures = ok ? 0 : failures + 1;
        if (once) return ok ? 0 : 2;

        const long wait = ok ? interval : std::min(60L, interval << std::min(failures, 5));  // 失败：指数退避
        timespec ts{wait, 0};
        const int s = sigtimedwait(&sigs, nullptr, &ts);
        if (s == SIGINT || s == SIGTERM) break;
    }
    std::cerr << "[indexd] bye\n";
}