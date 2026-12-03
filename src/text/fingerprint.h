// 内容指纹

#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace mc {

// 32 字节的原始摘要（直接存 BINARY(32)）
    std::string sha256_bytes(std::string_view data);
    std::string to_hex(std::string_view bytes);

// 64 位 simhash：把文本切成 4 个字符的片段（shingle），每个片段哈希成 64 位，逐位投票。
// 文本改动一点点，只有少数几位会翻转，所以汉明距离小 = 内容近似。
// 只看前 20000 个字符；ASCII 字母转小写，空白统一成空格。
    uint64_t simhash64(std::string_view utf8_text);

    int hamming_distance(uint64_t a, uint64_t b);

// 8 字节大端（直接存 BINARY(8)）
    std::string u64_be(uint64_t v);

}  // namespace mc