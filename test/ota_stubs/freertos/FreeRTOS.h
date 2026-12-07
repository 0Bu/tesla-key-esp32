#pragma once

#include <cstdint>

using BaseType_t = int;
using UBaseType_t = unsigned;
using TickType_t = uint32_t;

inline constexpr BaseType_t pdFALSE = 0;
inline constexpr BaseType_t pdTRUE = 1;
inline constexpr BaseType_t pdFAIL = 0;
inline constexpr BaseType_t pdPASS = 1;
inline constexpr TickType_t portMAX_DELAY = 0xffffffffu;
// Match ESP-IDF's default 100 Hz tick rate so sub-tick delay guards (e.g. 1 ms pauses) are tested
// against the real target quantization instead of hidden by a 1 kHz stub.
inline constexpr uint32_t configTICK_RATE_HZ = 100u;

#define pdMS_TO_TICKS(ms) static_cast<TickType_t>((static_cast<uint64_t>(ms) * configTICK_RATE_HZ) / 1000u)
#define pdTICKS_TO_MS(ticks) static_cast<uint32_t>((static_cast<uint64_t>(ticks) * 1000u) / configTICK_RATE_HZ)
