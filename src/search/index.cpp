// 文件格式（所有整数除标注外都是 LEB128 varint）：
//   "MCIX"  u32 version（小端）。1 = 没有位置信息；2 = 有位置信息
//   num_docs
//   num_docs 个:  url  title  length  [v2: body_start]
//   num_terms
//   num_terms 个（按词的字节序排序，所以同一份索引序列化的结果是确定的）:
//       term  df
//       df 个:  doc_delta  tf  [v2: npos  npos 个 pos_delta]
//     doc_delta：第一个就是文档号本身，之后是与前一个的差（≥ 1）
//     pos_delta：同理，第一个是位置本身，之后是差（≥ 1）
//   u64 校验和（小端）：前面所有字节的 FNV-1a
#include "search/index.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <queue>
#include <sstream>
#include <stdexcept>

#include "search/bytes.h"
#include "search/tokenizer.h"

namespace mc {
    namespace {

        constexpr size_t kMaxStr = 1 << 20;

        bool fail(std::string* err, const std::string& msg) {
            if (err) *err = msg;
            return false;
        }

// a 是否应该排在 b 前面：分数高的在前，分数相同时文档号小的在前（全序，结果是确定的）
        struct Better {
            bool operator()(const Hit& a, const Hit& b) const {
                return a.score > b.score || (a.score == b.score && a.doc < b.doc);
            }
        };

    }  // namespace

    uint32_t Index::add(const std::string& url, const std::string& title, const std::string& text) {
        if (!has_positions_) throw std::logic_error("an index loaded from a version-1 file is read-only");

        struct Acc {
            uint32_t tf = 0;
            std::vector<uint32_t> pos;
        };
        std::unordered_map<std::string, Acc> acc;
        uint32_t len = 0;

        const std::vector<PosToken> title_toks = tokenize_positions(title);
        uint32_t body_start = 0;
        if (!title_toks.empty()) body_start = title_toks.back().pos + 1 + kFieldGap;  // 标题和正文之间留一道缝

        for (const PosToken& t : title_toks) {
            Acc& a = acc[t.term];
            a.tf += kTitleWeight;
            a.pos.push_back(t.pos);
            len += kTitleWeight;
        }
        for (const PosToken& t : tokenize_positions(text)) {
            Acc& a = acc[t.term];
            a.tf += 1;
            a.pos.push_back(body_start + t.pos);  // 先标题后正文，且位置都在递增，所以每个词的位置列表天然有序
            len += 1;
        }

        const uint32_t id = static_cast<uint32_t>(docs_.size());
        docs_.push_back(DocInfo{url, title, len, body_start});
        total_length_ += len;
        for (const auto& [term, a] : acc) {
            TermData& td = terms_[term];
            td.postings.push_back(
                    Posting{id, a.tf, static_cast<uint32_t>(td.positions.size()), static_cast<uint32_t>(a.pos.size())});
            td.positions.insert(td.positions.end(), a.pos.begin(), a.pos.end());
        }
        return id;
    }

    size_t Index::doc_freq(const std::string& term) const {
        auto it = terms_.find(term);
        return it == terms_.end() ? 0 : it->second.postings.size();
    }

// ---------- 短语 ----------

