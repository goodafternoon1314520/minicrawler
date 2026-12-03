// 文件格式（所有整数除标注外都是 LEB128 varint）：
//   "MCIX"  u32 version(=1，小端)
//   num_docs
//   num_docs 个:  url(长度前缀)  title(长度前缀)  length
//   num_terms
//   num_terms 个（按词的字节序排序，所以同一份索引序列化结果是确定的）:
//       term(长度前缀)  df  df 个 (doc_delta, tf)    ← 第一个 delta 就是文档号本身，之后是与前一个的差（≥1）
//   u64 校验和（小端）：前面所有字节的 FNV-1a
#include "search/index.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <queue>
#include <sstream>

#include "search/bytes.h"
#include "search/tokenizer.h"

namespace mc {
    namespace {

        constexpr uint32_t kVersion = 1;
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
        std::unordered_map<std::string, uint32_t> tf;
        uint32_t len = 0;
        for (const std::string& t : tokenize(title)) {
            tf[t] += kTitleWeight;
            len += kTitleWeight;
        }
        for (const std::string& t : tokenize(text)) {
            tf[t] += 1;
            len += 1;
        }
        const uint32_t id = static_cast<uint32_t>(docs_.size());
        docs_.push_back(DocInfo{url, title, len});
        total_length_ += len;
        for (const auto& [term, f] : tf) terms_[term].push_back(Posting{id, f});
        return id;
    }

    size_t Index::doc_freq(const std::string& term) const {
        auto it = terms_.find(term);
        return it == terms_.end() ? 0 : it->second.size();
    }

    SearchResult Index::search(const std::string& query, size_t k, QueryMode mode) const {
        SearchResult res;

        // 1) 分词、去重（"apple apple" 只算一个词）
        std::vector<std::string> terms = tokenize(query);
        std::sort(terms.begin(), terms.end());
        terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
        if (terms.empty() || docs_.empty()) return res;

        // 2) 取出每个词的倒排表和 IDF
        const double n = static_cast<double>(docs_.size());
        struct TermList {
            const std::vector<Posting>* list;
            double idf;
        };
        std::vector<TermList> lists;
        for (const std::string& t : terms) {
            auto it = terms_.find(t);
            if (it == terms_.end()) {
                if (mode == QueryMode::kAnd) return res;  // AND：有一个词根本不存在，就不可能有结果
                continue;
            }
            const double df = static_cast<double>(it->second.size());
            lists.push_back({&it->second, std::log(1.0 + (n - df + 0.5) / (df + 0.5))});
        }
        if (lists.empty()) return res;

        const double avgdl = total_length_ > 0 ? static_cast<double>(total_length_) / n : 1.0;
        auto score_of = [&](const TermList& tl, const Posting& p) {
            const double dl = static_cast<double>(docs_[p.doc].length);
            const double tf = static_cast<double>(p.tf);
            const double norm = kK1 * (1.0 - kB + kB * dl / avgdl);  // 文档越长，同样的词频越不值钱
            return tl.idf * (tf * (kK1 + 1.0)) / (tf + norm);
        };

        // 3) 小根堆：堆顶永远是当前前 k 名里最差的一个，来了更好的就把它顶掉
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
            for (const Posting& p : *lists[0].list) {
                double score = score_of(lists[0], p);
                bool all = true;
                for (size_t i = 1; i < lists.size() && all; ++i) {
                    const std::vector<Posting>& l = *lists[i].list;
                    auto it = std::lower_bound(l.begin() + static_cast<std::ptrdiff_t>(cursor[i]), l.end(), p.doc,
                                               [](const Posting& x, uint32_t d) { return x.doc < d; });
                    cursor[i] = static_cast<size_t>(it - l.begin());
                    if (it == l.end() || it->doc != p.doc) all = false;
                    else score += score_of(lists[i], *it);
                }
                if (all) offer(Hit{p.doc, score});
            }
        } else {
            std::unordered_map<uint32_t, double> acc;  // OR：每个命中的文档都要累加，常见词会让它很大
            for (const TermList& tl : lists)
                for (const Posting& p : *tl.list) acc[p.doc] += score_of(tl, p);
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
        ByteWriter w;
        w.bytes(std::string_view("MCIX", 4));
        w.u32(kVersion);
        w.varint(docs_.size());
        for (const DocInfo& d : docs_) {
            w.str(d.url);
            w.str(d.title);
            w.varint(d.length);
        }

        std::vector<const std::pair<const std::string, std::vector<Posting>>*> sorted;
        sorted.reserve(terms_.size());
        for (const auto& kv : terms_) sorted.push_back(&kv);
        std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) { return a->first < b->first; });

        w.varint(sorted.size());
        for (const auto* kv : sorted) {
            w.str(kv->first);
            w.varint(kv->second.size());
            uint32_t prev = 0;
            bool first = true;
            for (const Posting& p : kv->second) {
                w.varint(first ? p.doc : p.doc - prev);  // 存差值：文档号递增，差值小，varint 就短
                w.varint(p.tf);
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
        if (version != kVersion) return fail(err, "unsupported index version " + std::to_string(version));

        uint64_t num_docs = 0;
        if (!r.varint(&num_docs) || num_docs > 0xFFFFFFFFull || num_docs > r.remaining() / 3)  // 每篇文档至少占 3 字节
            return fail(err, "bad document count");

        Index idx;
        idx.docs_.reserve(static_cast<size_t>(num_docs));
        for (uint64_t i = 0; i < num_docs; ++i) {
            DocInfo d;
            uint64_t len = 0;
            if (!r.str(&d.url, kMaxStr) || !r.str(&d.title, kMaxStr) || !r.varint(&len) || len > 0xFFFFFFFFull)
                return fail(err, "truncated or invalid document table");
            d.length = static_cast<uint32_t>(len);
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

            std::vector<Posting> list;
            list.reserve(static_cast<size_t>(std::min<uint64_t>(df, r.remaining() / 2)));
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
                sums[static_cast<size_t>(doc)] += tf;
                list.push_back(Posting{static_cast<uint32_t>(doc), static_cast<uint32_t>(tf)});
            }
            idx.terms_.emplace(std::move(term), std::move(list));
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