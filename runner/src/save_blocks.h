#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// Named blocks of data a title (or a mod of it) keeps in the battery file,
// after the cartridge's own save image: the image's size is the chip's, this
// has no limit. A file without blocks is the plain image, as any emulator
// writes it.
//
// After the image, little endian:
//   "NDSXSAVE", u32 version (1), u32 blocks, u32 payload bytes,
//   per block: u32 name bytes, u32 data bytes, the name, the data,
//   u32 CRC-32 of everything above.
// Bytes after that are ignored. Blocks nobody asks for are kept as they are,
// so a mod taken out finds its data again.
using NdsSaveBlocks = std::map<std::string, std::vector<uint8_t>>;

enum class NdsSaveBlocksResult {
    None,     // no blocks here
    Loaded,
    Damaged,  // blocks that do not check out, or of a newer version
};

// Empty when there are no blocks.
std::vector<uint8_t> nds_save_blocks_encode(const NdsSaveBlocks& blocks);
// *out is left empty unless Loaded.
NdsSaveBlocksResult nds_save_blocks_decode(const uint8_t* data, size_t size,
                                           NdsSaveBlocks* out);
