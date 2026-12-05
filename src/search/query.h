// 查询解析

#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mc {

// 保护 CPU 的上限。超出的部分被忽略（词按查询里出现的先后保留，短语只取前 16 个词）
    constexpr size_t kMaxQueryTerms = 64;
    constexpr size_t kMaxPhrases = 8;
    constexpr size_t kMaxPhraseTokens = 16;

    struct Phrase {
        std::vector<std::string> terms;
        std::vector<uint32_t> offsets;  // 与 terms 一一对应：offsets[0] == 0，严格递增。第 i 个词必须出现在 起点 + offsets[i]
    };

    struct ParsedQuery {
        std::vector<std::string> terms;  // 双引号之外的词：已分词、去重、按字节序排序（排序让 "a b" 和 "b a" 的分数逐位相同）
        std::vector<Phrase> phrases;     // 双引号之内的短语，已去重
    };

// 语法：双引号包住的是短语；其余部分当作普通词。只含一个词的短语等同于这个词；空短语忽略。
// 引号不配对：最后一个引号之后的内容当作短语。
    ParsedQuery parse_query(std::string_view q);

}  // namespace mc