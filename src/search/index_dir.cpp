#include "search/index_dir.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <set>
#include <sstream>
#include <thread>

#include "search/bytes.h"

namespace fs = std::filesystem;

namespace mc {
    namespace {

        constexpr size_t kMaxName = 256;
        const char* const kPrevName = "MANIFEST.prev";
        const char* const kLockName = "LOCK";

        bool fail(std::string* err, const std::string& msg) {
            if (err) *err = msg;
            return false;
        }

        bool read_file(const std::string& path, std::string* out, std::string* err) {
            std::ifstream f(path, std::ios::binary);
            if (!f) return fail(err, "cannot open " + path);
            std::ostringstream ss;
            ss << f.rdbuf();
            if (f.bad()) return fail(err, "read failed: " + path);
            *out = ss.str();
            return true;
        }

        void fsync_dir(const std::string& dir) {
            const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0) {
                ::fsync(fd);
                ::close(fd);
            }
        }

// 写临时文件 -> fsync -> rename：读者要么看到旧文件，要么看到完整的新文件；掉电之后也不会是"名字在、内容没落盘"
        bool write_file_durable(const std::string& path, std::string_view data, std::string* err) {
            const std::string tmp = path + ".tmp";
            const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd < 0) return fail(err, "cannot create " + tmp + ": " + std::strerror(errno));
            size_t off = 0;
            while (off < data.size()) {
                const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    const int e = errno;
                    ::close(fd);
                    ::unlink(tmp.c_str());
                    return fail(err, "write failed: " + tmp + ": " + std::strerror(e));
                }
                off += static_cast<size_t>(n);
            }
            if (::fsync(fd) != 0) {
                const int e = errno;
                ::close(fd);
                ::unlink(tmp.c_str());
                return fail(err, "fsync failed: " + tmp + ": " + std::strerror(e));
            }
            ::close(fd);
            if (::rename(tmp.c_str(), path.c_str()) != 0) {
                const int e = errno;
                ::unlink(tmp.c_str());
                return fail(err, "cannot rename " + tmp + " to " + path + ": " + std::strerror(e));
            }
            return true;
        }

// 段文件末尾的 8 字节就是它自己的校验和
        uint64_t trailer_checksum(const std::string& bytes) {
            uint64_t v = 0;
            if (bytes.size() >= 8) ByteReader(std::string_view(bytes).substr(bytes.size() - 8)).u64(&v);
            return v;
        }

        std::string seg_stem(uint64_t id) {
            char buf[40];
            std::snprintf(buf, sizeof buf, "seg-%06llu", static_cast<unsigned long long>(id));
            return buf;
        }

