#include "search/simhash_index.h"

#include <algorithm>

#include "text/fingerprint.h"

namespace mc {

    void SimhashIndex::add(uint32_t id, uint64_t hash) {
        if (hash == 0) return;
        const uint32_t at = static_cast<uint32_t>(entries_.size());
        entries_.push_back({id, hash});
        for (int b = 0; b < 4; ++b) bands_[b][static_cast<uint16_t>(hash >> (16 * b))].push_back(at);
    }

    std::vector<std::pair<uint32_t, int>> SimhashIndex::query(uint64_t hash, int max_dist) const {
        std::vector<std::pair<uint32_t, int>> out;
        if (hash == 0 || max_dist < 0) return out;
        max_dist = std::min(max_dist, kMaxDistance);

        std::vector<uint32_t> cand;
        for (int b = 0; b < 4; ++b) {
            auto it = bands_[b].find(static_cast<uint16_t>(hash >> (16 * b)));
            if (it != bands_[b].end()) cand.insert(cand.end(), it->second.begin(), it->second.end());
        }
        std::sort(cand.begin(), cand.end());
        cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
        for (uint32_t c : cand) {
            const int d = hamming_distance(hash, entries_[c].hash);
            if (d <= max_dist) out.emplace_back(entries_[c].id, d);
        }
        std::sort(out.begin(), out.end());
        return out;
    }

}  // namespace mc