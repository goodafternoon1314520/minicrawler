#include "search/segments.h"

#include <algorithm>

namespace mc {

    std::shared_ptr<const IndexSnapshot> IndexSnapshot::build(std::vector<Segment> segs, uint64_t generation,
                                                              std::string* err) {
        auto fail = [&](const std::string& msg) -> std::shared_ptr<const IndexSnapshot> {
            if (err) *err = msg;
            return nullptr;
        };
        std::shared_ptr<IndexSnapshot> snap(new IndexSnapshot());
        uint64_t slots = 0;
        for (Segment& s : segs) {
            if (!s.index) return fail("segment without an index");
            if (!s.index->has_positions())
                return fail("segment " + std::to_string(s.id) + " has no position data (version-1 file)");
            const size_t n = s.index->num_docs();
            if (s.dead && s.dead->capacity() != n)
                return fail("delete set of segment " + std::to_string(s.id) + " does not match its document count");
            if (slots + n >= 0xFFFFFFFFull) return fail("too many documents");

            s.base = static_cast<uint32_t>(slots);
            slots += n;
            s.live_docs = n - (s.dead ? s.dead->count() : 0);
            uint64_t live_len = s.index->total_length();
            if (s.dead) s.dead->for_each([&](uint32_t d) { live_len -= s.index->doc(d).length; });
            s.live_length = live_len;

            snap->live_docs_ += s.live_docs;
            snap->live_length_ += live_len;
            snap->terms_ += s.index->num_terms();
            snap->bases_.push_back(s.base);
        }
        snap->slots_ = slots;
        snap->segs_ = std::move(segs);
        snap->generation_ = generation;
        return snap;
    }

    const IndexSnapshot::Segment* IndexSnapshot::find_segment(uint64_t id) const {
        for (const Segment& s : segs_)
            if (s.id == id) return &s;
        return nullptr;
    }

    const DocInfo& IndexSnapshot::doc(uint32_t id) const {
        static const DocInfo kEmpty;
        if (id >= slots_) return kEmpty;
        // 最后一个起点 <= id 的段（有空段时，起点相同的取后面那个，它才有文档）
        const size_t i = static_cast<size_t>(std::upper_bound(bases_.begin(), bases_.end(), id) - bases_.begin()) - 1;
        return segs_[i].index->doc(id - segs_[i].base);
    }

    SearchResult IndexSnapshot::search(const std::string& query, size_t k, QueryMode mode, bool proximity) const {
        SearchResult res;
        if (live_docs_ == 0) return res;
        const ParsedQuery pq = parse_query(query);
        const size_t L = pq.terms.size() + pq.phrases.size();
        if (L == 0) return res;

        // 第一步：每个段各自准备，并统计全局的文档频率（只算活着的文档）
        std::vector<Index::Prepared> prep(segs_.size());
        QueryStats st;
        st.docs = live_docs_;
        st.total_length = live_length_;
        st.df.assign(L, 0);
        for (size_t i = 0; i < segs_.size(); ++i) {
            segs_[i].index->prepare(pq, &prep[i]);
            segs_[i].index->count_live(prep[i], segs_[i].dead.get(), &st.df);
        }
        if (mode == QueryMode::kAnd)
            for (uint64_t d : st.df)
                if (d == 0) return res;  // 这一项在所有活文档里都不存在

        // 第二步：用全局统计量给每个段打分，所有段共用一个前 k 名的堆
        HitCollector hc(k);
        for (size_t i = 0; i < segs_.size(); ++i)
            if (segs_[i].live_docs > 0)
                segs_[i].index->score(prep[i], mode, proximity, st, segs_[i].dead.get(), segs_[i].base, &hc);
        res.total = hc.total();
        res.hits = hc.take();
        return res;
    }

    bool IndexSnapshot::is_live(uint32_t id) const {
        if (id >= slots_)
            return false;
        const size_t i = static_cast<size_t>(std::upper_bound(bases_.begin(), bases_.end(), id) - bases_.begin()) - 1;
        const Segment& s = segs_[i];
        return !s.dead || !s.dead->test(id - s.base);
    }

}  // namespace mc