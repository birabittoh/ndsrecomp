// The slow paths of region code (region_runtime.h). C, and part of the bank
// library: preserve_most is the bank compiler's convention, not the runner's.
#include "region_runtime.h"

NDS_REGION_COLD uint32_t nds_rslow_rd(uint32_t addr, uint32_t kind, uint64_t cy) {
    g_runtime_cycles = cy;
    return nds_region_read(addr, kind);
}
NDS_REGION_COLD void nds_rslow_wr(uint32_t addr, uint32_t value, uint32_t width,
                                  uint64_t cy) {
    g_runtime_cycles = cy;
    nds_region_write(addr, value, width);
}
NDS_REGION_COLD void nds_rslow_ldm(uint32_t addr, uint32_t words, uint64_t cy) {
    g_runtime_cycles = cy;
    nds_region_read_block(addr, words);
}
NDS_REGION_COLD void nds_rslow_stm(uint32_t addr, uint32_t words, uint64_t cy) {
    g_runtime_cycles = cy;
    nds_region_write_block(addr, words);
}
