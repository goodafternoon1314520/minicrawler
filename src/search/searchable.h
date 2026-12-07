// Searchable 接口

#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mc {

    struct DocInfo {
        std::string url;
        std::string title;
        uint32_t length = 0;      // 加权词数：正文每个词算 1，标题每个词算 kTitleWeight
        uint32_t body_start = 0;  // 正文第一个词的位置；没有标题时是 0。小于它的位置属于标题
        uint64_t simhash = 0;     // 近似重复检测用的指纹，0 = 未知（文本太短，或来自旧格式的文件）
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

// 能被搜索的东西：一份索引文件，或者一个多段的快照。建好之后只读，search() 可以被多个线程同时调用。
    class Searchable {
    public:
        virtual ~Searchable() = default;
        virtual SearchResult search(const std::string& query, size_t k, QueryMode mode, bool proximity) const = 0;
        virtual const DocInfo& doc(uint32_t id) const = 0;  // id 是 Hit::doc
        virtual size_t num_docs() const = 0;                // 活着的文档数
        virtual size_t num_terms() const = 0;
        virtual bool has_positions() const = 0;
        virtual size_t num_segments() const { return 1; }
        virtual uint32_t doc_slots() const = 0;             // 文档号空间的大小（已删除的文档也占着位置）
        virtual bool is_live(uint32_t id) const { return id < doc_slots(); }
    };

}  // namespace mc