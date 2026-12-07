#include "search/fold.h"

#include <algorithm>
#include <numeric>
#include <unordered_map>

#include "search/simhash_index.h"
#include "text/fingerprint.h"

namespace mc {

    std::vector<FoldedGroup> fold_near_duplicates(const Searchable& s, const std::vector<Hit>& hits, size_t max_groups,
                                                  int max_distance) {
        std::vector<FoldedGroup> groups;
        std::vector<uint64_t> reps;  // 每组代表的指纹
        for (const Hit& h : hits) {
            const uint64_t sh = s.doc(h.doc).simhash;
            FoldedGroup* target = nullptr;
            if (sh != 0)
                for (size_t i = 0; i < groups.size(); ++i)
                    if (reps[i] != 0 && hamming_distance(reps[i], sh) <= max_distance) {
                        target = &groups[i];
                        break;
                    }
            if (target) {
                ++target->dup_count;
                if (target->dup_docs.size() < kMaxListedDups) target->dup_docs.push_back(h.doc);
                continue;
            }
            if (groups.size() >= max_groups) continue;
            groups.push_back(FoldedGroup{h, 0, {}});
            reps.push_back(sh);
        }
        return groups;
    }

    std::vector<std::vector<uint32_t>> cluster_near_duplicates(const Searchable& s, int max_distance) {
        max_distance = std::max(0, std::min(max_distance, SimhashIndex::kMaxDistance));
        const uint32_t n = s.doc_slots();
        std::vector<uint32_t> parent(n);
        std::iota(parent.begin(), parent.end(), 0u);
        auto find = [&](uint32_t x) {
            while (parent[x] != x) x = parent[x] = parent[parent[x]];  // 路径减半
            return x;
        };

        SimhashIndex idx;
        for (uint32_t id = 0; id < n; ++id) {
            if (!s.is_live(id)) continue;
            const uint64_t sh = s.doc(id).simhash;
            if (sh == 0) continue;
            for (const auto& [other, d] : idx.query(sh, max_distance)) parent[find(id)] = find(other);
            idx.add(id, sh);
        }

        std::unordered_map<uint32_t, std::vector<uint32_t>> by_root;
        for (uint32_t id = 0; id < n; ++id)
            if (s.is_live(id) && s.doc(id).simhash != 0) by_root[find(id)].push_back(id);  // 按 id 升序加入，所以簇内有序
        std::vector<std::vector<uint32_t>> out;
        for (auto& kv : by_root)
            if (kv.second.size() >= 2) out.push_back(std::move(kv.second));
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
            return a.size() != b.size() ? a.size() > b.size() : a.front() < b.front();
        });
        return out;
    }

}  // namespace mc