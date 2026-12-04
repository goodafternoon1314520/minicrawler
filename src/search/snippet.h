// 摘要
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mc {
    struct Snippet {
        // （文字，是否命中查询词），省略号 "..." 作为单独的未命中片段
        // 返回“片段数组”而不是带标签的字符串：渲染方用 textContent 逐段显示，没有HTML注入的可能
        std::vector<std::pair<std::string, bool>> parts;
    };

// 在 text 里找最值得展示的一小段（约 max_bytes 字节，在字符边界上切）：
// 优先覆盖最多中不同查询词的窗口，其次命中总数多的，再其次靠前的，没有命中就取开头
// 命中判断用的是和索引同一个分词器，所以“搜索引擎”的三个二元组会合成一个高亮
// 只扫描前 256KB
    Snippet make_snippet(std::string_view text, const std::string& query, size_t max_bytes = 240);
}