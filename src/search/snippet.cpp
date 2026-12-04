#include "search/snippet.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>

#include "search/tokenizer.h"

namespace mc {
    namespace {

        constexpr size_t kMaxScan = 256 * 1024;
        constexpr const char* kEllipsis = "\xE2\x80\xA6";  // …

// 向前退到一个字符的起点。pos 已经在字符起点（或末尾）时原样返回
        size_t floor_boundary(std::string_view s, size_t pos) {
            if (pos >= s.size()) return s.size();
            while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) --pos;
            return pos;
        }

        bool is_alnum(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }

    }  // namespace

    Snippet make_snippet(std::string_view text, const std::string& query, size_t max_bytes) {
        Snippet out;
        if (text.empty()) return out;
        max_bytes = std::max<size_t>(max_bytes, 32);
        if (text.size() > kMaxScan) text = text.substr(0, floor_boundary(text, kMaxScan));

        // 1) 查询词，以及它们在正文里出现的位置（tokenize_spans 的结果按 begin 递增）
        std::unordered_set<std::string> wanted;
        for (std::string& t : tokenize(query)) wanted.insert(std::move(t));
        std::vector<Token> hits;
        if (!wanted.empty())
            for (Token& t : tokenize_spans(text))
                if (wanted.count(t.term)) hits.push_back(std::move(t));

        // 2) 滑动窗口：以每个命中为锚点（窗口从它前面一点开始），数窗口里有几种不同的查询词。
        //    窗口起点和终点都随 i 单调不减，所以 j 只会前进，整体是线性的。
        const size_t lead = max_bytes / 5;
        auto window_start = [&](size_t i) { return hits[i].begin > lead ? hits[i].begin - lead : 0; };

        size_t start = 0, anchor = 0;
        if (!hits.empty()) {
            std::unordered_map<std::string, int> counts;
            size_t distinct = 0, j = 0;
            size_t best_i = 0, best_distinct = 0, best_total = 0;
            for (size_t i = 0; i < hits.size(); ++i) {
                if (j == i) {  // 窗口里至少要有 hits[i] 自己，它再长也不能把窗口弄空
                    if (counts[hits[j].term]++ == 0) ++distinct;
                    ++j;
                }
                const size_t limit = window_start(i) + max_bytes;
                while (j < hits.size() && hits[j].end <= limit) {
                    if (counts[hits[j].term]++ == 0) ++distinct;
                    ++j;
                }
                const size_t total = j - i;
                if (distinct > best_distinct || (distinct == best_distinct && total > best_total)) {
                    best_i = i;
                    best_distinct = distinct;
                    best_total = total;
                }
                if (--counts[hits[i].term] == 0) --distinct;  // 窗口左边界右移：把 hits[i] 拿出去
            }
            start = window_start(best_i);
            anchor = hits[best_i].begin;
        }

        // 3) 对齐：起点落在字符起点上；落在拉丁单词中间时，往前走到下一个词的开头（但不越过命中）
        start = floor_boundary(text, start);
        if (start > 0 && is_alnum(text[start - 1]) && is_alnum(text[start])) {
            size_t s = start;
            while (s < anchor && is_alnum(text[s])) ++s;
            while (s < anchor && (text[s] == ' ' || text[s] == '\n')) ++s;
            start = s;
        }
        const size_t end = floor_boundary(text, std::min(text.size(), start + max_bytes));

        // 4) 窗口内完整落下的命中，合并相邻或重叠的（二元组天然互相重叠）
        std::vector<std::pair<size_t, size_t>> marks;
        for (const Token& t : hits) {
            if (t.begin < start || t.end > end) continue;
            if (!marks.empty() && t.begin <= marks.back().second)
                marks.back().second = std::max(marks.back().second, t.end);
            else
                marks.emplace_back(t.begin, t.end);
        }

        // 5) 拼成片段数组。换行和制表符压成空格（长度不变，所以偏移不用调整）
        std::string body(text.substr(start, end - start));
        for (char& c : body)
            if (c == '\n' || c == '\r' || c == '\t') c = ' ';

        if (start > 0) out.parts.emplace_back(kEllipsis, false);
        size_t cur = start;
        for (const auto& [b, e] : marks) {
            if (b > cur) out.parts.emplace_back(body.substr(cur - start, b - cur), false);
            out.parts.emplace_back(body.substr(b - start, e - b), true);
            cur = e;
        }
        if (cur < end) out.parts.emplace_back(body.substr(cur - start), false);
        if (end < text.size()) out.parts.emplace_back(kEllipsis, false);
        return out;
    }

}  // namespace mc