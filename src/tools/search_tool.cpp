// 用法: mc-search INDEX [-k N] [--or] [--no-prox] [查询词...]     没有查询词时，从标准输入逐行读取查询
//   双引号包住的是短语：mc-search idx.bin '"inverted index"'
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>

#include "search/index.h"

namespace {

    void run_query(const mc::Index& idx, const std::string& q, size_t k, mc::QueryMode mode, bool prox) {
        const auto t0 = std::chrono::steady_clock::now();
        const mc::SearchResult r = idx.search(q, k, mode, prox);
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();

        std::cout << r.total << " match" << (r.total == 1 ? "" : "es") << " (" << std::fixed << std::setprecision(1) << us
                  << " us)\n";
        if (r.degraded)
            std::cout << "warning: this index has no positions, phrases were treated as plain terms (rebuild it)\n";
        int rank = 0;
        for (const mc::Hit& h : r.hits) {
            const mc::DocInfo& d = idx.doc(h.doc);
            std::cout << std::setw(3) << ++rank << ". " << std::fixed << std::setprecision(4) << h.score << "  "
                      << (d.title.empty() ? "(no title)" : d.title) << "\n     " << d.url << "\n";
        }
    }

}  // namespace

int main(int argc, char** argv) {
    std::string path, query;
    size_t k = 10;
    bool prox = true;
    mc::QueryMode mode = mc::QueryMode::kAnd;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--or") {
            mode = mc::QueryMode::kOr;
        } else if (a == "--no-prox") {
            prox = false;
        } else if (a == "-k" && i + 1 < argc) {
            k = static_cast<size_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (path.empty()) {
            path = a;
        } else {
            if (!query.empty()) query += ' ';
            query += a;
        }
    }
    if (path.empty()) {
        std::cerr << "usage: mc-search INDEX [-k N] [--or] [--no-prox] [QUERY...]\n";
        return 1;
    }

    mc::Index idx;
    std::string err;
    if (!mc::Index::load(path, &idx, &err)) {
        std::cerr << "cannot load " << path << ": " << err << "\n";
        return 2;
    }
    std::cerr << idx.num_docs() << " documents, " << idx.num_terms() << " terms, "
              << (idx.has_positions() ? "with" : "WITHOUT") << " positions\n";

    if (!query.empty()) {
        run_query(idx, query, k, mode, prox);
        return 0;
    }
    std::string line;
    while (std::getline(std::cin, line)) run_query(idx, line, k, mode, prox);
}