#include "text/fingerprint.h"

#include <openssl/sha.h>

#include <vector>

namespace mc {
    namespace {

        uint64_t splitmix64(uint64_t x) {  // 让相近的输入产生完全不同的输出（雪崩）
            x += 0x9e3779b97f4a7c15ULL;
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
            x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
            return x ^ (x >> 31);
        }

// UTF-8 -> 码点。遇到非法或不完整的字节按单字节处理，不假设输入一定合法。
        void decode_cps(std::string_view s, size_t max_cps, std::vector<uint32_t>* out) {
            auto b = [&](size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(s[i])); };
            size_t i = 0;
            while (i < s.size() && out->size() < max_cps) {
                const uint32_t c = b(i);
                uint32_t cp = c;
                size_t len = 1;
                if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
                    cp = ((c & 0x1F) << 6) | (b(i + 1) & 0x3F);
                    len = 2;
                } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
                    cp = ((c & 0x0F) << 12) | ((b(i + 1) & 0x3F) << 6) | (b(i + 2) & 0x3F);
                    len = 3;
                } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
                    cp = ((c & 0x07) << 18) | ((b(i + 1) & 0x3F) << 12) | ((b(i + 2) & 0x3F) << 6) | (b(i + 3) & 0x3F);
                    len = 4;
                }
                if (cp == '\n' || cp == '\t' || cp == '\r') cp = ' ';
                else if (cp >= 'A' && cp <= 'Z') cp += 32;
                out->push_back(cp);
                i += len;
            }
        }

    }  // namespace

    std::string sha256_bytes(std::string_view data) {
        unsigned char md[SHA256_DIGEST_LENGTH];
        SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), md);
        return std::string(reinterpret_cast<const char*>(md), SHA256_DIGEST_LENGTH);
    }

    std::string to_hex(std::string_view bytes) {
        static const char* kDigits = "0123456789abcdef";
        std::string out;
        out.reserve(bytes.size() * 2);
        for (unsigned char c : bytes) {
            out.push_back(kDigits[c >> 4]);
            out.push_back(kDigits[c & 0xF]);
        }
        return out;
    }

    uint64_t simhash64(std::string_view text) {
        std::vector<uint32_t> cps;
        decode_cps(text, 20000, &cps);
        if (cps.empty()) return 0;

        constexpr size_t kShingle = 4;
        int votes[64] = {};
        auto add = [&](uint64_t h) {
            for (int bit = 0; bit < 64; ++bit) votes[bit] += ((h >> bit) & 1) ? 1 : -1;
        };
        auto hash_range = [&](size_t from, size_t len) {
            uint64_t h = 1469598103934665603ULL;  // FNV-1a 的起始值
            for (size_t j = 0; j < len; ++j) {
                h ^= cps[from + j];
                h *= 1099511628211ULL;
            }
            return splitmix64(h);
        };

        if (cps.size() < kShingle) {
            add(hash_range(0, cps.size()));  // 太短，整段当作一个片段
        } else {
            for (size_t i = 0; i + kShingle <= cps.size(); ++i) add(hash_range(i, kShingle));
        }

        uint64_t result = 0;
        for (int bit = 0; bit < 64; ++bit)
            if (votes[bit] > 0) result |= (1ULL << bit);
        return result;
    }

    int hamming_distance(uint64_t a, uint64_t b) { return __builtin_popcountll(a ^ b); }

    std::string u64_be(uint64_t v) {
        std::string out(8, '\0');
        for (int i = 7; i >= 0; --i) {
            out[static_cast<size_t>(i)] = static_cast<char>(v & 0xFF);
            v >>= 8;
        }
        return out;
    }

}  // namespace mc