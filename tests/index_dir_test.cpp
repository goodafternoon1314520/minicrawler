#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "search/bytes.h"
#include "search/index_dir.h"
#include "search_compare.h"
#include "temp_dir.h"

namespace fs = std::filesystem;
using mc::IndexWriter;
using mc::QueryMode;
using mc::WriterOptions;

namespace {

    constexpr auto npos = std::string::npos;

    std::string slurp(const std::string& path) {
        std::ifstream f(path, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
    void spit(const std::string& path, const std::string& data) {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    std::string seal(const std::string& body) {
        mc::ByteWriter w;
        w.bytes(body);
        w.u64(mc::fnv1a64(body));
        return w.take();
    }

    std::unique_ptr<IndexWriter> open_writer(const std::string& dir, WriterOptions o = WriterOptions()) {
        std::unique_ptr<IndexWriter> w;
        std::string err;
        EXPECT_TRUE(IndexWriter::open(dir, o, &w, &err)) << err;
        return w;
    }

    std::shared_ptr<const mc::IndexSnapshot> read_dir(const std::string& dir,
                                                      const std::shared_ptr<const mc::IndexSnapshot>& prev = nullptr,
                                                      mc::ReloadReport* rep = nullptr) {
        std::shared_ptr<const mc::IndexSnapshot> snap;
        std::string err;
        EXPECT_TRUE(mc::read_index_dir(dir, prev, &snap, &err, rep)) << err;
        return snap;
    }

    size_t total(const mc::Searchable& s, const std::string& q) { return s.search(q, 0, QueryMode::kAnd, true).total; }

    size_t count_with_suffix(const std::string& dir, const std::string& suffix) {
        size_t n = 0;
        for (const auto& e : fs::directory_iterator(dir)) {
            const std::string name = e.path().filename().string();
            if (name.size() >= suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) ++n;
        }
        return n;
    }

// ---- 随机工作负载：用一个"模型"（按顺序的活文档列表）校验写入者 ----
    struct ModelDoc {
        std::string url, title, text;
    };

    ModelDoc random_doc(uint32_t& seed, const std::string& url) {
        auto rnd = [&seed](uint32_t m) {
            seed = seed * 1664525u + 1013904223u;
            return (seed >> 8) % m;
        };
        const char* cjk[] = {"搜索引擎", "数据库", "东京都", "京都"};
        ModelDoc d;
        d.url = url;
        if (rnd(3) == 0) d.title = "w" + std::to_string(rnd(12)) + " w" + std::to_string(rnd(12));
        for (uint32_t i = 0, n = 4 + rnd(26); i < n; ++i)
            d.text += (rnd(10) == 0 ? std::string(cjk[rnd(4)]) : "w" + std::to_string(rnd(12))) + " ";
        return d;
    }

// 每一批里每个 URL 最多出现一次：这样模型的顺序（幸存者在前，本批新增在后）和写入者的段顺序一致
    void apply_batches(IndexWriter& w, std::vector<ModelDoc>& model, uint32_t seed, int batches) {
        auto rnd = [&seed](uint32_t m) {
            seed = seed * 1664525u + 1013904223u;
            return (seed >> 8) % m;
        };
        for (int b = 0; b < batches; ++b) {
            std::set<std::string> used;
            for (uint32_t op = 0, n = 1 + rnd(6); op < n; ++op) {
                const std::string url = "u" + std::to_string(rnd(25));
                if (!used.insert(url).second) continue;
                model.erase(std::remove_if(model.begin(), model.end(), [&](const ModelDoc& d) { return d.url == url; }),
                            model.end());
                if (rnd(4) == 0) {
                    w.remove(url);
                } else {
                    ModelDoc d = random_doc(seed, url);
                    w.add(d.url, d.title, d.text);
                    model.push_back(std::move(d));
                }
            }
            std::string err;
            if (!w.commit(&err)) {
                ADD_FAILURE() << err;
                return;
            }
        }
    }

    mc::Index mono_of(const std::vector<ModelDoc>& model) {
        mc::Index idx;
        for (const ModelDoc& d : model) idx.add(d.url, d.title, d.text);
        return idx;
    }

// URL -> 分数。不依赖文档的先后顺序，所以合并之后（顺序可能变了）也能比较
    std::map<std::string, double> score_map(const mc::Searchable& s, const std::string& q, QueryMode mode, bool prox,
                                            size_t* total_out) {
        const auto r = s.search(q, std::numeric_limits<size_t>::max(), mode, prox);
        *total_out = r.total;
        std::map<std::string, double> m;
        for (const auto& h : r.hits) m[s.doc(h.doc).url] = h.score;
        return m;
    }

    class DirTest : public ::testing::Test {
    protected:
        TempDir td;
    };

}  // namespace

// ---------- MANIFEST ----------

namespace {
    mc::Manifest sample_manifest() {
        mc::Manifest m;
        m.generation = 7;
        m.next_id = 12;
        m.watermark = "1700000000";
        m.segments.push_back({3, 10, 0x1122334455667788ULL, ""});
        m.segments.push_back({9, 4, 42, mc::delete_file_name(9, 6)});
        return m;
    }
}  // namespace

TEST(ManifestTest, RoundTripIsCanonical) {
    const std::string bytes = mc::serialize_manifest(sample_manifest());
    mc::Manifest back;
    std::string err;
    ASSERT_TRUE(mc::parse_manifest(bytes, &back, &err)) << err;
    EXPECT_EQ(back.generation, 7u);
    EXPECT_EQ(back.next_id, 12u);
    EXPECT_EQ(back.watermark, "1700000000");
    ASSERT_EQ(back.segments.size(), 2u);
    EXPECT_EQ(back.segments[1].del_name, "seg-000009-6.del");
    EXPECT_EQ(mc::serialize_manifest(back), bytes);
}

TEST(ManifestTest, EveryTruncationAndByteFlipIsRejected) {
    const std::string bytes = mc::serialize_manifest(sample_manifest());
    mc::Manifest out;
    std::string err;
    for (size_t len = 0; len < bytes.size(); ++len) EXPECT_FALSE(mc::parse_manifest(bytes.substr(0, len), &out, &err)) << len;
    for (size_t i = 0; i < bytes.size(); ++i) {
        std::string bad = bytes;
        bad[i] = static_cast<char>(bad[i] ^ 0x01);
        EXPECT_FALSE(mc::parse_manifest(bad, &out, &err)) << i;
    }
}

TEST(ManifestTest, StructuralValidationBehindAValidChecksum) {
    auto parses = [](const mc::Manifest& m, std::string* err) {
        mc::Manifest out;
        return mc::parse_manifest(mc::serialize_manifest(m), &out, err);
    };
    mc::Manifest base;
    base.generation = 1;
    base.next_id = 5;
    base.segments.push_back({2, 3, 99, ""});
    std::string err;
    EXPECT_TRUE(parses(base, &err)) << err;

    auto m = base;
    m.next_id = 0;
    EXPECT_FALSE(parses(m, &err));
    m = base;
    m.segments[0].id = 5;  // 必须小于 next_id
    EXPECT_FALSE(parses(m, &err));
    EXPECT_NE(err.find("out of range"), npos) << err;
    m = base;
    m.segments[0].id = 0;
    EXPECT_FALSE(parses(m, &err));
    m = base;
    m.segments.push_back(m.segments[0]);
    EXPECT_FALSE(parses(m, &err));
    EXPECT_NE(err.find("duplicate"), npos) << err;
    m = base;
    m.segments[0].docs = 0;
    EXPECT_FALSE(parses(m, &err));
    EXPECT_NE(err.find("document count"), npos) << err;

    for (const char* bad : {"../../etc/passwd", "seg-000002-x.del", "seg-000003-1.del", "/abs.del", "seg-000002-1.dex"}) {
        m = base;
        m.segments[0].del_name = bad;  // 删除文件名必须是 seg-<这个段的 id>-<数字>.del：不能借它读写目录之外的文件
        EXPECT_FALSE(parses(m, &err)) << bad;
        EXPECT_NE(err.find("delete file name"), npos) << err;
    }
    m = base;
    m.segments[0].del_name = "seg-000002-1.del";
    EXPECT_TRUE(parses(m, &err)) << err;

    mc::ByteWriter w;  // 声称有一百万个段，文件里什么都没有：必须立刻拒绝
    w.bytes(std::string_view("MCMF", 4));
    w.u32(1);
    w.varint(1);
    w.varint(5);
    w.str("");
    w.varint(1000000);
    mc::Manifest out;
    EXPECT_FALSE(mc::parse_manifest(seal(w.take()), &out, &err));
    EXPECT_NE(err.find("segment count"), npos) << err;
}

// ---------- 写入者 ----------

TEST_F(DirTest, NothingIsVisibleUntilTheFirstCommit) {
    auto w = open_writer(td.path);
    ASSERT_TRUE(w);
    EXPECT_EQ(w->generation(), 0u);
    EXPECT_EQ(w->snapshot()->num_docs(), 0u);
    w->add("u1", "One", "hello world");
    EXPECT_EQ(w->pending_docs(), 1u);

    std::shared_ptr<const mc::IndexSnapshot> snap;
    std::string err;
    EXPECT_FALSE(mc::read_index_dir(td.path, nullptr, &snap, &err));  // 还没有 MANIFEST
    EXPECT_NE(err.find("MANIFEST"), npos) << err;

    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_EQ(w->generation(), 1u);
    EXPECT_EQ(w->pending_docs(), 0u);
    auto s = read_dir(td.path);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->generation(), 1u);
    EXPECT_EQ(s->num_segments(), 1u);
    EXPECT_EQ(total(*s, "hello"), 1u);
}

TEST_F(DirTest, UncommittedChangesStayInvisibleAndCommitIsAllOrNothing) {
    auto w = open_writer(td.path);
    std::string err;
    w->add("u1", "", "alpha");
    ASSERT_TRUE(w->commit(&err)) << err;

    w->add("u2", "", "beta");
    EXPECT_TRUE(w->remove("u1"));
    auto before = read_dir(td.path);
    EXPECT_EQ(total(*before, "alpha"), 1u);
    EXPECT_EQ(total(*before, "beta"), 0u);
    EXPECT_EQ(total(*w->snapshot(), "alpha"), 1u);  // 写入者自己的快照也要等到提交

    ASSERT_TRUE(w->commit(&err)) << err;
    auto after = read_dir(td.path);
    EXPECT_EQ(total(*after, "alpha"), 0u);
    EXPECT_EQ(total(*after, "beta"), 1u);
    EXPECT_EQ(total(*before, "alpha"), 1u);  // 已经拿到手的旧快照不受影响
}

TEST_F(DirTest, ReplacingAUrlMarksTheOldVersionDeleted) {
    WriterOptions o;
    o.max_deleted_ratio = 0.9;  // 不要在这个测试里触发压缩，才能看到删除标记
    auto w = open_writer(td.path, o);
    std::string err;
    w->add("u0", "", "tok0 common");
    w->add("u1", "", "oldword common");
    w->add("u2", "", "tok2 common");
    w->add("u3", "", "tok3 common");
    ASSERT_TRUE(w->commit(&err)) << err;

    EXPECT_TRUE(w->add("u1", "", "freshword common"));       // 替换：返回 true
    EXPECT_FALSE(w->add("brand-new", "", "novel common"));    // 新文档：返回 false
    ASSERT_TRUE(w->commit(&err)) << err;

    auto s = read_dir(td.path);
    EXPECT_EQ(s->num_segments(), 2u);
    EXPECT_EQ(s->deleted_docs(), 1u);
    EXPECT_EQ(total(*s, "oldword"), 0u);
    EXPECT_EQ(total(*s, "freshword"), 1u);
    EXPECT_EQ(total(*s, "common"), 5u);
    EXPECT_TRUE(fs::exists(td.file(mc::delete_file_name(1, 2))));  // 第 1 段在第 2 代有了删除文件
}

TEST_F(DirTest, PendingReplacementsAndRemovals) {
    auto w = open_writer(td.path);
    std::string err;
    w->add("a", "", "first");
    EXPECT_TRUE(w->add("a", "", "second"));  // 待提交的同一个 URL 再次出现：替换
    w->add("b", "", "bee");
    EXPECT_TRUE(w->remove("b"));
    EXPECT_FALSE(w->remove("b"));
    EXPECT_FALSE(w->remove("never-existed"));
    EXPECT_EQ(w->pending_docs(), 1u);
    ASSERT_TRUE(w->commit(&err)) << err;

    auto s = read_dir(td.path);
    EXPECT_EQ(s->num_docs(), 1u);
    EXPECT_EQ(total(*s, "second"), 1u);
    EXPECT_EQ(total(*s, "first"), 0u);
    EXPECT_EQ(total(*s, "bee"), 0u);
}

TEST_F(DirTest, CommitsWithoutChangesDoNotCreateGenerations) {
    auto w = open_writer(td.path);
    std::string err;
    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_EQ(w->generation(), 0u);
    EXPECT_FALSE(fs::exists(td.file(mc::kManifestName)));

    w->add("a", "", "x");
    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_EQ(w->generation(), 1u);
    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_EQ(w->generation(), 1u);

    w->add("tmp", "", "y");
    w->remove("tmp");  // 加了又删：没有任何变化
    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_EQ(w->generation(), 1u);

    w->set_watermark("mark");  // 只改水位线也是一次提交
    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_EQ(w->generation(), 2u);
    w->set_watermark("mark");  // 值没变：不算
    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_EQ(w->generation(), 2u);

    mc::Manifest m;
    ASSERT_TRUE(mc::read_manifest_file(td.file(mc::kManifestName), &m, &err)) << err;
    EXPECT_EQ(m.watermark, "mark");
    ASSERT_TRUE(w->force_merge(&err)) << err;  // 只有一个段、没有删除：没什么可合并的
    EXPECT_EQ(w->generation(), 2u);
}

TEST_F(DirTest, DeletesAreMarksUntilAMergeRemovesThem) {
    WriterOptions o;
    o.max_deleted_ratio = 0.9;
    auto w = open_writer(td.path, o);
    std::string err;
    for (int i = 0; i < 10; ++i) w->add("u" + std::to_string(i), "", "tok" + std::to_string(i) + " shared");
    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_TRUE(w->remove("u3"));
    EXPECT_TRUE(w->remove("u4"));
    ASSERT_TRUE(w->commit(&err)) << err;

    auto s = read_dir(td.path);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->num_segments(), 1u);
    EXPECT_EQ(s->num_docs(), 8u);
    EXPECT_EQ(s->deleted_docs(), 2u);
    EXPECT_EQ(count_with_suffix(td.path, ".del"), 1u);
    EXPECT_EQ(total(*s, "tok3"), 0u);
    EXPECT_EQ(total(*s, "shared"), 8u);

    ASSERT_TRUE(w->force_merge(&err)) << err;
    s = read_dir(td.path);
    EXPECT_EQ(s->num_segments(), 1u);
    EXPECT_EQ(s->num_docs(), 8u);
    EXPECT_EQ(s->deleted_docs(), 0u);
    EXPECT_EQ(total(*s, "shared"), 8u);
}

TEST_F(DirTest, MostlyDeletedSegmentsAreCompactedAndFullyDeletedOnesDropped) {
    auto w = open_writer(td.path);  // 默认：删除比例超过 30% 就压缩
    std::string err;
    for (int i = 0; i < 10; ++i) w->add("u" + std::to_string(i), "", "tok" + std::to_string(i) + " shared");
    ASSERT_TRUE(w->commit(&err)) << err;
    for (int i = 0; i < 4; ++i) w->remove("u" + std::to_string(i));  // 40%
    ASSERT_TRUE(w->commit(&err)) << err;
    auto s = read_dir(td.path);
    EXPECT_EQ(s->num_segments(), 1u);
    EXPECT_EQ(s->num_docs(), 6u);
    EXPECT_EQ(s->deleted_docs(), 0u);  // 已经压缩掉了
    EXPECT_EQ(count_with_suffix(td.path, ".del"), 0u);

    for (int i = 4; i < 10; ++i) w->remove("u" + std::to_string(i));  // 全删光
    ASSERT_TRUE(w->commit(&err)) << err;
    s = read_dir(td.path);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->num_segments(), 0u);
    EXPECT_EQ(s->num_docs(), 0u);
}

