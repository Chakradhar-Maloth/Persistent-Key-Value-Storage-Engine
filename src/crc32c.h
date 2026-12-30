#pragma once

#include <cstdint>
#include <string_view>

namespace kv {

// CRC-32C (Castagnoli). Uses the SSE4.2 instruction when the CPU has it.
uint32_t Crc32c(std::string_view data);

// Table-driven version, exposed so tests can check that both agree.
uint32_t Crc32cPortable(std::string_view data);

}  // namespace kv
