// 近似索引与折叠
#pragma once
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mc {

// 找汉明距离 <= 3 的所有指纹。把 64 位切成 4 段各 16 位：距离 <= 3 的两个值最多有 3 位不同，
// 落在 4 段里的至多 3 段，所以至少有 1 段完全相同。按段值建 4 张表，查询时只验证同段的候选。
    class SimhashIndex {
    public:
        static constexpr int kMaxDistance = 3;  // 超过它，"至少一段相同"就不再成立，查询会按 3 处理
        void add(uint32_t id, uint64_t hash);   // 0 = 未知，忽略
        // (id, 距离)，按 id 从小到大。包括与 hash 完全相同的
        std::vector<std::pair<uint32_t, int>> query(uint64_t hash, int max_dist) const;
        size_t size() const { return entries_.size(); }

    private:
        struct Entry {
            uint32_t id;
            uint64_t hash;
        };
        std::vector<Entry> entries_;
        std::unordered_map<uint16_t, std::vector<uint32_t>> bands_[4];  // 段值 -> entries_ 下标
    };

}  // namespace mc