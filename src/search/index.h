// 索引

#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mc {

    struct DocInfo {
        std::string url;
        std::string title;
        uint32_t length = 0;  // 加权词数：正文每个词算 1，标题每个词算 kTitleWeight
    };

    struct Hit {
        uint32_t doc = 0;
        double score = 0;
    };

    struct SearchResult {
        std::vector<Hit> hits;  // 分数从高到低，分数相同按文档号从小到大
        size_t total = 0;       // 命中的文档总数（不受 k 限制）
    };

    enum class QueryMode { kAnd, kOr };

// 内存里的倒排索引。add() 只在建索引阶段单线程调用；建好之后只读，search() 可以被多个线程同时调用。
    class Index {
    public:
        static constexpr uint32_t kTitleWeight = 3;
        static constexpr double kK1 = 1.2;   // 词频饱和的速度
        static constexpr double kB = 0.75;   // 文档长度归一化的强度

        // 加入一篇文档，返回它的文档号（从 0 开始，按加入顺序递增）
        uint32_t add(const std::string& url, const std::string& title, const std::string& text);

        size_t num_docs() const { return docs_.size(); }
        size_t num_terms() const { return terms_.size(); }
        uint64_t total_length() const { return total_length_; }
        const DocInfo& doc(uint32_t id) const { return docs_[id]; }
        size_t doc_freq(const std::string& term) const;  // 含有这个词的文档数

        // k = 0 时只统计 total
        SearchResult search(const std::string& query, size_t k, QueryMode mode = QueryMode::kAnd) const;

        // 文件格式：见 index.cpp 开头。写入先写临时文件再 rename，所以读者不会读到写了一半的文件。
        bool save(const std::string& path, std::string* err) const;
        static bool load(const std::string& path, Index* out, std::string* err);

        // 内存版（测试用）
        std::string serialize() const;
        static bool deserialize(std::string_view bytes, Index* out, std::string* err);

    private:
        struct Posting {
            uint32_t doc;
            uint32_t tf;  // 加权词频
        };

        std::vector<DocInfo> docs_;
        std::unordered_map<std::string, std::vector<Posting>> terms_;  // 每个 vector 按 doc 严格递增
        uint64_t total_length_ = 0;
    };

}  // namespace mc