    std::vector<Index::Posting> Index::match_phrase(const Phrase& ph) const {
        std::vector<Posting> out;
        const size_t m = ph.terms.size();
        if (!has_positions_ || m < 2 || ph.offsets.size() != m) return out;

        std::vector<const TermData*> td(m);
        for (size_t i = 0; i < m; ++i) {
            auto it = terms_.find(ph.terms[i]);
            if (it == terms_.end()) return out;  // 有一个词根本不存在，短语不可能出现
            td[i] = &it->second;
        }
        size_t lead = 0;  // 从倒排表最短的那个词出发
        for (size_t i = 1; i < m; ++i)
            if (td[i]->postings.size() < td[lead]->postings.size()) lead = i;

        std::vector<size_t> cursor(m, 0);  // 每个词一个游标（同一个词在短语里出现两次时也各用各的）
        std::vector<const Posting*> at(m);
        for (const Posting& p : td[lead]->postings) {
            at[lead] = &p;
            bool all = true;
            for (size_t i = 0; i < m && all; ++i) {
                if (i == lead) continue;
                const std::vector<Posting>& l = td[i]->postings;
                auto it = std::lower_bound(l.begin() + static_cast<std::ptrdiff_t>(cursor[i]), l.end(), p.doc,
                                           [](const Posting& x, uint32_t d) { return x.doc < d; });
                cursor[i] = static_cast<size_t>(it - l.begin());
                if (it == l.end() || it->doc != p.doc) all = false;
                else at[i] = &*it;
            }
            if (!all) continue;

            // 这篇文档里每个词都出现了。数短语出现了几次：以位置最少的那个词为锚点，逐个验证起点
            auto range = [&](size_t i) {
                const uint32_t* b = td[i]->positions.data() + at[i]->pos_begin;
                return std::make_pair(b, b + at[i]->pos_count);
            };
            size_t anchor = 0;
            for (size_t i = 1; i < m; ++i)
                if (at[i]->pos_count < at[anchor]->pos_count) anchor = i;

            uint32_t occ = 0, in_title = 0;
            const auto [ab, ae] = range(anchor);
            for (const uint32_t* x = ab; x != ae; ++x) {
                if (*x < ph.offsets[anchor]) continue;  // 起点会是负数
                const uint32_t base = *x - ph.offsets[anchor];
                bool ok = true;
                for (size_t i = 0; i < m && ok; ++i) {
                    if (i == anchor) continue;
                    const uint64_t want = static_cast<uint64_t>(base) + ph.offsets[i];
                    if (want > 0xFFFFFFFFull) {
                        ok = false;
                        break;
                    }
                    const auto [b, e] = range(i);
                    ok = std::binary_search(b, e, static_cast<uint32_t>(want));
                }
                if (!ok) continue;
                ++occ;
                if (base < docs_[p.doc].body_start) ++in_title;  // 起点落在标题区
            }
            if (occ == 0) continue;
            out.push_back(Posting{p.doc, in_title * kTitleWeight + (occ - in_title), 0, 0});
        }
        return out;
    }

// ---------- 搜索 ----------

