#include "search/delete_set.h"

#include "search/bytes.h"

namespace mc {

    std::string DeleteSet::serialize() const {
        ByteWriter w;
        w.bytes(std::string_view("MCDL", 4));
        w.u32(1);
        w.varint(n_);
        w.varint(count_);
        uint32_t prev = 0;
        bool first = true;
        for_each([&](uint32_t id) {
            w.varint(first ? id : id - prev);
            prev = id;
            first = false;
        });
        const std::string body = w.take();
        ByteWriter out;
        out.bytes(body);
        out.u64(fnv1a64(body));
        return out.take();
    }

    bool DeleteSet::deserialize(std::string_view bytes, size_t capacity, DeleteSet* out, std::string* err) {
        auto fail = [&](const char* msg) {
            if (err) *err = msg;
            return false;
        };
        if (bytes.size() < 4 + 4 + 8) return fail("delete file too short");
        const std::string_view body = bytes.substr(0, bytes.size() - 8);
        uint64_t stored = 0;
        ByteReader(bytes.substr(bytes.size() - 8)).u64(&stored);
        if (fnv1a64(body) != stored) return fail("delete file checksum mismatch (corrupted or truncated)");

        ByteReader r(body);
        std::string_view magic;
        uint32_t version = 0;
        r.bytes(4, &magic);
        if (magic != std::string_view("MCDL", 4)) return fail("bad magic: not a delete file");
        if (!r.u32(&version) || version != 1) return fail("unsupported delete file version");

        uint64_t cap = 0, cnt = 0;
        if (!r.varint(&cap) || !r.varint(&cnt)) return fail("truncated delete file header");
        if (cap != capacity) return fail("delete file does not match its segment (document count differs)");
        if (cnt > cap || cnt > r.remaining()) return fail("bad delete count");  // 每个 id 至少占 1 字节

        DeleteSet ds(capacity);
        uint64_t id = 0;
        for (uint64_t j = 0; j < cnt; ++j) {
            uint64_t d = 0;
            if (!r.varint(&d)) return fail("truncated delete list");
            if (d > 0xFFFFFFFFull) return fail("document id out of range");
            if (j == 0) {
                id = d;
            } else {
                if (d == 0) return fail("delete list is not strictly increasing");
                id += d;
            }
            if (id >= cap) return fail("document id out of range");
            ds.set(static_cast<uint32_t>(id));
        }
        if (r.remaining() != 0) return fail("trailing bytes in delete file");
        *out = std::move(ds);
        return true;
    }

}  // namespace mc