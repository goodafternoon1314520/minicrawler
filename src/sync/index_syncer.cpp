#include "sync/index_syncer.h"

#include <algorithm>
#include <unordered_set>

namespace mc {

    Watermark Watermark::parse(const std::string& s) {
        auto num = [](const std::string& t, int64_t* out) {
            if (t.empty() || t.size() > 18 || !std::all_of(t.begin(), t.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
                return false;
            *out = std::stoll(t);
            return true;
        };
        Watermark w;
        const size_t c = s.find(':');
        int64_t ts = 0, id = 0;
        if (c == std::string::npos) {
            if (num(s, &ts)) w.ts = ts;
        } else if (num(s.substr(0, c), &ts) && num(s.substr(c + 1), &id)) {
            w.ts = ts;
            w.id = id;
        }
        return w;
    }

    bool IndexSyncer::sync_once(bool reconcile, SyncReport* rep, std::string* err) {
        SyncReport local;
        if (!rep) rep = &local;
        *rep = SyncReport();
        auto fail = [&](const std::string& msg) {
            if (err) *err = msg;
            return false;
        };

        Watermark wm = Watermark::parse(w_.watermark());
        std::vector<SourceRow> rows;
        std::string e;
        while (true) {
            if (!src_.fetch_after(wm.ts, wm.id, opt_.batch, &rows, &e)) return fail("fetch: " + e);
            if (rows.empty()) break;
            for (const SourceRow& r : rows) {
                // 数据源必须严格按 (ts, id) 升序给出水位线之后的行，否则这个循环可能永远不结束
                if (!(r.ts > wm.ts || (r.ts == wm.ts && r.id > wm.id))) return fail("source returned a row that is not after the watermark");
                if (w_.add(r.url, r.title, r.text)) ++rep->replaced;
                ++rep->added;
                wm = Watermark{r.ts, r.id};
            }
            rep->fetched += rows.size();
            w_.set_watermark(wm.str());
            if (!w_.commit(&e)) return fail("commit: " + e);  // 失败：文档和水位线都还在写入者里，重试会一起提交
            ++rep->commits;
        }

        if (reconcile) {
            std::unordered_set<std::string> present;
            if (!src_.for_each_url([&](const std::string& u) { present.insert(u); }, &e)) return fail("reconcile: " + e);
            const std::vector<std::string> mine = w_.urls();
            std::vector<std::string> gone;
            for (const std::string& u : mine)
                if (!present.count(u)) gone.push_back(u);
            if (gone.size() > opt_.guard_min_docs &&
                static_cast<double>(gone.size()) > opt_.max_delete_fraction * static_cast<double>(mine.size()))
                return fail("reconcile: refusing to delete " + std::to_string(gone.size()) + " of " +
                            std::to_string(mine.size()) + " documents (is the source database healthy?)");
            if (!gone.empty()) {
                for (const std::string& u : gone) w_.remove(u);
                rep->removed = gone.size();
                if (!w_.commit(&e)) return fail("commit: " + e);
                ++rep->commits;
            }
        }
        rep->watermark = w_.watermark();
        return true;
    }

}  // namespace mc