    SearchResult Index::search(const std::string& query, size_t k, QueryMode mode, bool proximity) const {
        SearchResult res;
        ParsedQuery pq = parse_query(query);
        if (docs_.empty() || (pq.terms.empty() && pq.phrases.empty())) return res;

        if (!has_positions_ && !pq.phrases.empty()) {  // 旧索引：短语降级成它的词，并告诉调用方
            res.degraded = true;
            for (const Phrase& ph : pq.phrases)
                for (const std::string& t : ph.terms) pq.terms.push_back(t);
            pq.phrases.clear();
            std::sort(pq.terms.begin(), pq.terms.end());
            pq.terms.erase(std::unique(pq.terms.begin(), pq.terms.end()), pq.terms.end());
        }

        const double n = static_cast<double>(docs_.size());
        auto idf_of = [n](size_t df_count) {
            const double df = static_cast<double>(df_count);
            return std::log(1.0 + (n - df + 0.5) / (df + 0.5));  // 恒为正
        };

        // 1) 把每个词、每个短语都变成一份倒排表：普通词直接指向索引里的那份，短语是临时算出来的虚拟列表
        struct TermList {
            const std::vector<Posting>* list;
            double idf;
            const TermData* data;  // 普通词指向它的数据（取位置用）；短语是 nullptr
        };
        std::vector<TermList> lists;
        std::deque<std::vector<Posting>> phrase_hits;  // deque：push_back 不会让已经取走的地址失效

        for (const std::string& t : pq.terms) {
            auto it = terms_.find(t);
            if (it == terms_.end()) {
                if (mode == QueryMode::kAnd) return res;  // AND：有一个词根本不存在，就不可能有结果
                continue;
            }
            lists.push_back({&it->second.postings, idf_of(it->second.postings.size()), &it->second});
        }
        for (const Phrase& ph : pq.phrases) {
            phrase_hits.push_back(match_phrase(ph));
            if (phrase_hits.back().empty()) {
                if (mode == QueryMode::kAnd) return res;
                continue;
            }
            lists.push_back({&phrase_hits.back(), idf_of(phrase_hits.back().size()), nullptr});
        }
        if (lists.empty()) return res;

        size_t bare = 0;
        for (const TermList& l : lists)
            if (l.data) ++bare;
        const bool use_prox = proximity && has_positions_ && bare >= 2;

        const double avgdl = total_length_ > 0 ? static_cast<double>(total_length_) / n : 1.0;
        auto score_of = [&](const TermList& tl, const Posting& p) {
            const double dl = static_cast<double>(docs_[p.doc].length);
            const double tf = static_cast<double>(p.tf);
            const double norm = kK1 * (1.0 - kB + kB * dl / avgdl);  // 文档越长，同样的词频越不值钱
            return tl.idf * (tf * (kK1 + 1.0)) / (tf + norm);
        };
        auto find_posting = [](const std::vector<Posting>& l, uint32_t doc) -> const Posting* {
            auto it = std::lower_bound(l.begin(), l.end(), doc, [](const Posting& x, uint32_t d) { return x.doc < d; });
            return (it != l.end() && it->doc == doc) ? &*it : nullptr;
        };

        // 邻近度：found[i] 是第 i 份列表在这篇文档里的那一项（没有则为 nullptr）。
        // 在"至少两个普通词都出现了"的文档上，找覆盖每个词至少一次的最小窗口：
        // 把各词的有序位置列表做多路归并，每次弹出最小的位置，用当前最大位置算窗口长度。
        auto proximity_of = [&](const std::vector<const Posting*>& found) -> double {
            struct Src {
                const uint32_t* cur;
                const uint32_t* end;
                double idf;
            };
            std::vector<Src> srcs;
            for (size_t i = 0; i < lists.size(); ++i) {
                if (!found[i] || !lists[i].data || found[i]->pos_count == 0) continue;
                const uint32_t* b = lists[i].data->positions.data() + found[i]->pos_begin;
                srcs.push_back({b, b + found[i]->pos_count, lists[i].idf});
            }
            if (srcs.size() < 2) return 0.0;

            using Item = std::pair<uint32_t, size_t>;  // (位置, 来源编号)
            std::priority_queue<Item, std::vector<Item>, std::greater<Item>> heap;
            uint32_t cur_max = 0;
            double idf_sum = 0;
            for (size_t s = 0; s < srcs.size(); ++s) {
                heap.push({*srcs[s].cur, s});
                cur_max = std::max(cur_max, *srcs[s].cur);
                idf_sum += srcs[s].idf;
            }
            uint32_t best = 0xFFFFFFFFu;
            while (true) {
                const auto [pos, s] = heap.top();
                heap.pop();
                best = std::min(best, cur_max - pos + 1);
                if (++srcs[s].cur == srcs[s].end) break;  // 某个词的位置用完了，不可能再有更小的窗口
                heap.push({*srcs[s].cur, s});
                cur_max = std::max(cur_max, *srcs[s].cur);
            }
            const double extra = best > srcs.size() ? static_cast<double>(best - srcs.size()) : 0.0;  // 0 = 完全相邻
            return kProxWeight * idf_sum / (1.0 + extra);
        };

        // 2) 小根堆：堆顶永远是当前前 k 名里最差的一个，来了更好的就把它顶掉
        std::priority_queue<Hit, std::vector<Hit>, Better> heap;
        auto offer = [&](Hit h) {
            ++res.total;
            if (k == 0) return;
            if (heap.size() < k) {
                heap.push(h);
            } else if (Better()(h, heap.top())) {
                heap.pop();
                heap.push(h);
            }
        };

        if (mode == QueryMode::kAnd) {
            // 从最短的倒排表出发，在其他表里二分查找。稳定排序保证相同长度时顺序固定，浮点求和顺序也就固定
            std::stable_sort(lists.begin(), lists.end(),
                             [](const TermList& a, const TermList& b) { return a.list->size() < b.list->size(); });
            std::vector<size_t> cursor(lists.size(), 0);  // 每个表的游标只会前进，因为被查的文档号是递增的
            std::vector<const Posting*> found(lists.size(), nullptr);
            for (const Posting& p : *lists[0].list) {
                double score = score_of(lists[0], p);
                found[0] = &p;
                bool all = true;
                for (size_t i = 1; i < lists.size() && all; ++i) {
                    const std::vector<Posting>& l = *lists[i].list;
                    auto it = std::lower_bound(l.begin() + static_cast<std::ptrdiff_t>(cursor[i]), l.end(), p.doc,
                                               [](const Posting& x, uint32_t d) { return x.doc < d; });
                    cursor[i] = static_cast<size_t>(it - l.begin());
                    if (it == l.end() || it->doc != p.doc) {
                        all = false;
                    } else {
                        score += score_of(lists[i], *it);
                        found[i] = &*it;
                    }
                }
                if (!all) continue;
                if (use_prox) score += proximity_of(found);
                offer(Hit{p.doc, score});
            }
        } else {
            std::unordered_map<uint32_t, double> acc;  // OR：每个命中的文档都要累加，常见词会让它很大
            for (const TermList& tl : lists)
                for (const Posting& p : *tl.list) acc[p.doc] += score_of(tl, p);
            if (use_prox) {
                std::vector<const Posting*> found(lists.size(), nullptr);
                for (auto& [doc, score] : acc) {
                    for (size_t i = 0; i < lists.size(); ++i)
                        found[i] = lists[i].data ? find_posting(*lists[i].list, doc) : nullptr;
                    score += proximity_of(found);
                }
            }
            for (const auto& [doc, score] : acc) offer(Hit{doc, score});
        }

        res.hits.reserve(heap.size());
        while (!heap.empty()) {  // 出堆顺序是从最差到最好
            res.hits.push_back(heap.top());
            heap.pop();
        }
        std::reverse(res.hits.begin(), res.hits.end());
        return res;
    }

// ---------- 序列化 ----------

