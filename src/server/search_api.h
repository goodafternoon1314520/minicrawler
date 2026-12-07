// 搜索接口

#pragma once
#include <cstdint>
#include <string>

#include "search/searchable.h"
#include "search/text_source.h"
#include "server/http_parser.h"

namespace mc {

    struct SearchParams {
        std::string q;
        size_t k = 10;
        QueryMode mode = QueryMode::kAnd;
        bool snippets = true;
        bool proximity = true;              // 邻近度加分：prox=0可以关掉，对比排序效果用
        bool fold = true;                   // 折叠近似重复：fold=0关闭
    };

    struct ApiLimits {
        size_t max_k = 50;
        size_t max_query_bytes = 256;
        size_t snippet_bytes = 240;
        int fold_distance = 3;
    };

// 校验并取出参数：q（必填，≤ max_query_bytes）、k（1..max_k，默认 10）、mode（and|or，默认 and）、
// snippets（0|1，默认 1）。失败返回 false，*error 是可以直接给用户看的原因（不会回显用户的输入）。
    bool parse_search_params(const HttpRequest& req, const ApiLimits& lim, SearchParams* out, std::string* error);

// 在一份索引快照上执行查询并渲染成 JSON。texts 为空则不出摘要；取不到某篇正文时，那一条的 snippet 是 null。
// *took_us（可为空）返回纯搜索耗时，不含取正文和渲染。
    std::string render_search_json(const Searchable& idx, TextSource* texts, const SearchParams& p, const ApiLimits& lim,
                                   uint64_t* took_us);

}  // namespace mc