// 用法: mc-dups INDEX_FILE_OR_DIR [--max-dist N（0..3）] [--show N]    列出近似重复的簇
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>

#include "search/fold.h"
#include "search/index.h"
#include "search/index_dir.h"

int main(int argc, char** argv) {
    std::string path;
    long max_dist = 3, show = 20;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--max-dist" && i + 1 < argc) max_dist = std::strtol(argv[++i], nullptr, 10);
        else if (a == "--show" && i + 1 < argc) show = std::strtol(argv[++i], nullptr, 10);
        else if (path.empty()) path = a;
        else path.clear();
    }
    if (path.empty() || max_dist < 0 || max_dist > 3) {
        std::cerr << "usage: mc-dups INDEX_FILE_OR_DIR [--max-dist 0..3] [--show N]\n";
        return 1;
    }

    std::shared_ptr<const mc::Searchable> idx;
    std::string err;
    if (std::filesystem::is_directory(path)) {
        std::shared_ptr<const mc::IndexSnapshot> snap;
        if (!mc::read_index_dir(path, nullptr, &snap, &err)) {
            std::cerr << "cannot load " << path << ": " << err << "\n";
            return 2;
        }
        idx = snap;
    } else {
        auto one = std::make_shared<mc::Index>();
        if (!mc::Index::load(path, one.get(), &err)) {
            std::cerr << "cannot load " << path << ": " << err << "\n";
            return 2;
        }
        idx = one;
    }

    size_t with_fp = 0;
    for (uint32_t id = 0; id < idx->doc_slots(); ++id)
        if (idx->is_live(id) && idx->doc(id).simhash != 0) ++with_fp;
    const auto clusters = mc::cluster_near_duplicates(*idx, static_cast<int>(max_dist));
    size_t redundant = 0;
    for (const auto& c : clusters) redundant += c.size() - 1;
    std::cout << idx->num_docs() << " live documents, " << with_fp << " with a fingerprint, " << clusters.size()
              << " cluster(s), " << redundant << " redundant document(s)\n";
    for (size_t i = 0; i < clusters.size() && static_cast<long>(i) < show; ++i) {
        std::cout << "\ncluster " << i + 1 << " (" << clusters[i].size() << " documents)\n";
        for (size_t j = 0; j < clusters[i].size() && j < 5; ++j) {
            const mc::DocInfo& d = idx->doc(clusters[i][j]);
            std::cout << "  " << (d.title.empty() ? "(no title)" : d.title) << "\n    " << d.url << "\n";
        }
        if (clusters[i].size() > 5) std::cout << "  ... and " << clusters[i].size() - 5 << " more\n";
    }
}