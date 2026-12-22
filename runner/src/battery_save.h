#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

enum class NdsBatterySaveLoadResult {
    Missing,
    Loaded,
    InvalidSize,
    Error,
};

NdsBatterySaveLoadResult nds_battery_save_load_exact(
    const std::string& path, uint8_t* data, size_t size, std::string* error);

// The same for a file that may go on after the image with a title's blocks
// (save_blocks.h), which *tail gets, checked by nobody yet; empty without
// them. A longer file with anything else there is InvalidSize.
NdsBatterySaveLoadResult nds_battery_save_load_blocks(
    const std::string& path, uint8_t* data, size_t size,
    std::vector<uint8_t>* tail, std::string* error);

bool nds_battery_save_write_atomic(
    const std::string& path, const uint8_t* data, size_t size,
    std::string* error);