TEST_F(DirTest, OldFilesAreKeptForOneGenerationThenCollected) {
    auto w = open_writer(td.path);
    std::string err;
    auto exists = [&](uint64_t id) { return fs::exists(td.file(mc::segment_file_name(id))); };
    w->add("a", "", "x");
    ASSERT_TRUE(w->commit(&err)) << err;  // 第 1 代：段 1
    w->add("b", "", "y");
    ASSERT_TRUE(w->commit(&err)) << err;  // 第 2 代：段 1、2
    ASSERT_TRUE(w->force_merge(&err)) << err;  // 第 3 代：段 3（段 1、2 被合并掉了）
    EXPECT_TRUE(exists(1) && exists(2) && exists(3));  // 上一代（第 2 代）的读者可能还在用段 1、2

    w->add("c", "", "z");
    ASSERT_TRUE(w->commit(&err)) << err;  // 第 4 代：段 3、4；上一代只引用段 3
    EXPECT_FALSE(exists(1));
    EXPECT_FALSE(exists(2));
    EXPECT_TRUE(exists(3) && exists(4));
}

TEST_F(DirTest, MergingKeepsTheSegmentCountBounded) {
    WriterOptions o;
    o.max_segments = 3;
    auto w = open_writer(td.path, o);
    std::string err;
    for (int i = 0; i < 12; ++i) {
        w->add("u" + std::to_string(i), "", "tok" + std::to_string(i) + " shared");
        ASSERT_TRUE(w->commit(&err)) << err;
        EXPECT_LE(w->snapshot()->num_segments(), 3u) << "after commit " << i;
        EXPECT_EQ(w->snapshot()->num_docs(), static_cast<size_t>(i + 1));
    }
    auto s = read_dir(td.path);
    EXPECT_LE(s->num_segments(), 3u);
    for (int i = 0; i < 12; ++i) {
        const auto r = s->search("tok" + std::to_string(i), 5, QueryMode::kAnd, true);
        ASSERT_EQ(r.total, 1u) << i;
        EXPECT_EQ(s->doc(r.hits[0].doc).url, "u" + std::to_string(i));  // 合并之后文档号全变了，URL 仍然对得上
    }
}

