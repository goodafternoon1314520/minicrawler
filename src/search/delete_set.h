// 删除标记

#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mc {

// 一个段里哪些文档被删除了：位图。文件格式：
//   "MCDL"  u32 version(=1)  capacity(varint，必须等于段的文档数)  count(varint)
//   count 个 doc_delta(varint)：第一个是文档号本身，之后是与前一个的差（≥ 1）
//   u64 校验和（FNV-1a）
    class DeleteSet {
    public:
        explicit DeleteSet(size_t capacity = 0) : n_(capacity), bits_((capacity + 63) / 64, 0) {}

        size_t capacity() const { return n_; }
        size_t count() const { return count_; }
        bool test(uint32_t id) const { return id < n_ && ((bits_[id >> 6] >> (id & 63)) & 1ULL) != 0; }
        bool set(uint32_t id) {  // 新标记返回 true；已经标记过或越界返回 false
            if (id >= n_ || test(id)) return false;
            bits_[id >> 6] |= 1ULL << (id & 63);
            ++count_;
            return true;
        }
        template <typename F>
        void for_each(F&& f) const {  // 按文档号从小到大
            for (size_t w = 0; w < bits_.size(); ++w) {
                uint64_t v = bits_[w];
                while (v != 0) {
                    f(static_cast<uint32_t>(w * 64 + static_cast<size_t>(__builtin_ctzll(v))));
                    v &= v - 1;
                }
            }
        }

        std::string serialize() const;
        // capacity 是调用方从段里读到的文档数，文件里记录的必须与它一致
        static bool deserialize(std::string_view bytes, size_t capacity, DeleteSet* out, std::string* err);

    private:
        size_t n_;
        std::vector<uint64_t> bits_;
        size_t count_ = 0;
    };

}  // namespace mc