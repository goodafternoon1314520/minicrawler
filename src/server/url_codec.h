// 百分号解码

#pragma once
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace mc {

// 百分号解码。plus_as_space 为真时 '+' 变成空格（查询串里是这样，路径里不是）。
// "%" 后面不是两个十六进制数字就是非法，返回 false。解码结果可以含任意字节（包括 NUL）。
    bool percent_decode(std::string_view in, bool plus_as_space, std::string* out);

    struct QueryParam {
        std::string key;
        std::string value;
    };

// 解析 "a=1&b=%E4%B8%AD&c"：空片段跳过，没有 '=' 的键值为空串。参数超过 max_params 个，
// 或者任何一个键值解码失败，返回 false。
    bool parse_query(std::string_view qs, size_t max_params, std::vector<QueryParam>* out);

}  // namespace mc