// 防止 MANIFEST 被篡改后借文件名读写目录之外的文件：名字必须是 seg-<这个段的 id>-<数字>.del
        bool valid_del_name(uint64_t id, const std::string& name) {
            const std::string prefix = seg_stem(id) + "-";
            if (name.size() <= prefix.size() + 4 || name.size() > kMaxName) return false;
            if (name.compare(0, prefix.size(), prefix) != 0) return false;
            if (name.compare(name.size() - 4, 4, ".del") != 0) return false;
            for (size_t i = prefix.size(); i + 4 < name.size(); ++i)
                if (name[i] < '0' || name[i] > '9') return false;
            return true;
        }

        bool load_segment(const std::string& dir, const ManifestEntry& e, std::shared_ptr<const Index>* out, std::string* err) {
            std::string bytes, ferr;
            if (!read_file(dir + "/" + segment_file_name(e.id), &bytes, &ferr)) return fail(err, ferr);
            const std::string who = "segment " + std::to_string(e.id);
            if (trailer_checksum(bytes) != e.checksum) return fail(err, who + " does not match the manifest (checksum differs)");
            auto idx = std::make_shared<Index>();
            if (!Index::deserialize(bytes, idx.get(), &ferr)) return fail(err, who + ": " + ferr);
            if (!idx->has_positions()) return fail(err, who + " has no position data (version-1 file)");
            if (idx->num_docs() != e.docs)
                return fail(err, who + " has " + std::to_string(idx->num_docs()) + " documents but the manifest says " +
                                 std::to_string(e.docs));
            *out = idx;
            return true;
        }

        bool load_deletes(const std::string& dir, const ManifestEntry& e, const Index& idx,
                          std::shared_ptr<const DeleteSet>* out, std::string* err) {
            out->reset();
            if (e.del_name.empty()) return true;
            std::string bytes, ferr;
            if (!read_file(dir + "/" + e.del_name, &bytes, &ferr)) return fail(err, ferr);
            DeleteSet ds;
            if (!DeleteSet::deserialize(bytes, idx.num_docs(), &ds, &ferr)) return fail(err, e.del_name + ": " + ferr);
            *out = std::shared_ptr<const DeleteSet>(new DeleteSet(std::move(ds)));
            return true;
        }

        std::shared_ptr<const IndexSnapshot> make_snapshot(const std::vector<WriterSegment>& segs, uint64_t gen,
                                                           std::string* err) {
            std::vector<IndexSnapshot::Segment> out;
            for (const WriterSegment& s : segs) {
                IndexSnapshot::Segment seg;
                seg.id = s.id;
                seg.index = s.index;
                seg.checksum = s.checksum;
                seg.del_name = s.del_name;
                if (s.dead.count() > 0) seg.dead = std::shared_ptr<const DeleteSet>(new DeleteSet(s.dead));
                out.push_back(std::move(seg));
            }
            return IndexSnapshot::build(std::move(out), gen, err);
        }

    }  // namespace

// ---------- MANIFEST ----------

    std::string segment_file_name(uint64_t id) { return seg_stem(id) + ".idx"; }

    std::string delete_file_name(uint64_t id, uint64_t generation) {
        return seg_stem(id) + "-" + std::to_string(generation) + ".del";
    }

    std::string serialize_manifest(const Manifest& m) {
        ByteWriter w;
        w.bytes(std::string_view("MCMF", 4));
        w.u32(1);
        w.varint(m.generation);
        w.varint(m.next_id);
        w.str(m.watermark);
        w.varint(m.segments.size());
        for (const ManifestEntry& e : m.segments) {
            w.varint(e.id);
            w.varint(e.docs);
            w.u64(e.checksum);
            w.str(e.del_name);
        }
        const std::string body = w.take();
        ByteWriter out;
        out.bytes(body);
        out.u64(fnv1a64(body));
        return out.take();
    }

    bool parse_manifest(std::string_view bytes, Manifest* out, std::string* err) {
        if (bytes.size() < 4 + 4 + 8) return fail(err, "manifest too short");
        const std::string_view body = bytes.substr(0, bytes.size() - 8);
        uint64_t stored = 0;
        ByteReader(bytes.substr(bytes.size() - 8)).u64(&stored);
        if (fnv1a64(body) != stored) return fail(err, "manifest checksum mismatch (corrupted or truncated)");

        ByteReader r(body);
        std::string_view magic;
        uint32_t version = 0;
        r.bytes(4, &magic);
        if (magic != std::string_view("MCMF", 4)) return fail(err, "bad magic: not a minicrawler manifest");
        if (!r.u32(&version) || version != 1) return fail(err, "unsupported manifest version");

        Manifest m;
        uint64_t n = 0;
        if (!r.varint(&m.generation) || !r.varint(&m.next_id) || !r.str(&m.watermark, kMaxName) || !r.varint(&n))
            return fail(err, "truncated manifest header");
        if (m.next_id == 0) return fail(err, "bad next segment id");
        if (n > r.remaining() / 11) return fail(err, "bad segment count");  // 每个条目至少 11 字节

        std::set<uint64_t> ids;
        for (uint64_t i = 0; i < n; ++i) {
            ManifestEntry e;
            if (!r.varint(&e.id) || !r.varint(&e.docs) || !r.u64(&e.checksum) || !r.str(&e.del_name, kMaxName))
                return fail(err, "truncated segment entry");
            if (e.id == 0 || e.id >= m.next_id) return fail(err, "segment id out of range");
            if (!ids.insert(e.id).second) return fail(err, "duplicate segment id");
            if (e.docs == 0 || e.docs >= 0xFFFFFFFFull) return fail(err, "bad document count");
            if (!e.del_name.empty() && !valid_del_name(e.id, e.del_name)) return fail(err, "invalid delete file name");
            m.segments.push_back(std::move(e));
        }
        if (r.remaining() != 0) return fail(err, "trailing bytes in manifest");
        *out = std::move(m);
        return true;
    }

    bool read_manifest_file(const std::string& path, Manifest* out, std::string* err) {
        std::string bytes;
        if (!read_file(path, &bytes, err)) return false;
        return parse_manifest(bytes, out, err);
    }

