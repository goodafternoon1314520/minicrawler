// 目录，写入者，读者

#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "search/delete_set.h"
#include "search/index.h"
#include "search/segments.h"

namespace mc {

    constexpr const char* kManifestName = "MANIFEST";

    struct ManifestEntry {
        uint64_t id = 0;
        uint64_t docs = 0;
        uint64_t checksum = 0;  // 段文件末尾的校验和
        std::string del_name;   // 空 = 没有删除标记；否则必须是 delete_file_name(id, 某一代)
    };

// MANIFEST：
//   "MCMF" u32 version(=1)  generation  next_id  watermark(str)  num_segments
//   num_segments 个: id  docs  u64 checksum  del_name(str)       （数组里的顺序就是搜索时的段顺序）
//   u64 校验和
    struct Manifest {
        uint64_t generation = 0;  // 每次提交 +1
        uint64_t next_id = 1;     // 下一个新段的 id；只增不减，所以段 id 永远不会被复用
        std::string watermark;    // 调用方自己用的备注，比如"上次同步到的时间"
        std::vector<ManifestEntry> segments;
    };

    std::string serialize_manifest(const Manifest& m);
    bool parse_manifest(std::string_view bytes, Manifest* out, std::string* err);  // 逐项校验，包括文件名
    bool read_manifest_file(const std::string& path, Manifest* out, std::string* err);
    std::string segment_file_name(uint64_t id);
    std::string delete_file_name(uint64_t id, uint64_t generation);

    struct ReloadReport {
        size_t reused = 0;          // 直接复用上一份快照里的段
        size_t loaded = 0;          // 新读入的段
        size_t deletes_loaded = 0;  // 新读入的删除文件
        uint64_t generation = 0;
    };

// 读取目录里当前的这一代，构造快照。prev 非空时，id 和校验和都没变的段不再读文件，直接复用。
// 读到一半发现文件被写入者清理掉了（cannot open），会重新读 MANIFEST 再试，最多 3 次。
    bool read_index_dir(const std::string& dir, const std::shared_ptr<const IndexSnapshot>& prev,
                        std::shared_ptr<const IndexSnapshot>* out, std::string* err, ReloadReport* report = nullptr);

    struct WriterOptions {
        size_t max_segments = 8;         // 提交之后段数不会超过它（至少 1）
        double max_deleted_ratio = 0.3;  // 一个段里被删除的文档超过这个比例，就单独压缩它
    };

// 写入者内部用的段状态
    struct WriterSegment {
        uint64_t id = 0;
        std::shared_ptr<const Index> index;
        uint64_t checksum = 0;
        DeleteSet dead;
        std::string del_name;
        bool dirty = false;  // 删除标记有改动，下次提交要写新的删除文件
    };

// 同一个目录同一时刻只能有一个写入者（flock）。add/remove 只改内存里的待提交状态，
// commit() 才会让读者看到变化，而且是整体地、原子地看到。非线程安全：只能在一个线程里使用。
    class IndexWriter {
    public:
        ~IndexWriter();
        IndexWriter(const IndexWriter&) = delete;
        IndexWriter& operator=(const IndexWriter&) = delete;

        // 目录不存在会创建。打开时会清理上次崩溃留下的没人引用的文件。
        static bool open(const std::string& dir, WriterOptions opt, std::unique_ptr<IndexWriter>* out, std::string* err);

        // 加入文档。URL 已经存在（已提交的或待提交的）就替换它，返回 true 表示发生了替换。
        bool add(const std::string& url, const std::string& title, const std::string& text);
        bool remove(const std::string& url);  // 返回 true 表示确实有这个 URL

        // 待提交的文档变成一个新段、写出删除标记、按策略合并、原子地换上新的 MANIFEST、清理旧文件。
        // 失败时内存状态不变，可以重试。没有任何变化时什么都不做。
        bool commit(std::string* err);
        // 提交，然后把所有段合并成一个（并彻底清掉已删除的文档）
        bool force_merge(std::string* err);

        void set_watermark(const std::string& w);
        const std::string& watermark() const { return watermark_; }
        size_t pending_docs() const;
        uint64_t generation() const { return generation_; }
        std::shared_ptr<const IndexSnapshot> snapshot() const { return snapshot_; }  // 最近一次提交的状态

        std::vector<std::string> urls() const;          // 已提交且活着的 + 待提交的

    private:
        struct Pending {
            std::string url, title, text;
            bool removed = false;
        };

        IndexWriter(std::string dir, WriterOptions opt) : dir_(std::move(dir)), opt_(opt) {}
        bool commit_impl(bool force_merge, std::string* err);
        bool remove_committed(const std::string& url);
        void rebuild_url_map();
        void gc();
        static std::vector<size_t> pick_merge(const std::vector<WriterSegment>& segs, const WriterOptions& o);

        std::string dir_;
        WriterOptions opt_;
        int lock_fd_ = -1;
        std::vector<WriterSegment> segs_;
        uint64_t next_id_ = 1;
        uint64_t generation_ = 0;
        std::string watermark_;
        bool watermark_dirty_ = false;
        std::unordered_map<std::string, std::pair<size_t, uint32_t>> url_map_;  // 已提交且活着的文档：URL -> (段下标, 段内文档号)
        std::vector<Pending> pending_;
        std::unordered_map<std::string, size_t> pending_pos_;  // 待提交文档：URL -> pending_ 下标
        std::shared_ptr<const IndexSnapshot> snapshot_;
    };

}  // namespace mc