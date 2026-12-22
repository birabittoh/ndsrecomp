#include "save_blocks.h"

#include <cstring>

namespace {

constexpr char kMagic[8] = {'N', 'D', 'S', 'X', 'S', 'A', 'V', 'E'};
constexpr uint32_t kVersion = 1;
constexpr size_t kHeader = sizeof(kMagic) + 12u;

void put_u32(std::vector<uint8_t>& out, size_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        out.push_back(static_cast<uint8_t>(value >> shift));
}

uint32_t get_u32(const uint8_t* p) {
    return p[0] | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) |
           (uint32_t{p[3]} << 24);
}

uint32_t crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

}  // namespace

std::vector<uint8_t> nds_save_blocks_encode(const NdsSaveBlocks& blocks) {
    std::vector<uint8_t> out;
    if (blocks.empty()) return out;
    size_t payload = 0;
    for (const auto& [name, data] : blocks)
        payload += 8u + name.size() + data.size();
    out.reserve(kHeader + payload + 4u);
    out.insert(out.end(), kMagic, kMagic + sizeof(kMagic));
    put_u32(out, kVersion);
    put_u32(out, blocks.size());
    put_u32(out, payload);
    for (const auto& [name, data] : blocks) {
        put_u32(out, name.size());
        put_u32(out, data.size());
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), data.begin(), data.end());
    }
    put_u32(out, crc32(out.data(), out.size()));
    return out;
}

NdsSaveBlocksResult nds_save_blocks_decode(const uint8_t* data, size_t size,
                                           NdsSaveBlocks* out) {
    out->clear();
    if (!data || size < sizeof(kMagic) ||
        std::memcmp(data, kMagic, sizeof(kMagic)) != 0)
        return NdsSaveBlocksResult::None;
    if (size < kHeader + 4u || get_u32(data + 8) != kVersion)
        return NdsSaveBlocksResult::Damaged;
    const uint32_t count = get_u32(data + 12);
    const size_t payload = get_u32(data + 16);
    if (payload > size - kHeader - 4u) return NdsSaveBlocksResult::Damaged;
    const size_t end = kHeader + payload;
    if (crc32(data, end) != get_u32(data + end))
        return NdsSaveBlocksResult::Damaged;
    NdsSaveBlocks blocks;
    size_t at = kHeader;
    for (uint32_t i = 0; i < count; ++i) {
        if (end - at < 8u) return NdsSaveBlocksResult::Damaged;
        const size_t name = get_u32(data + at);
        const size_t bytes = get_u32(data + at + 4);
        at += 8u;
        if (name > end - at || bytes > end - at - name)
            return NdsSaveBlocksResult::Damaged;
        const char* text = reinterpret_cast<const char*>(data + at);
        blocks[std::string(text, name)].assign(data + at + name,
                                               data + at + name + bytes);
        at += name + bytes;
    }
    if (at != end) return NdsSaveBlocksResult::Damaged;
    *out = std::move(blocks);
    return NdsSaveBlocksResult::Loaded;
}
