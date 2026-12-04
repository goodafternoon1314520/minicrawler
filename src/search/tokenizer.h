// 分词
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace mc {

    struct Token {
        std::string term;
        size_t begin = 0;           // 在原文里的字节偏移，区间[begin, end]
        size_t end = 0;
    };

// 词的最大字节数。更长的"词"（base64 串、哈希、粘在一起的 URL）直接丢弃，不进索引。
    constexpr size_t kMaxTermBytes = 64;

// 把 UTF-8 文本切成检索词。输入不必是合法 UTF-8：非法字节当作分隔符，不会崩溃。
//  - ASCII 字母数字：连续的一段是一个词，转小写。全角字母数字折叠成半角。
//  - 汉字、假名、谚文：不用词典，切成相邻两个字符的二元组（bigram）："搜索引擎" -> 搜索 索引 引擎。
//    单独出现的一个 CJK 字符（前后都不是 CJK）本身就是一个词。
//  - 其他文字（带重音的拉丁字母、西里尔字母、希腊字母……）：连续的一段是一个词，做简单的大小写折叠。
//  - 标点、符号、表情、空白：分隔符，同时会截断 CJK 的连续段（"你好，世界" 不会产生 "好世"）。
// 结果保留出现顺序和重复。
    std::vector<std::string> tokenize(std::string_view text);
    std::vector<Token> tokenize_spans(std::string_view text);

}  // namespace mc