#pragma once

#include <cstdint>
#include <string>
#include <vector>

std::string upload_bc_to_current_gl(
    uint32_t gl_texture,
    uint32_t vk_format,
    uint32_t width,
    uint32_t height,
    const std::vector<uint8_t>& payload
);
