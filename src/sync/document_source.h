// 同步：数据源

#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace mc {

    struct SourceRow {
        int64_t id = 0;  // 同一个 URL 的 id 不变（documents 表是 upsert）
        int64_t ts = 0;  // 最近一次写入的时间（秒）
        std::string url, title, text;
    };

    class DocumentSource {
    public:
        virtual ~DocumentSource() = default;
        // 严格排在 (ts, id) 之后的行（按 (ts, id) 升序），最多 limit 行。数据源可以自行隐藏"太新"的行（lag）。
        virtual bool fetch_after(int64_t ts, int64_t id, size_t limit, std::vector<SourceRow>* out, std::string* err) = 0;
        // 现在存在的所有 URL（用来发现被删除的文档）
        virtual bool for_each_url(const std::function<void(const std::string&)>& cb, std::string* err) = 0;
    };

// 内存实现（测试用），行为和 documents 表一致：新 URL 分配递增的 id；已有的 URL 保留 id，只更新内容和时间
    class MemoryDocumentSource : public DocumentSource {
    public:
        void upsert(const std::string& url, const std::string& title, const std::string& text, int64_t ts) {
            auto it = rows_.find(url);
            if (it == rows_.end()) it = rows_.emplace(url, SourceRow{next_id_++, 0, url, "", ""}).first;
            it->second.ts = ts;
            it->second.title = title;
            it->second.text = text;
        }
        bool remove(const std::string& url) { return rows_.erase(url) > 0; }
        size_t size() const { return rows_.size(); }

        long fail_after_fetches = -1;  // >= 0：第 N 次之后的 fetch_after 都失败（模拟数据库断开）
        bool fail_urls = false;        // for_each_url 失败
        size_t fetch_calls = 0;

        bool fetch_after(int64_t ts, int64_t id, size_t limit, std::vector<SourceRow>* out, std::string* err) override {
            ++fetch_calls;
            if (fail_after_fetches >= 0 && static_cast<long>(fetch_calls) > fail_after_fetches) {
                *err = "simulated database error";
                return false;
            }
            out->clear();
            std::vector<const SourceRow*> v;
            for (const auto& kv : rows_) {
                const SourceRow& r = kv.second;
                if (r.ts > ts || (r.ts == ts && r.id > id)) v.push_back(&r);
            }
            std::sort(v.begin(), v.end(),
                      [](const SourceRow* a, const SourceRow* b) { return a->ts != b->ts ? a->ts < b->ts : a->id < b->id; });
            for (size_t i = 0; i < v.size() && i < limit; ++i) out->push_back(*v[i]);
            return true;
        }
        bool for_each_url(const std::function<void(const std::string&)>& cb, std::string* err) override {
            if (fail_urls) {
                *err = "simulated database error";
                return false;
            }
            for (const auto& kv : rows_) cb(kv.first);
            return true;
        }

    private:
        std::map<std::string, SourceRow> rows_;
        int64_t next_id_ = 1;
    };

}  // namespace mc