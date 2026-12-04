#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "search/text_source.h"
#include "text/charset.h"

namespace fs = std::filesystem;

TEST(MapTextSourceTest, BasicLookup) {
    mc::MapTextSource s;
    s.add("u", "text");
    std::string t;
    EXPECT_TRUE(s.get("u", &t));
    EXPECT_EQ(t, "text");
    EXPECT_FALSE(s.get("other", &t));
}

class DirTextSourceTest : public ::testing::Test {
protected:
    void SetUp() override {
        char tmpl[] = "/tmp/mc_text_XXXXXX";
        ASSERT_NE(::mkdtemp(tmpl), nullptr);
        base = tmpl;
        root = base + "/root";
        fs::create_directories(root + "/sub");
        fs::create_directories(base + "/root2");  // 名字以 root 开头的兄弟目录
        put_file(root + "/a.txt", "hello a");
        put_file(root + "/sub/b.txt", "hello b");
        put_file(base + "/outside.txt", "secret");
        put_file(base + "/root2/c.txt", "sibling");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    static void put_file(const std::string& path, const std::string& data) {
        std::ofstream f(path, std::ios::binary);
        f << data;
    }
    std::string base, root;
};

TEST_F(DirTextSourceTest, ReadsFilesInsideTheRoot) {
    mc::DirTextSource s(root);
    std::string t;
    EXPECT_TRUE(s.get("file://" + root + "/a.txt", &t));
    EXPECT_EQ(t, "hello a");
    EXPECT_TRUE(s.get("file://" + root + "/sub/b.txt", &t));
    EXPECT_EQ(t, "hello b");
}

TEST_F(DirTextSourceTest, RejectsEverythingElse) {
    mc::DirTextSource s(root);
    const std::string urls[] = {
            "file://" + root + "/../outside.txt",  // 路径穿越
            "file://" + base + "/root2/c.txt",     // 前缀相同的兄弟目录
            "file://" + base + "/outside.txt",
            "file://" + root,                      // 目录本身
            "file://" + root + "/sub",             // 目录里的目录
            "file://" + root + "/missing.txt",
            "http://example.com/a.txt",
            root + "/a.txt",                       // 没有 file:// 前缀
            "file://",
            "",
    };
    for (const std::string& u : urls) {
        std::string t = "untouched";
        EXPECT_FALSE(s.get(u, &t)) << u;
        EXPECT_EQ(t, "untouched") << u;  // 失败时不改输出
    }
}

TEST_F(DirTextSourceTest, SymlinkPointingOutsideIsRejected) {
    fs::create_symlink(base + "/outside.txt", root + "/link.txt");
    mc::DirTextSource s(root);
    std::string t;
    EXPECT_FALSE(s.get("file://" + root + "/link.txt", &t));
}

TEST_F(DirTextSourceTest, InvalidRootReadsNothing) {
    std::string t;
    mc::DirTextSource missing("/definitely/not/here");
    EXPECT_FALSE(missing.get("file:///etc/passwd", &t));
    mc::DirTextSource not_a_dir(root + "/a.txt");
    EXPECT_FALSE(not_a_dir.get("file://" + root + "/a.txt", &t));
}

TEST_F(DirTextSourceTest, GbkFilesAreConvertedLikeWebPages) {
    if (!mc::charset_supported("gb18030")) GTEST_SKIP() << "iconv has no gb18030 on this machine";
    put_file(root + "/gbk.txt", "\xC4\xE3\xBA\xC3");  // "你好" 的 GBK 编码
    mc::DirTextSource s(root);
    std::string t;
    ASSERT_TRUE(s.get("file://" + root + "/gbk.txt", &t));
    EXPECT_EQ(t, "\xE4\xBD\xA0\xE5\xA5\xBD");
}