    std::string Index::serialize() const {
        const bool v2 = has_positions_;  // 没有位置信息的索引（读自版本 1 的文件）原样写回版本 1
        ByteWriter w;
        w.bytes(std::string_view("MCIX", 4));
        w.u32(v2 ? 2 : 1);
        w.varint(docs_.size());
        for (const DocInfo& d : docs_) {
            w.str(d.url);
            w.str(d.title);
            w.varint(d.length);
            if (v2) w.varint(d.body_start);
        }

        std::vector<const std::pair<const std::string, TermData>*> sorted;
        sorted.reserve(terms_.size());
        for (const auto& kv : terms_) sorted.push_back(&kv);
        std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) { return a->first < b->first; });

        w.varint(sorted.size());
        for (const auto* kv : sorted) {
            const TermData& td = kv->second;
            w.str(kv->first);
            w.varint(td.postings.size());
            uint32_t prev = 0;
            bool first = true;
            for (const Posting& p : td.postings) {
                w.varint(first ? p.doc : p.doc - prev);  // 存差值：文档号递增，差值小，varint 就短
                w.varint(p.tf);
                if (v2) {
                    w.varint(p.pos_count);
                    uint32_t pp = 0;
                    for (uint32_t i = 0; i < p.pos_count; ++i) {
                        const uint32_t pos = td.positions[p.pos_begin + i];
                        w.varint(i == 0 ? pos : pos - pp);  // 位置也存差值：相邻位置的差通常很小
                        pp = pos;
                    }
                }
                prev = p.doc;
                first = false;
            }
        }
        const std::string body = w.take();
        ByteWriter out;
        out.bytes(body);
        out.u64(fnv1a64(body));
        return out.take();
    }

    bool Index::deserialize(std::string_view bytes, Index* out, std::string* err) {
        if (bytes.size() < 4 + 4 + 8) return fail(err, "file too short");

        // 先校验和：后面的解析都建立在"字节没坏"的前提上，所以这是第一道关
        const std::string_view body = bytes.substr(0, bytes.size() - 8);
        uint64_t stored = 0;
        ByteReader(bytes.substr(bytes.size() - 8)).u64(&stored);
        if (fnv1a64(body) != stored) return fail(err, "checksum mismatch (file is corrupted or truncated)");

        // 校验和对得上也不代表内容合理：下面每个长度、计数、范围都要检查，且不能按文件里的数字去分配内存
        ByteReader r(body);
        std::string_view magic;
        uint32_t version = 0;
        r.bytes(4, &magic);
        if (magic != std::string_view("MCIX", 4)) return fail(err, "bad magic: not a minicrawler index");
        if (!r.u32(&version)) return fail(err, "truncated header");
        if (version != 1 && version != 2) return fail(err, "unsupported index version " + std::to_string(version));
        const bool v2 = (version == 2);

        uint64_t num_docs = 0;
        if (!r.varint(&num_docs) || num_docs > 0xFFFFFFFFull || num_docs > r.remaining() / 3)  // 每篇文档至少占 3 字节
            return fail(err, "bad document count");

        Index idx;
        idx.has_positions_ = v2;
        idx.docs_.reserve(static_cast<size_t>(num_docs));
        for (uint64_t i = 0; i < num_docs; ++i) {
            DocInfo d;
            uint64_t len = 0;
            if (!r.str(&d.url, kMaxStr) || !r.str(&d.title, kMaxStr) || !r.varint(&len) || len > 0xFFFFFFFFull)
                return fail(err, "truncated or invalid document table");
            d.length = static_cast<uint32_t>(len);
            if (v2) {
                uint64_t bs = 0;
                // 有标题时正文起点至少是 1 + kFieldGap；没有标题时是 0。介于两者之间的值不可能由 add() 产生
                if (!r.varint(&bs) || bs > 0xFFFFFFFFull || (bs != 0 && bs <= kFieldGap))
                    return fail(err, "invalid body offset");
                d.body_start = static_cast<uint32_t>(bs);
            }
            idx.total_length_ += len;
            idx.docs_.push_back(std::move(d));
        }

        uint64_t num_terms = 0;
        if (!r.varint(&num_terms) || num_terms > r.remaining() / 5)  // 每个词条至少占 5 字节
            return fail(err, "bad term count");
        idx.terms_.reserve(static_cast<size_t>(num_terms));

        std::vector<uint64_t> sums(static_cast<size_t>(num_docs), 0);  // 每篇文档的词频总和，最后要和它的 length 对上
        for (uint64_t t = 0; t < num_terms; ++t) {
            std::string term;
            uint64_t df = 0;
            if (!r.str(&term, kMaxTermBytes) || term.empty() || !r.varint(&df) || df == 0 || df > num_docs)
                return fail(err, "invalid term entry");
            if (idx.terms_.count(term)) return fail(err, "duplicate term");

            TermData td;
            td.postings.reserve(static_cast<size_t>(std::min<uint64_t>(df, r.remaining() / 2)));
            uint64_t doc = 0;
            for (uint64_t j = 0; j < df; ++j) {
                uint64_t delta = 0, tf = 0;
                if (!r.varint(&delta) || !r.varint(&tf)) return fail(err, "truncated posting list");
                if (delta > 0xFFFFFFFFull) return fail(err, "document id out of range");  // 同时避免下面的加法溢出
                if (j == 0) {
                    doc = delta;
                } else {
                    if (delta == 0) return fail(err, "posting list is not strictly increasing");
                    doc += delta;
                }
                if (doc >= num_docs) return fail(err, "document id out of range");
                if (tf == 0 || tf > 0xFFFFFFFFull) return fail(err, "invalid term frequency");

                Posting p{static_cast<uint32_t>(doc), static_cast<uint32_t>(tf), 0, 0};
                if (v2) {
                    uint64_t npos = 0;
                    // 每个位置至少占 1 字节，所以位置数不可能超过剩余字节数；每次出现至少让 tf 加 1，所以也不可能超过 tf
                    if (!r.varint(&npos) || npos == 0 || npos > tf || npos > r.remaining())
                        return fail(err, "invalid position count");
                    if (td.positions.size() + npos > 0xFFFFFFFFull) return fail(err, "too many positions");
                    p.pos_begin = static_cast<uint32_t>(td.positions.size());
                    p.pos_count = static_cast<uint32_t>(npos);

                    const uint32_t body_start = idx.docs_[static_cast<size_t>(doc)].body_start;
                    uint64_t pos = 0, title_occ = 0;
                    for (uint64_t q = 0; q < npos; ++q) {
                        uint64_t d = 0;
                        if (!r.varint(&d)) return fail(err, "truncated position list");
                        if (d > 0xFFFFFFFFull) return fail(err, "position out of range");  // 先限制，下面的加法才不会溢出
                        if (q == 0) {
                            pos = d;
                        } else {
                            if (d == 0) return fail(err, "positions are not strictly increasing");
                            pos += d;
                        }
                        if (pos > 0xFFFFFFFFull) return fail(err, "position out of range");
                        if (body_start != 0 && pos < body_start) ++title_occ;
                        td.positions.push_back(static_cast<uint32_t>(pos));
                    }
                    // 词频必须和位置对得上：标题里的每次出现算 kTitleWeight，正文里的算 1
                    if (tf != npos + (kTitleWeight - 1) * title_occ)
                        return fail(err, "term frequency does not match its positions");
                }
                sums[static_cast<size_t>(doc)] += tf;
                td.postings.push_back(p);
            }
            idx.terms_.emplace(std::move(term), std::move(td));
        }
        if (r.remaining() != 0) return fail(err, "trailing bytes after the last term");
        for (size_t i = 0; i < idx.docs_.size(); ++i)
            if (sums[i] != idx.docs_[i].length) return fail(err, "document length does not match its postings");

        *out = std::move(idx);  // 只有全部检查通过才赋值：失败时 out 保持原样
        return true;
    }

    bool Index::save(const std::string& path, std::string* err) const {
        const std::string bytes = serialize();
        const std::string tmp = path + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (!f) return fail(err, "cannot create " + tmp);
            f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            f.flush();
            if (!f) {
                std::remove(tmp.c_str());
                return fail(err, "write failed: " + tmp);
            }
        }
        // rename 在同一个文件系统内是原子的：读者要么看到旧文件，要么看到完整的新文件
        if (std::rename(tmp.c_str(), path.c_str()) != 0) {
            std::remove(tmp.c_str());
            return fail(err, "cannot rename " + tmp + " to " + path);
        }
        return true;
    }

    bool Index::load(const std::string& path, Index* out, std::string* err) {
        std::ifstream f(path, std::ios::binary);
        if (!f) return fail(err, "cannot open " + path);
        std::ostringstream ss;
        ss << f.rdbuf();
        return deserialize(ss.str(), out, err);
    }

}  // namespace mc