// ---------- 读者 ----------

    namespace {

        std::shared_ptr<const IndexSnapshot> try_read(const std::string& dir, const std::shared_ptr<const IndexSnapshot>& prev,
                                                      ReloadReport* rep, std::string* err, bool* retryable) {
            Manifest m;
            if (!read_manifest_file(dir + "/" + kManifestName, &m, err)) {
                *err = "MANIFEST: " + *err;
                return nullptr;
            }
            rep->generation = m.generation;

            std::vector<IndexSnapshot::Segment> segs;
            for (const ManifestEntry& ent : m.segments) {
                IndexSnapshot::Segment s;
                s.id = ent.id;
                s.checksum = ent.checksum;
                s.del_name = ent.del_name;
                const IndexSnapshot::Segment* old = prev ? prev->find_segment(ent.id) : nullptr;

                // 段文件不可变，id 永不复用；再加上校验和，三者都对得上就可以放心复用
                const bool same_segment = old && old->checksum == ent.checksum && old->index && old->index->num_docs() == ent.docs;
                if (same_segment) {
                    s.index = old->index;
                    ++rep->reused;
                } else {
                    if (!load_segment(dir, ent, &s.index, err)) {
                        *retryable = err->find("cannot open") != std::string::npos;  // 多半是写入者刚好清理掉了旧文件
                        return nullptr;
                    }
                    ++rep->loaded;
                }
                if (!ent.del_name.empty()) {
                    if (same_segment && old->del_name == ent.del_name && old->dead) {
                        s.dead = old->dead;  // 删除文件同名 = 同内容
                    } else {
                        if (!load_deletes(dir, ent, *s.index, &s.dead, err)) {
                            *retryable = err->find("cannot open") != std::string::npos;
                            return nullptr;
                        }
                        ++rep->deletes_loaded;
                    }
                }
                segs.push_back(std::move(s));
            }
            return IndexSnapshot::build(std::move(segs), m.generation, err);
        }

    }  // namespace

    bool read_index_dir(const std::string& dir, const std::shared_ptr<const IndexSnapshot>& prev,
                        std::shared_ptr<const IndexSnapshot>* out, std::string* err, ReloadReport* report) {
        std::string last_err = "unknown error";
        for (int attempt = 0; attempt < 3; ++attempt) {
            bool retryable = false;
            ReloadReport rep;
            std::string e;
            std::shared_ptr<const IndexSnapshot> snap = try_read(dir, prev, &rep, &e, &retryable);
            if (snap) {
                *out = snap;
                if (report) *report = rep;
                return true;
            }
            last_err = e;
            if (!retryable) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20 * (attempt + 1)));
        }
        return fail(err, last_err);
    }

