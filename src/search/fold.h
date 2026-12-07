#pragma once
#include <cstdint>
#include <vector>

#include "search/searchable.h"

namespace mc {

    constexpr size_t kMaxListedDups = 3;

    struct FoldedGroup {
        Hit rep;                         // 组里排名最高的命中
        size_t dup_count = 0;            // 被折叠进来的其他命中数
        std::vector<uint32_t> dup_docs;  // 其中排名最靠前的几个（最多 kMaxListedDups）
    };

// hits 按排名从高到低。每个命中归入第一个"代表的指纹与它的汉明距离 <= max_distance"的组，否则自己开一组；
// 最多 max_groups 组（够了之后，后面的命中只用来给已有的组计数）。指纹为 0（未知）的命中永远自成一组。
    std::vector<FoldedGroup> fold_near_duplicates(const Searchable& s, const std::vector<Hit>& hits, size_t max_groups,
                                                  int max_distance);

// 整库聚类：活文档里汉明距离 <= max_distance（上限 3）的连成一个簇（单链接：A~B、B~C 则 A、B、C 同簇，
// 即使 A 和 C 之间的距离更大）。只返回大小 >= 2 的簇；簇内按文档号升序，簇之间按大小降序、再按最小文档号升序。
    std::vector<std::vector<uint32_t>> cluster_near_duplicates(const Searchable& s, int max_distance);

}  // namespace mc