TEST_F(DirTest, ReopeningRestoresTheStateAndTheUrlMap) {
    uint64_t gen = 0;
    {
        auto w = open_writer(td.path);
        std::string err;
        for (int i = 0; i < 5; ++i) w->add("u" + std::to_string(i), "", "tok" + std::to_string(i));
        ASSERT_TRUE(w->commit(&err)) << err;
        w->add("u5", "", "tok5");
        ASSERT_TRUE(w->commit(&err)) << err;
        w->set_watermark("w123");
        EXPECT_TRUE(w->remove("u1"));
        ASSERT_TRUE(w->commit(&err)) << err;
        gen = w->generation();
    }  // 写入者销毁：锁释放
    auto w = open_writer(td.path);
    ASSERT_TRUE(w);
    EXPECT_EQ(w->generation(), gen);
    EXPECT_EQ(w->watermark(), "w123");
    EXPECT_EQ(w->snapshot()->num_docs(), 5u);

    std::string err;
    EXPECT_TRUE(w->add("u0", "", "replacedtext"));  // 重新打开之后，URL -> 文档 的映射仍然是对的
    ASSERT_TRUE(w->commit(&err)) << err;
    auto s = read_dir(td.path);
    EXPECT_EQ(s->num_docs(), 5u);
    EXPECT_EQ(total(*s, "replacedtext"), 1u);
    EXPECT_EQ(total(*s, "tok0"), 0u);
}

