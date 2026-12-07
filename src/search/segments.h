// 多段快照

#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "search/delete_set.h"
#include "search/index.h"
#include "search/searchable.h"

namespace mc {

// 某一时刻的一组段 + 各自的删除标记。建好之后不可变，可以被任意多个线程同时搜索，
// 也可以在被替换之后继续被还没做完的请求持有（shared_ptr）。
    class IndexSnapshot : public Searchable {
    public:
        struct Segment {
            uint64_t id = 0;
            std::shared_ptr<const Index> index;
            std::shared_ptr<const DeleteSet> dead;  // nullptr = 没有删除
            uint64_t checksum = 0;                  // 段文件的校验和（MANIFEST 里也有一份），读者靠它判断能不能复用
            std::string del_name;                   // MANIFEST 里记录的删除文件名；同名 = 同内容
            // 以下三项由 build() 填写
            size_t live_docs = 0;
            uint64_t live_length = 0;
            uint32_t base = 0;  // 本段文档的全局文档号起点（所有段按顺序排，已删除的文档也占着位置）
        };

        // 检查并补全每个段的派生信息。所有段都必须有位置信息；删除标记的容量必须等于段的文档数。
        static std::shared_ptr<const IndexSnapshot> build(std::vector<Segment> segs, uint64_t generation, std::string* err);

        SearchResult search(const std::string& query, size_t k, QueryMode mode, bool proximity) const override;
        const DocInfo& doc(uint32_t id) const override;  // id 是 Hit::doc（全局文档号）；越界返回一个空的 DocInfo
        size_t num_docs() const override { return live_docs_; }
        size_t num_terms() const override { return terms_; }  // 各段词表大小之和（同一个词在多个段里出现会重复计）
        bool has_positions() const override { return true; }
        size_t num_segments() const override { return segs_.size(); }

        const Segment& segment(size_t i) const { return segs_[i]; }
        const Segment* find_segment(uint64_t id) const;
        uint64_t generation() const { return generation_; }
        size_t deleted_docs() const { return static_cast<size_t>(slots_) - live_docs_; }
        uint32_t doc_slots() const override { return static_cast<uint32_t>(slots_); }
        bool is_live(uint32_t id) const override;

    private:
        IndexSnapshot() = default;

        std::vector<Segment> segs_;
        std::vector<uint32_t> bases_;  // segs_[i].base，二分查找用
        uint64_t slots_ = 0;           // 全局文档号的总数（含已删除的）
        size_t live_docs_ = 0;
        uint64_t live_length_ = 0;
        size_t terms_ = 0;
        uint64_t generation_ = 0;
    };

}  // namespace mc