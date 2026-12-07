#include <gtest/gtest.h>

#include <vector>

#include "search/simhash_index.h"
#include "text/fingerprint.h"

namespace {

    struct Rng {
        uint64_t x;
        uint64_t next() {
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
            return x ^ (x >> 29);
        }
    };

}  // namespace

TEST(SimhashIndexTest, FindsExactlyWhatABruteForceScanFinds) {
    Rng rng{1234};
    std::vector<uint64_t> hashes;
    mc::SimhashIndex idx;
    for (uint32_t i = 0; i < 600; ++i) {
        uint64_t h = rng.next();
        if (i >= 100 && rng.next() % 2 == 0) {  // 一半是某个旧值翻转 0..4 位得到的"近似副本"
            h = hashes[rng.next() % i];
            for (uint64_t k = 0, flips = rng.next() % 5; k < flips; ++k) h ^= 1ULL << (rng.next() % 64);
        }
        if (h == 0) h = 1;
        hashes.push_back(h);
        idx.add(i, h);
    }
    EXPECT_EQ(idx.size(), 600u);

    for (uint32_t q = 0; q < 300; ++q) {
        const uint64_t h = (q % 3 == 0) ? rng.next() : hashes[rng.next() % hashes.size()] ^ (rng.next() % 2 ? 0 : 1ULL << (rng.next() % 64));
        if (h == 0) continue;
        for (int md = 0; md <= 3; ++md) {
            std::vector<std::pair<uint32_t, int>> expected;
            for (uint32_t i = 0; i < hashes.size(); ++i) {
                const int d = mc::hamming_distance(h, hashes[i]);
                if (d <= md) expected.emplace_back(i, d);
            }
            EXPECT_EQ(idx.query(h, md), expected) << "query " << q << " dist " << md;
        }
    }
}

TEST(SimhashIndexTest, ZeroIsIgnoredAndTheDistanceIsClamped) {
    mc::SimhashIndex idx;
    idx.add(1, 0);
    EXPECT_EQ(idx.size(), 0u);
    EXPECT_TRUE(idx.query(0, 3).empty());
    EXPECT_TRUE(idx.query(5, -1).empty());

    idx.add(7, 0xFF);                                    // 8 位 1
    EXPECT_EQ(idx.query(0xFF ^ 0xF, 10).size(), 0u);     // 距离 4，上限被按 3 处理：找不到
    EXPECT_EQ(idx.query(0xFF ^ 0x7, 10).size(), 1u);     // 距离 3：找得到
    EXPECT_EQ(idx.query(0xFF, 0), (std::vector<std::pair<uint32_t, int>>{{7, 0}}));
}

TEST(SimhashIndexTest, TheSameIdOrHashMayAppearTwice) {
    mc::SimhashIndex idx;
    idx.add(1, 42);
    idx.add(2, 42);
    EXPECT_EQ(idx.query(42, 0).size(), 2u);
}