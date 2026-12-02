// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for Vita3K's renderer/functions.h: only the texture helpers in
// renderer/src/texture/format.cpp, which dcrt builds as they are.
#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <map>

#include <gxm/functions.h>
#include <gxm/types.h>

namespace renderer::texture {

SceGxmTextureBaseFormat get_matching_decompressed_format(SceGxmTextureBaseFormat fmt);
bool is_astc_format(SceGxmTextureBaseFormat base_format);
void resolve_z_order_compressed_texture(SceGxmTextureBaseFormat fmt, void *dest, const void *data, const uint32_t width, const uint32_t height);
uint32_t decompress_compressed_texture(SceGxmTextureBaseFormat fmt, void *dest, const void *data, const uint32_t width, const uint32_t height);
void decompress_bc_image(uint32_t width, uint32_t height, const uint8_t *block_storage, uint32_t *image, const uint8_t format_id);
void decompress_packed_float_e5m9m9m9(SceGxmTextureBaseFormat fmt, void *dest, const void *data, const uint32_t width, const uint32_t height);
void resolve_z_order_compressed_image(uint32_t width, uint32_t height, const uint8_t *src, uint8_t *dest, const uint32_t block_size);
void convert_x8u24_to_f32(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTextureFormat format);
void convert_U8U3U3U2_to_U8U8U8U8(void *dest, const void *data, const uint32_t width, const uint32_t height);
void convert_x8u24_to_u24x8(void *dest, const void *data, const uint32_t width, const uint32_t height);
void convert_f32m_to_f32(void *dest, const void *data, const uint32_t width, const uint32_t height);
void convert_u2f10f10f10_to_f16f16f16f16(void *dest, const void *data, const uint32_t width, const uint32_t height, const SceGxmTextureFormat format);
bool is_u5u5u5u1(const SceGxmTextureFormat format);
void convert_u5u5u5u1_to_u1u5u5u5(void *dest, const void *data, const uint32_t width, const uint32_t height);
void convert_u1u5u5u5_to_u5u5u5u1(void *dest, const void *data, const uint32_t width, const uint32_t height);
void swizzled_texture_to_linear_texture(uint8_t *dest, const uint8_t *src, uint16_t width, uint16_t height, uint8_t bits_per_pixel);
void tiled_texture_to_linear_texture(uint8_t *dest, const uint8_t *src, uint16_t width, uint16_t height, uint8_t bits_per_pixel);
uint32_t decode_morton2_x(uint32_t code);
uint32_t decode_morton2_y(uint32_t code);
uint32_t encode_morton(uint16_t x, uint16_t y, uint16_t width, uint16_t height);
uint32_t get_compressed_size(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height);
bool convert_base_texture_format_to_base_color_format(SceGxmTextureBaseFormat format, SceGxmColorBaseFormat &color_format);

} // namespace renderer::texture
