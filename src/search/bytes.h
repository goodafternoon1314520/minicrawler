// 字节工具
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace mc {

// 64 位 FNV-1a。只用来发现意外的损坏（磁盘错误、被截断），不防恶意篡改。
    inline uint64_t fnv1a64(std::string_view data) {
        uint64_t h = 1469598103934665603ULL;
        for (unsigned char c : data) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        return h;
    }

// 小端序，显式按字节写，不依赖机器的字节序
    class ByteWriter {
    public:
        void u32(uint32_t v) {
            for (int i = 0; i < 4; ++i) buf_.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
        }
        void u64(uint64_t v) {
            for (int i = 0; i < 8; ++i) buf_.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
        }
        // LEB128：每字节低 7 位是数据，最高位表示"后面还有"。小数字只占 1 字节。
        void varint(uint64_t v) {
            while (v >= 0x80) {
                buf_.push_back(static_cast<char>((v & 0x7F) | 0x80));
                v >>= 7;
            }
            buf_.push_back(static_cast<char>(v));
        }
        void bytes(std::string_view s) { buf_.append(s.data(), s.size()); }
        void str(std::string_view s) {  // 长度前缀的字符串
            varint(s.size());
            bytes(s);
        }
        std::string take() { return std::move(buf_); }

    private:
        std::string buf_;
    };

// 所有读取都做边界检查，失败返回 false 且不再前进。永远不信任文件里的长度和计数。
    class ByteReader {
    public:
        explicit ByteReader(std::string_view d) : d_(d) {}

        size_t remaining() const { return d_.size() - pos_; }

        bool bytes(size_t n, std::string_view* out) {
            if (n > remaining()) return false;
            *out = d_.substr(pos_, n);
            pos_ += n;
            return true;
        }
        bool u32(uint32_t* out) {
            if (remaining() < 4) return false;
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i)
                v |= static_cast<uint32_t>(static_cast<unsigned char>(d_[pos_ + static_cast<size_t>(i)])) << (8 * i);
            pos_ += 4;
            *out = v;
            return true;
        }
        bool u64(uint64_t* out) {
            if (remaining() < 8) return false;
            uint64_t v = 0;
            for (int i = 0; i < 8; ++i)
                v |= static_cast<uint64_t>(static_cast<unsigned char>(d_[pos_ + static_cast<size_t>(i)])) << (8 * i);
            pos_ += 8;
            *out = v;
            return true;
        }
        bool varint(uint64_t* out) {
            uint64_t v = 0;
            for (int i = 0; i < 10; ++i) {  // 64 位数最多 10 字节
                if (pos_ >= d_.size()) return false;
                const unsigned char b = static_cast<unsigned char>(d_[pos_++]);
                if (i == 9 && (b & 0x7E)) return false;  // 第 10 字节只允许最低 1 位有效：否则溢出了 64 位
                v |= static_cast<uint64_t>(b & 0x7F) << (7 * i);
                if (!(b & 0x80)) {
                    *out = v;
                    return true;
                }
            }
            return false;  // 10 字节还没结束
        }
        bool str(std::string* out, size_t max_len) {
            uint64_t n = 0;
            if (!varint(&n) || n > max_len || n > remaining()) return false;
            out->assign(d_.data() + pos_, static_cast<size_t>(n));
            pos_ += static_cast<size_t>(n);
            return true;
        }

    private:
        std::string_view d_;
        size_t pos_ = 0;
    };

}  // namespace mc