// ---------- 写入者 ----------

    IndexWriter::~IndexWriter() {
        if (lock_fd_ >= 0) ::close(lock_fd_);  // 关闭文件描述符会释放 flock
    }

    bool IndexWriter::open(const std::string& dir, WriterOptions opt, std::unique_ptr<IndexWriter>* out, std::string* err) {
        opt.max_segments = std::max<size_t>(1, opt.max_segments);
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec) return fail(err, "cannot create " + dir + ": " + ec.message());

        std::unique_ptr<IndexWriter> w(new IndexWriter(dir, opt));
        w->lock_fd_ = ::open((dir + "/" + kLockName).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (w->lock_fd_ < 0) return fail(err, "cannot open the lock file in " + dir + ": " + std::strerror(errno));
        if (::flock(w->lock_fd_, LOCK_EX | LOCK_NB) != 0)
            return fail(err, "index directory " + dir + " is locked by another writer");

        std::string e;
        const std::string mpath = dir + "/" + kManifestName;
        if (fs::exists(mpath, ec)) {
            Manifest m;
            if (!read_manifest_file(mpath, &m, &e)) return fail(err, "MANIFEST: " + e);
            for (const ManifestEntry& ent : m.segments) {
                WriterSegment s;
                s.id = ent.id;
                s.checksum = ent.checksum;
                s.del_name = ent.del_name;
                if (!load_segment(dir, ent, &s.index, &e)) return fail(err, e);
                std::shared_ptr<const DeleteSet> dead;
                if (!load_deletes(dir, ent, *s.index, &dead, &e)) return fail(err, e);
                s.dead = dead ? *dead : DeleteSet(s.index->num_docs());
                w->segs_.push_back(std::move(s));
            }
            w->generation_ = m.generation;
            w->next_id_ = m.next_id;
            w->watermark_ = m.watermark;
        }
        w->rebuild_url_map();
        w->snapshot_ = make_snapshot(w->segs_, w->generation_, &e);
        if (!w->snapshot_) return fail(err, e);
        w->gc();  // 上次提交到一半崩溃留下的文件
        *out = std::move(w);
        return true;
    }

    void IndexWriter::rebuild_url_map() {
        url_map_.clear();
        for (size_t i = 0; i < segs_.size(); ++i) {
            const WriterSegment& s = segs_[i];
            for (uint32_t d = 0; d < s.index->num_docs(); ++d)
                if (!s.dead.test(d)) url_map_[s.index->doc(d).url] = {i, d};
        }
    }

    bool IndexWriter::remove_committed(const std::string& url) {
        auto it = url_map_.find(url);
        if (it == url_map_.end()) return false;
        WriterSegment& s = segs_[it->second.first];
        s.dead.set(it->second.second);
        s.dirty = true;
        url_map_.erase(it);
        return true;
    }

    bool IndexWriter::add(const std::string& url, const std::string& title, const std::string& text) {
        bool replaced = remove_committed(url);  // 旧版本打上删除标记
        auto it = pending_pos_.find(url);
        if (it != pending_pos_.end()) {
            pending_[it->second] = Pending{url, title, text, false};
            return true;
        }
        pending_pos_[url] = pending_.size();
        pending_.push_back(Pending{url, title, text, false});
        return replaced;
    }

    bool IndexWriter::remove(const std::string& url) {
        bool existed = remove_committed(url);
        auto it = pending_pos_.find(url);
        if (it != pending_pos_.end()) {
            pending_[it->second].removed = true;
            pending_pos_.erase(it);
            existed = true;
        }
        return existed;
    }

    size_t IndexWriter::pending_docs() const {
        return static_cast<size_t>(
                std::count_if(pending_.begin(), pending_.end(), [](const Pending& p) { return !p.removed; }));
    }

    void IndexWriter::set_watermark(const std::string& w) {
        if (w == watermark_) return;
        watermark_ = w;
        watermark_dirty_ = true;
    }

    std::vector<size_t> IndexWriter::pick_merge(const std::vector<WriterSegment>& segs, const WriterOptions& o) {
        // 1) 垃圾太多的段单独压缩（压缩之后它的删除比例是 0，所以一定会终止）
        for (size_t i = 0; i < segs.size(); ++i) {
            const size_t total = segs[i].index->num_docs(), dead = segs[i].dead.count();
            if (total > 0 && dead > 0 && static_cast<double>(dead) / static_cast<double>(total) > o.max_deleted_ratio)
                return {i};
        }
        // 2) 段太多：合并活文档最少的几个，使合并之后恰好等于上限
        const size_t cap = std::max<size_t>(1, o.max_segments);
        if (segs.size() <= cap) return {};
        const size_t take = segs.size() - cap + 1;  // 至少是 2
        std::vector<size_t> order(segs.size());
        std::iota(order.begin(), order.end(), size_t{0});
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return segs[a].index->num_docs() - segs[a].dead.count() < segs[b].index->num_docs() - segs[b].dead.count();
        });
        order.resize(take);
        std::sort(order.begin(), order.end());
        return order;
    }

    bool IndexWriter::commit(std::string* err) { return commit_impl(false, err); }
    bool IndexWriter::force_merge(std::string* err) { return commit_impl(true, err); }

    bool IndexWriter::commit_impl(bool force_merge, std::string* err) {
        // 没有任何变化就什么都不做（不要白白制造一代）
        const bool has_pending = pending_docs() > 0;
        const bool has_dirty =
                std::any_of(segs_.begin(), segs_.end(), [](const WriterSegment& s) { return s.dirty; });
        const bool merge_needed =
                force_merge ? (segs_.size() > 1 || (segs_.size() == 1 && segs_[0].dead.count() > 0))
                            : !pick_merge(segs_, opt_).empty();
        if (!has_pending && !has_dirty && !merge_needed && !watermark_dirty_) {
            pending_.clear();
            pending_pos_.clear();
            return true;
        }

        std::vector<WriterSegment> next = segs_;  // 在副本上做：失败时 segs_ 一点没变
        uint64_t next_id = next_id_;
        const uint64_t gen = generation_ + 1;
        std::vector<std::string> written;  // 本次新建的文件，失败时尽力删掉
        std::string e;
        auto bail = [&](const std::string& msg) {
            for (const std::string& f : written) ::unlink(f.c_str());
            return fail(err, msg);
        };

        // 1) 待提交的文档 -> 一个新段
        if (has_pending) {
            Index seg;
            for (const Pending& p : pending_)
                if (!p.removed) seg.add(p.url, p.title, p.text);
            WriterSegment s;
            s.id = next_id++;
            const std::string bytes = seg.serialize();
            const std::string path = dir_ + "/" + segment_file_name(s.id);
            if (!write_file_durable(path, bytes, &e)) return bail(e);
            written.push_back(path);
            s.checksum = trailer_checksum(bytes);
            s.index = std::shared_ptr<const Index>(new Index(std::move(seg)));
            s.dead = DeleteSet(s.index->num_docs());
            next.push_back(std::move(s));
        }

        // 2) 整段都被删光的段直接丢掉（文件之后由 GC 清理）
        next.erase(std::remove_if(next.begin(), next.end(),
                                  [](const WriterSegment& s) { return s.dead.count() >= s.index->num_docs(); }),
                   next.end());

        // 3) 合并：结果段放在被合并的第一个段的位置上，段的顺序保持稳定
        auto do_merge = [&](const std::vector<size_t>& pick) -> bool {
            std::vector<Index::MergeSource> srcs;
            for (size_t i : pick) srcs.push_back({next[i].index.get(), &next[i].dead});
            Index merged;
            if (!Index::merge(srcs, &merged, &e)) return false;
            WriterSegment m;
            m.id = next_id++;
            const std::string bytes = merged.serialize();
            const std::string path = dir_ + "/" + segment_file_name(m.id);
            if (!write_file_durable(path, bytes, &e)) return false;
            written.push_back(path);
            m.checksum = trailer_checksum(bytes);
            m.index = std::shared_ptr<const Index>(new Index(std::move(merged)));
            m.dead = DeleteSet(m.index->num_docs());
            for (size_t j = pick.size(); j-- > 0;) next.erase(next.begin() + static_cast<std::ptrdiff_t>(pick[j]));
            next.insert(next.begin() + static_cast<std::ptrdiff_t>(pick[0]), std::move(m));
            return true;
        };
        if (force_merge) {
            size_t dead_total = 0;
            for (const WriterSegment& s : next) dead_total += s.dead.count();
            if (next.size() > 1 || (next.size() == 1 && dead_total > 0)) {
                std::vector<size_t> all(next.size());
                std::iota(all.begin(), all.end(), size_t{0});
                if (!do_merge(all)) return bail(e);
            }
        } else {
            for (std::vector<size_t> pick = pick_merge(next, opt_); !pick.empty(); pick = pick_merge(next, opt_))
                if (!do_merge(pick)) return bail(e);
        }

        // 4) 删除标记有改动、且没被合并掉的段：写新的删除文件（文件名带代数，所以从不覆盖旧文件）
        for (WriterSegment& s : next) {
            if (!s.dirty) continue;
            s.del_name = delete_file_name(s.id, gen);
            const std::string path = dir_ + "/" + s.del_name;
            if (!write_file_durable(path, s.dead.serialize(), &e)) return bail(e);
            written.push_back(path);
            s.dirty = false;
        }

        // 5) 新的快照先构造好（失败就在这里放弃），然后换上新的 MANIFEST：这一步是提交点
        std::shared_ptr<const IndexSnapshot> snap = make_snapshot(next, gen, &e);
        if (!snap) return bail(e);

        Manifest m;
        m.generation = gen;
        m.next_id = next_id;
        m.watermark = watermark_;
        for (const WriterSegment& s : next) m.segments.push_back({s.id, s.index->num_docs(), s.checksum, s.del_name});

        const std::string mpath = dir_ + "/" + kManifestName;
        std::error_code ec;
        if (fs::exists(mpath, ec))  // 上一代留一份副本：慢读者可能还在用它引用的文件，GC 会保留它们
            fs::copy_file(mpath, dir_ + "/" + kPrevName, fs::copy_options::overwrite_existing, ec);
        if (!write_file_durable(mpath, serialize_manifest(m), &e)) return bail(e);
        fsync_dir(dir_);

        // 6) 已经提交成功：换上新状态
        segs_ = std::move(next);
        next_id_ = next_id;
        generation_ = gen;
        watermark_dirty_ = false;
        pending_.clear();
        pending_pos_.clear();
        rebuild_url_map();
        snapshot_ = std::move(snap);
        gc();
        return true;
    }

