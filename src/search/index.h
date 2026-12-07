// 索引

#pragma once
#include <cstdint>
#include <deque>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "search/query.h"
#include "search/searchable.h"

namespace mc {

    class DeleteSet;  // delete_set.h

// 收集前 k 名：小根堆，堆顶永远是当前前 k 名里最差的一个。total() 是 offer 过的命中总数。
    class HitCollector {
    public:
        explicit HitCollector(size_t k) : k_(k) {}
        void offer(uint32_t doc, double score);
        size_t total() const { return total_; }
        std::vector<Hit> take();  // 从好到差；分数相同时文档号小的在前（全序，结果是确定的）

    private:
        struct Better {
            bool operator()(const Hit& a, const Hit& b) const {
                return a.score > b.score || (a.score == b.score && a.doc < b.doc);
            }
        };
        size_t k_;
        size_t total_ = 0;
        std::priority_queue<Hit, std::vector<Hit>, Better> heap_;
    };

// 一次查询要在多个段之间统一的统计量。IDF 和平均长度都从它算，
// 所以同一篇文档不管放在哪个段、段怎么切，分数都一样。
    struct QueryStats {
        uint64_t docs = 0;          // 活着的文档总数
        uint64_t total_length = 0;  // 活着的文档的加权长度之和
        std::vector<uint64_t> df;   // 与"规范查询项"一一对应：先是普通词（已排序），再是短语
    };

// 内存里的倒排索引（也就是一个"段"）。add() 只在建索引阶段单线程调用；建好之后只读。
    class Index : public Searchable {
    public:
        static constexpr uint32_t kTitleWeight = 3;
        static constexpr uint32_t kFieldGap = 128;  // 标题和正文之间空出的位置数：短语和邻近度都不会跨过这道缝
        static constexpr double kK1 = 1.2;          // 词频饱和的速度
        static constexpr double kB = 0.75;          // 文档长度归一化的强度
        static constexpr double kProxWeight = 0.3;  // 邻近度加分的权重

        // 下面三个是内部结构，公开只是为了让多段搜索能复用同一份评分代码
        struct Posting {
            uint32_t doc;
            uint32_t tf;         // 加权词频：标题里的出现算 kTitleWeight 次
            uint32_t pos_begin;  // 在所属词的 positions 里的起点
            uint32_t pos_count;  // 位置个数（不加权）；没有位置信息的索引里是 0
        };
        struct TermData {
            std::vector<Posting> postings;    // 按 doc 严格递增
            std::vector<uint32_t> positions;  // 所有文档的位置首尾相接；每篇文档那一段严格递增
        };
        // 一次查询在一个段上"准备好了"的状态：规范顺序的每一项对应哪份倒排表（短语是临时算出的虚拟表）。
        // 里面有指向自己 phrase_hits 的指针，所以禁止拷贝。
        struct Prepared {
            struct List {
                const std::vector<Posting>* list;  // nullptr = 这个词（短语）在这个段里不存在
                const TermData* data;              // 普通词指向它的数据（取位置用）；短语是 nullptr
            };
            Prepared() = default;
            Prepared(const Prepared&) = delete;
            Prepared& operator=(const Prepared&) = delete;
            std::vector<List> lists;
            std::deque<std::vector<Posting>> phrase_hits;
        };
        struct MergeSource {
            const Index* index;
            const DeleteSet* dead;  // 可以是 nullptr：没有删除
        };

        // 加入一篇文档，返回文档号（从 0 开始，按加入顺序递增）。
        // 从版本 1 的文件加载出来的索引没有位置信息，不能再加文档：会抛出 std::logic_error。
        uint32_t add(const std::string& url, const std::string& title, const std::string& text);

        size_t num_docs() const override { return docs_.size(); }
        size_t num_terms() const override { return terms_.size(); }
        uint64_t total_length() const { return total_length_; }
        bool has_positions() const override { return has_positions_; }
        const DocInfo& doc(uint32_t id) const override { return docs_[id]; }
        size_t doc_freq(const std::string& term) const;  // 含有这个词的文档数

        // 查询语法见 query.h（双引号 = 短语）。k = 0 时只统计 total。
        SearchResult search(const std::string& query, size_t k, QueryMode mode = QueryMode::kAnd,
                            bool proximity = true) const override;

        // ---- 多段搜索的三个步骤（单段的 search() 也是这样调用的）----
        void prepare(const ParsedQuery& pq, Prepared* out) const;
        // 把"这个段里活着的、含有第 i 项的文档数"累加到 (*df)[i]
        void count_live(const Prepared& prep, const DeleteSet* dead, std::vector<uint64_t>* df) const;
        // 用全局统计量给这个段里活着的命中打分，文档号加上 doc_base 之后交给 out
        void score(const Prepared& prep, QueryMode mode, bool proximity, const QueryStats& stats, const DeleteSet* dead,
                   uint32_t doc_base, HitCollector* out) const;

        // 把若干个段合并成一个：跳过已删除的文档，文档号按"段的顺序、段内顺序"重新编号，位置原样复制。
        // 结果与"把这些活文档按同样顺序 add() 进一个新索引"字节相同。所有来源都必须有位置信息。
        static bool merge(const std::vector<MergeSource>& sources, Index* out, std::string* err);

        // 文件格式：见 index.cpp 开头。写入先写临时文件再 rename，所以读者不会读到写了一半的文件。
        bool save(const std::string& path, std::string* err) const;
        static bool load(const std::string& path, Index* out, std::string* err);

        // 内存版（测试用）
        std::string serialize() const;
        static bool deserialize(std::string_view bytes, Index* out, std::string* err);

        uint32_t doc_slots() const override{ return static_cast<uint32_t>(docs_.size()); }
        bool has_simhash() const { return has_simhash_; }           // 版本1，2的文件加载出来是false

    private:
        // 找出含有这个短语的所有文档，结果是一份"虚拟的倒排表"：tf = 加权的短语出现次数
        std::vector<Posting> match_phrase(const Phrase& ph) const;

        std::vector<DocInfo> docs_;
        std::unordered_map<std::string, TermData> terms_;
        uint64_t total_length_ = 0;
        bool has_positions_ = true;  // 新建的索引总是带位置；加载版本 1 的文件得到的是 false
        bool has_simhash_ = true;
    };

}  // namespace mc