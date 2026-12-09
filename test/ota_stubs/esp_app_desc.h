#pragma once
#include <cstdint>
struct esp_app_desc_t { std::uint32_t magic_word, secure_version, reserved[2]; char version[32], project_name[32], time[16], date[16], idf_ver[32]; std::uint8_t app_elf_sha256[32], padding[80]; };
#define ESP_APP_DESC_MAGIC_WORD 0xabcd5432

const esp_app_desc_t* esp_app_get_description();