TEST_F(DirTest, OnlyOneWriterAtATime) {
    auto w1 = open_writer(td.path);
    std::unique_ptr<IndexWriter> w2;
    std::string err;
    EXPECT_FALSE(IndexWriter::open(td.path, WriterOptions(), &w2, &err));
    EXPECT_NE(err.find("locked"), npos) << err;
    w1.reset();
    EXPECT_TRUE(IndexWriter::open(td.path, WriterOptions(), &w2, &err)) << err;
}

TEST_F(DirTest, FailedCommitChangesNothingAndCanBeRetried) {
    auto w = open_writer(td.path);
    w->add("u1", "t", "retryword");
    const std::string moved = td.path + ".moved";
    fs::rename(td.path, moved);  // 让写文件失败
    std::string err;
    EXPECT_FALSE(w->commit(&err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(w->generation(), 0u);
    EXPECT_EQ(w->pending_docs(), 1u);  // 待提交的文档还在

    fs::rename(moved, td.path);
    ASSERT_TRUE(w->commit(&err)) << err;
    EXPECT_EQ(total(*read_dir(td.path), "retryword"), 1u);
}

TEST_F(DirTest, GarbageFromACrashedWriterIsCleanedUp) {
    spit(td.file("seg-000099.idx"), "x");
    spit(td.file("seg-000099-3.del"), "x");
    spit(td.file("seg-000005.idx.tmp"), "x");
    spit(td.file("MANIFEST.tmp"), "x");
    spit(td.file("unrelated.txt"), "keep me");
    auto w = open_writer(td.path);
    ASSERT_TRUE(w);
    EXPECT_FALSE(fs::exists(td.file("seg-000099.idx")));
    EXPECT_FALSE(fs::exists(td.file("seg-000099-3.del")));
    EXPECT_FALSE(fs::exists(td.file("seg-000005.idx.tmp")));
    EXPECT_FALSE(fs::exists(td.file("MANIFEST.tmp")));
    EXPECT_TRUE(fs::exists(td.file("unrelated.txt")));  // 不认识的文件不碰
}

// ---------- 读者 ----------

TEST_F(DirTest, ReaderReusesSegmentsAndDeleteFilesThatDidNotChange) {
    WriterOptions o;
    o.max_deleted_ratio = 0.9;
    auto w = open_writer(td.path, o);
    std::string err;
    for (int i = 0; i < 5; ++i) w->add("u" + std::to_string(i), "", "tok" + std::to_string(i));
    ASSERT_TRUE(w->commit(&err)) << err;

    mc::ReloadReport rep;
    auto s1 = read_dir(td.path, nullptr, &rep);
    EXPECT_EQ(rep.loaded, 1u);
    EXPECT_EQ(rep.reused, 0u);

    w->add("u5", "", "tok5");
    ASSERT_TRUE(w->commit(&err)) << err;
    auto s2 = read_dir(td.path, s1, &rep);
    EXPECT_EQ(rep.reused, 1u);
    EXPECT_EQ(rep.loaded, 1u);
    EXPECT_EQ(s2->segment(0).index.get(), s1->segment(0).index.get());  // 同一个对象，没有重新读文件

    auto s3 = read_dir(td.path, s2, &rep);  // 什么都没变
    EXPECT_EQ(rep.reused, 2u);
    EXPECT_EQ(rep.loaded, 0u);

    EXPECT_TRUE(w->remove("u0"));  // 只多了一个删除文件
    ASSERT_TRUE(w->commit(&err)) << err;
    auto s4 = read_dir(td.path, s3, &rep);
    EXPECT_EQ(rep.reused, 2u);
    EXPECT_EQ(rep.loaded, 0u);
    EXPECT_EQ(rep.deletes_loaded, 1u);
    EXPECT_EQ(s4->segment(0).index.get(), s3->segment(0).index.get());
    EXPECT_EQ(total(*s4, "tok0"), 0u);

    auto s5 = read_dir(td.path, s4, &rep);
    EXPECT_EQ(rep.deletes_loaded, 0u);
    EXPECT_EQ(s5->segment(0).dead.get(), s4->segment(0).dead.get());
}

TEST_F(DirTest, ChecksumsStopAReaderFromReusingASegmentOfAReplacedDirectory) {
    TempDir other;
    auto w1 = open_writer(td.path);
    auto w2 = open_writer(other.path);
    std::string err;
    w1->add("a", "", "alphaword");
    ASSERT_TRUE(w1->commit(&err)) << err;
    w2->add("b", "", "betaword");
    ASSERT_TRUE(w2->commit(&err)) << err;  // 两个目录里的段 id 都是 1，但内容不同

    auto s1 = read_dir(td.path);
    fs::copy_file(other.file(mc::kManifestName), td.file(mc::kManifestName), fs::copy_options::overwrite_existing);
    fs::copy_file(other.file(mc::segment_file_name(1)), td.file(mc::segment_file_name(1)),
                  fs::copy_options::overwrite_existing);

    mc::ReloadReport rep;
    auto s2 = read_dir(td.path, s1, &rep);
    EXPECT_EQ(rep.reused, 0u);  // id 一样，但校验和不一样：必须重新读
    EXPECT_EQ(rep.loaded, 1u);
    EXPECT_EQ(total(*s2, "betaword"), 1u);
    EXPECT_EQ(total(*s2, "alphaword"), 0u);
}

TEST_F(DirTest, CorruptionAndMissingFilesAreDetected) {
    WriterOptions o;
    o.max_deleted_ratio = 0.9;
    std::string seg_path = td.file(mc::segment_file_name(1));
    std::string manifest_path = td.file(mc::kManifestName);
    {
        auto w = open_writer(td.path, o);
        std::string err;
        for (int i = 0; i < 4; ++i) w->add("u" + std::to_string(i), "", "tok" + std::to_string(i));
        ASSERT_TRUE(w->commit(&err)) << err;
        w->remove("u0");
        ASSERT_TRUE(w->commit(&err)) << err;
    }
    std::shared_ptr<const mc::IndexSnapshot> snap;
    std::string err;
    ASSERT_TRUE(mc::read_index_dir(td.path, nullptr, &snap, &err)) << err;

    const std::string seg_orig = slurp(seg_path), man_orig = slurp(manifest_path);
    std::string bad = seg_orig;
    bad[bad.size() / 2] = static_cast<char>(bad[bad.size() / 2] ^ 0x01);  // 段文件中间的一个字节坏了
    spit(seg_path, bad);
    EXPECT_FALSE(mc::read_index_dir(td.path, nullptr, &snap, &err));
    EXPECT_NE(err.find("checksum"), npos) << err;
    spit(seg_path, seg_orig);

    bad = man_orig;
    bad[bad.size() / 2] = static_cast<char>(bad[bad.size() / 2] ^ 0x01);
    spit(manifest_path, bad);
    EXPECT_FALSE(mc::read_index_dir(td.path, nullptr, &snap, &err));
    EXPECT_NE(err.find("MANIFEST"), npos) << err;
    std::unique_ptr<IndexWriter> w;
    EXPECT_FALSE(IndexWriter::open(td.path, o, &w, &err));  // 写入者也不会在一个损坏的目录上继续写
    spit(manifest_path, man_orig);

    ASSERT_TRUE(mc::read_index_dir(td.path, nullptr, &snap, &err)) << err;  // 恢复之后一切正常
    EXPECT_EQ(snap->num_docs(), 3u);

    fs::remove(td.file(mc::delete_file_name(1, 2)));  // 缺了删除文件
    EXPECT_FALSE(mc::read_index_dir(td.path, nullptr, &snap, &err));
    EXPECT_NE(err.find(".del"), npos) << err;
    fs::remove(seg_path);  // 缺了段文件（读者会重试几次，每次都读不到）
    EXPECT_FALSE(mc::read_index_dir(td.path, nullptr, &snap, &err));
    EXPECT_NE(err.find("cannot open"), npos) << err;
}

// ---------- 随机工作负载 ----------

TEST_F(DirTest, WithoutMergingTheDirectoryMatchesAMonolithExactly) {
    WriterOptions o;
    o.max_segments = 100000;
    o.max_deleted_ratio = 2.0;  // 永远不触发合并，所以文档的先后顺序和模型完全一致
    auto w = open_writer(td.path, o);
    std::vector<ModelDoc> model;
    apply_batches(*w, model, 99, 25);
    const mc::Index mono = mono_of(model);
    ASSERT_EQ(w->snapshot()->num_docs(), mono.num_docs());
    auto disk = read_dir(td.path);
    ASSERT_TRUE(disk);

    std::vector<std::string> qs = standard_queries();
    for (const std::string& q : generated_queries(7, 40)) qs.push_back(q);
    for (const std::string& q : qs) {
        expect_same_results(*w->snapshot(), mono, q);  // 写入者的内存快照
        expect_same_results(*disk, mono, q);           // 从磁盘读出来的快照
        if (HasFatalFailure()) return;
    }
}

TEST_F(DirTest, WithAggressiveMergingEveryDocumentStillScoresExactlyLikeTheMonolith) {
    WriterOptions o;
    o.max_segments = 2;
    o.max_deleted_ratio = 0.2;
    auto w = open_writer(td.path, o);
    std::vector<ModelDoc> model;
    apply_batches(*w, model, 123, 40);
    const mc::Index mono = mono_of(model);
    EXPECT_LE(w->snapshot()->num_segments(), 2u);
    ASSERT_EQ(w->snapshot()->num_docs(), mono.num_docs());
    auto disk = read_dir(td.path);

    std::vector<std::string> qs = standard_queries();
    for (const std::string& q : generated_queries(11, 40)) qs.push_back(q);
    for (const std::string& q : qs)
        for (QueryMode mode : {QueryMode::kAnd, QueryMode::kOr})
            for (bool prox : {true, false}) {
                size_t ta = 0, tb = 0, tc = 0;
                const auto a = score_map(mono, q, mode, prox, &ta);
                const auto b = score_map(*w->snapshot(), q, mode, prox, &tb);
                const auto c = score_map(*disk, q, mode, prox, &tc);
                ASSERT_EQ(ta, tb) << q;
                ASSERT_EQ(ta, tc) << q;
                ASSERT_EQ(a, b) << q;  // 合并之后文档号和顺序都变了，但每篇文档的分数逐位相同
                ASSERT_EQ(a, c) << q;
            }
}

TEST_F(DirTest, ReadersNeverSeeATornStateWhileTheWriterKeepsCommitting) {
    WriterOptions o;
    o.max_segments = 3;
    auto w = open_writer(td.path, o);
    std::string err;
    w->add("u0", "", "seed shared");
    ASSERT_TRUE(w->commit(&err)) << err;

    std::atomic<bool> done{false}, went_backwards{false};
    std::atomic<size_t> ok{0}, bad{0};
    std::mutex mu;
    std::string bad_err;
    std::thread reader([&] {
        std::shared_ptr<const mc::IndexSnapshot> prev;
        size_t prev_docs = 0;
        while (!done) {
            std::shared_ptr<const mc::IndexSnapshot> snap;
            std::string e;
            if (mc::read_index_dir(td.path, prev, &snap, &e)) {
                ++ok;
                if (snap->num_docs() < prev_docs) went_backwards = true;  // 只有加没有删：文档数不会变少
                prev_docs = snap->num_docs();
                prev = snap;
            } else if (e.find("cannot open") == npos) {  // 唯一允许的暂时性失败：文件刚好被清理掉了
                std::lock_guard<std::mutex> lk(mu);
                ++bad;
                bad_err = e;
            }
        }
    });
    for (int i = 1; i <= 25; ++i) {
        w->add("u" + std::to_string(i), "", "token" + std::to_string(i) + " shared");
        if (!w->commit(&err)) {
            ADD_FAILURE() << err;
            break;
        }
        if (i % 7 == 0 && !w->force_merge(&err)) {
            ADD_FAILURE() << err;
            break;
        }
    }
    done = true;
    reader.join();

    EXPECT_EQ(bad.load(), 0u) << bad_err;  // 绝不能读到撕裂的状态：校验和不对、文档数对不上、段不属于这一代
    EXPECT_FALSE(went_backwards.load());
    EXPECT_GE(ok.load(), 1u);
    EXPECT_EQ(read_dir(td.path)->num_docs(), 26u);
}