// 删掉没有被"当前这一代"和"上一代"引用的段文件、删除文件和临时文件
    void IndexWriter::gc() {
        std::set<std::string> keep = {kManifestName, kPrevName, kLockName};
        for (const WriterSegment& s : segs_) {
            keep.insert(segment_file_name(s.id));
            if (!s.del_name.empty()) keep.insert(s.del_name);
        }
        Manifest prev;
        std::string ignored;
        if (read_manifest_file(dir_ + "/" + kPrevName, &prev, &ignored))
            for (const ManifestEntry& e : prev.segments) {
                keep.insert(segment_file_name(e.id));
                if (!e.del_name.empty()) keep.insert(e.del_name);
            }

        std::error_code ec;
        std::vector<fs::path> doomed;
        for (fs::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            const bool ours = name.rfind("seg-", 0) == 0 || (name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0);
            if (ours && !keep.count(name)) doomed.push_back(it->path());
        }
        for (const fs::path& p : doomed) fs::remove(p, ec);
    }

    std::vector<std::string> IndexWriter::urls() const {
        std::vector<std::string> out;
        out.reserve(url_map_.size() + pending_pos_.size());
        for (const auto& kv : url_map_)
            out.push_back(kv.first);
        for (const auto& kv : pending_pos_)
            out.push_back(kv.first);            // add() 会先把已提交的同名文档标记删除，所以两边不会重复
        return out;
    }

}  // namespace mc