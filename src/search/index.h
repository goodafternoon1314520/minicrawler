// 索引

#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "search/query.h"

namespace mc {

    struct DocInfo {
        std::string url;
        std::string title;
        uint32_t length = 0;      // 加权词数：正文每个词算 1，标题每个词算 kTitleWeight
        uint32_t body_start = 0;  // 正文第一个词的位置；没有标题时是 0。小于它的位置属于标题
    };

    struct Hit {
        uint32_t doc = 0;
        double score = 0;
    };

    struct SearchResult {
        std::vector<Hit> hits;  // 分数从高到低，分数相同按文档号从小到大
        size_t total = 0;       // 命中的文档总数（不受 k 限制）
        // 查询里有短语，但这份索引没有位置信息（版本 1 的文件）：短语被当成了它的词的 AND
        bool degraded = false;
    };

    enum class QueryMode { kAnd, kOr };

// 内存里的倒排索引。add() 只在建索引阶段单线程调用；建好之后只读，search() 可以被多个线程同时调用。
    class Index {
    public:
        static constexpr uint32_t kTitleWeight = 3;
        static constexpr uint32_t kFieldGap = 128;  // 标题和正文之间空出的位置数：短语和邻近度都不会跨过这道缝
        static constexpr double kK1 = 1.2;          // 词频饱和的速度
        static constexpr double kB = 0.75;          // 文档长度归一化的强度
        static constexpr double kProxWeight = 0.3;  // 邻近度加分的权重

        // 加入一篇文档，返回它的文档号（从 0 开始，按加入顺序递增）。
        // 从版本 1 的文件加载出来的索引没有位置信息，不能再加文档：会抛出 std::logic_error。
        uint32_t add(const std::string& url, const std::string& title, const std::string& text);

        size_t num_docs() const { return docs_.size(); }
        size_t num_terms() const { return terms_.size(); }
        uint64_t total_length() const { return total_length_; }
        bool has_positions() const { return has_positions_; }
        const DocInfo& doc(uint32_t id) const { return docs_[id]; }
        size_t doc_freq(const std::string& term) const;  // 含有这个词的文档数

        // 查询语法见 query.h（双引号 = 短语）。k = 0 时只统计 total。
        // proximity：对命中至少 2 个普通词的文档加邻近度分（需要位置信息）。
        SearchResult search(const std::string& query, size_t k, QueryMode mode = QueryMode::kAnd,
                            bool proximity = true) const;

        // 文件格式：见 index.cpp 开头。写入先写临时文件再 rename，所以读者不会读到写了一半的文件。
        bool save(const std::string& path, std::string* err) const;
        static bool load(const std::string& path, Index* out, std::string* err);

        // 内存版（测试用）
        std::string serialize() const;
        static bool deserialize(std::string_view bytes, Index* out, std::string* err);

    private:
        struct Posting {
            uint32_t doc;
            uint32_t tf;         // 加权词频：标题里的出现算 kTitleWeight 次
            uint32_t pos_begin;  // 在所属词的 positions 里的起点
            uint32_t pos_count;  // 位置个数（不加权）；没有位置信息的索引里是 0
        };
        struct TermData {
            std::vector<Posting> postings;  // 按 doc 严格递增
            std::vector<uint32_t> positions;  // 所有文档的位置首尾相接；每篇文档那一段严格递增
        };

        // 找出含有这个短语的所有文档，结果是一份"虚拟的倒排表"：tf = 加权的短语出现次数
        std::vector<Posting> match_phrase(const Phrase& ph) const;

        std::vector<DocInfo> docs_;
        std::unordered_map<std::string, TermData> terms_;
        uint64_t total_length_ = 0;
        bool has_positions_ = true;  // 新建的索引总是带位置；加载版本 1 的文件得到的是 false
    };

}  // namespace mc