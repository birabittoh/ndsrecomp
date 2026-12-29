// Region emission (nds_recompile --regions). See armv4t/region_runtime.h for
// the shape of the generated code and what it asks of the runtime.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include "config.h"
#include "function_finder.h"

struct RegionHookSite {
    const ndsrecomp::ConfigHook* before = nullptr;
    const ndsrecomp::ConfigHook* after = nullptr;
};

struct RegionBankInput {
    std::vector<ndsrecomp::Function> functions;
    const uint8_t* image = nullptr;
    std::size_t image_size = 0;
    uint32_t image_base = 0;
    std::string out_dir, bank;
    unsigned shards = 1;
    bool arm7 = false;
    bool coalesce = true;
    bool validate = true;  // against live memory; off for a BIOS
    // By address << 1 | thumb.
    std::unordered_map<uint64_t, RegionHookSite> hooks;
};

// Writes <bank>_NN.c (or <bank>.c for one shard), <bank>.h and
// <bank>_dispatch.c. False after a diagnostic on stderr.
bool nds_emit_region_bank(const RegionBankInput& in);
