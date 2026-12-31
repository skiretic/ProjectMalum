/* SPDX-License-Identifier: MIT */
/* Every function of g77_desc.h against the packers generated from Mesa's v9.xml; then a whole frame is
 * decoded by pandecode, which follows the pointers like the hardware does. */
#define PAN_ARCH 9
#include "genxml/gen_macros.h"
#include "genxml/decode.h"
#include "pan_encoder.h"
#include "g77_desc.h"
#include <stdio.h>
#include <stdlib.h>

static int bad, checks;
static void same(const char *what, const void *mine, const void *mesa, unsigned bytes) {
    const uint32_t *a = mine, *b = mesa;
    checks++;
    for (unsigned i = 0; i < bytes / 4; i++)
        if (a[i] != b[i]) { printf("FAIL %s word %u: %08x, Mesa %08x\n", what, i, a[i], b[i]); bad = 1; }
}
#define NEW(name, words) uint32_t name[words] = {0}, ref[words] = {0}

static void env_fill(struct MALI_SHADER_ENVIRONMENT *c, const struct g77_shader_env *e) {
    c->attribute_offset = e->attribute_offset; c->fau_count = e->fau_count; c->resources = e->resources;
    c->shader = e->shader; c->thread_storage = e->thread_storage; c->fau = e->fau;
}

static void fields(void) {
    { NEW(j, 32);
      pan_section_pack(ref, WRITE_VALUE_JOB, HEADER, c) { c.type = MALI_JOB_TYPE_WRITE_VALUE; c.index = 7; c.dependency_1 = 5; c.dependency_2 = 6; c.barrier = true; c.next = 0x123456780ull; }
      pan_section_pack(ref, WRITE_VALUE_JOB, PAYLOAD, c) { c.address = 0xabcdef1230ull; c.type = MALI_WRITE_VALUE_TYPE_IMMEDIATE_32; c.immediate_value = 0xcafe0000beefull; }
      g77_job_header(j, G77_JOB_WRITE_VALUE, 7, 5, 6, 1, 0x123456780ull);
      g77_write_value(j, G77_WRITE_U32, 0xabcdef1230ull, 0xcafe0000beefull); same("write value job", j, ref, 128); }
    { NEW(j, 32);
      pan_section_pack(ref, CACHE_FLUSH_JOB, PAYLOAD, c) {
        c.clean_shader_core_ls = c.invalidate_shader_core_ls = c.invalidate_shader_core_other = true;
        c.job_manager_clean = c.job_manager_invalidate = c.tiler_clean = c.tiler_invalidate = true;
        c.l2_clean = c.l2_invalidate = true; }
      g77_cache_flush(j, 1); same("cache flush job", j, ref, 128); }
    const struct g77_shader_env env = {.resources = 0x1000040 | 6, .shader = 0x2000080, .thread_storage = 0x30000c0,
                                       .fau = 0x4000100, .fau_count = 24, .attribute_offset = 3};
    { NEW(j, 32);
      pan_section_pack(ref, COMPUTE_JOB, PAYLOAD, c) {
        c.workgroup_size_x = 8; c.workgroup_size_y = 4; c.workgroup_size_z = 2; c.workgroup_count_x = 100;
        c.workgroup_count_y = 50; c.workgroup_count_z = 3; c.allow_merging_workgroups = true;
        c.task_axis = MALI_TASK_AXIS_Z; env_fill(&c.compute, &env); }
      g77_compute(j, (unsigned[]){8, 4, 2}, (unsigned[]){100, 50, 3}, 1, &env); same("compute job", j, ref, 128); }
    { NEW(j, 32);
      pan_section_pack(ref, FRAGMENT_JOB, PAYLOAD, c) { c.bound_min_x = 2; c.bound_min_y = 3; c.bound_max_x = 46; c.bound_max_y = 83; c.framebuffer = 0x5000041;
        c.has_tile_enable_map = true; c.tile_enable_map = 0x6000040; c.tile_enable_map_row_stride = 8; }
      g77_fragment(j, 32, 48, 749, 1333, 0x5000041); g77_fragment_tiles(j, 0x6000040, 8); same("fragment job", j, ref, 128); }
    for (int variant = 0; variant < 3; variant++) {
      NEW(f, 64); const int half = variant == 1, clear = variant != 2, two = variant == 0;
      pan_section_pack(ref, FRAMEBUFFER, PARAMETERS, c) {
        c.width = 750; c.height = 1334; c.bound_min_x = 16; c.bound_min_y = 32; c.bound_max_x = 749; c.bound_max_y = 1333;
        c.sample_count = 1; c.effective_tile_size = 256; c.tie_break_rule = MALI_TIE_BREAK_RULE_MINUS_180_IN_0_OUT;
        c.render_target_count = 1 + two; c.color_buffer_allocation = half || two ? 2048 : 1024; c.z_internal_format = MALI_Z_INTERNAL_FORMAT_D24;
        c.tiler = 0x6000080; c.sample_locations = 0x8000040; c.point_sprite_coord_origin_max_y = false; c.first_provoking_vertex = true; c.frame_shader_dcds = clear ? 0 : 0x7000000;
        c.pre_frame_0 = clear ? MALI_PRE_POST_FRAME_SHADER_MODE_NEVER : MALI_PRE_POST_FRAME_SHADER_MODE_INTERSECT; }
      pan_cast_and_pack(ref + 32, RGB_RENDER_TARGET, c) {
        c.write_enable = true; c.internal_format = half ? MALI_COLOR_BUFFER_INTERNAL_FORMAT_RGBA16F : MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8;
        c.writeback_format = half ? (enum mali_color_format)MALI_FLOAT_COLOR_FORMAT_RGBA16F : MALI_COLOR_FORMAT_R8G8B8A8; c.writeback_block_format = MALI_BLOCK_FORMAT_LINEAR;
        c.swizzle = half ? G77_SWIZZLE_RGBA : G77_SWIZZLE_BGRA; c.clean_tile_write_enable = clear;
        c.writeback_buffer.base = 0x7e7a0000; c.writeback_buffer.row_stride = 3008;
        if (clear) { c.clear.color_0 = 1; c.clear.color_1 = 2; c.clear.color_2 = 3; c.clear.color_3 = 4; } }
      if (two) pan_cast_and_pack(ref + 48, RGB_RENDER_TARGET, c) {
        c.internal_buffer_offset = 1024; c.internal_format = MALI_COLOR_BUFFER_INTERNAL_FORMAT_RAW32; c.writeback_format = MALI_COLOR_FORMAT_RAW32;
        c.writeback_block_format = MALI_BLOCK_FORMAT_LINEAR; c.swizzle = G77_SWIZZLE_RGBA; c.writeback_buffer.base = 0x7f000000; c.writeback_buffer.row_stride = 3072; }
      const struct g77_framebuffer d = {.width = 750, .height = 1334, .x0 = 16, .y0 = 32, .x1 = 749, .y1 = 1333,
        .tiler = 0x6000080, .sample_table = 0x8000040, .preload = !clear, .pre_frame_dcds = clear ? 0 : 0x7000000,
        .target_count = 1 + two, .targets = (struct g77_target[]){{.base = 0x7e7a0000, .row_stride = 3008, .internal = half ? G77_INTERNAL_RGBA16F : G77_INTERNAL_RGBA8,
          .writeback = half ? G77_COLOR_RGBA16F : G77_COLOR_RGBA8, .swizzle = half ? G77_SWIZZLE_RGBA : G77_SWIZZLE_BGRA,
          .tile_bytes_per_pixel = half ? 8 : 4, .clear = clear, .clear_color = {1, 2, 3, 4}},
          {.base = 0x7f000000, .row_stride = 3072, .internal = G77_INTERNAL_RAW32, .writeback = G77_COLOR_RAW32, .swizzle = G77_SWIZZLE_RGBA, .tile_bytes_per_pixel = 4, .discard = 1}}};
      const uint32_t tag = g77_framebuffer(f, &d); same("framebuffer", f, ref, 256);
      struct mali_framebuffer_pointer_packed p;
      pan_pack(&p, FRAMEBUFFER_POINTER, c) { c.render_target_count = 1 + two; }
      same("framebuffer pointer", &tag, &p, 4); }
    { NEW(h, 8); pan_cast_and_pack(ref, TILER_HEAP, c) { c.size = 64 << 20; c.base = c.bottom = 0x10000000; c.top = 0x14000000; }
      g77_tiler_heap(h, 0x10000000, 64 << 20); same("tiler heap", h, ref, 32); }
    for (int last = 0; last < 2; last++) { NEW(t, 48); pan_cast_and_pack(ref, TILER_CONTEXT, c) { c.hierarchy_mask = 0x28; c.fb_width = 750; c.fb_height = 1334; c.heap = 0x20000040; c.first_provoking_vertex = !last; }
      g77_tiler(t, 750, 1334, 0x28, 0x20000040, 0, last); same("tiler context", t, ref, 192); }
    for (int s = 1; s <= 4; s++) { NEW(p, 8);
      pan_cast_and_pack(ref, SHADER_PROGRAM, c) { c.stage = s > 3 ? 3 : s; if (s == 3) c.vertex_warp_limit = MALI_WARP_LIMIT_HALF; if (s == 2) { c.fragment_coverage_bitmask_type = MALI_COVERAGE_BITMASK_TYPE_GL; c.requires_helper_threads = true; }
        c.register_allocation = s == 1 ? MALI_SHADER_REGISTER_ALLOCATION_64_PER_THREAD : MALI_SHADER_REGISTER_ALLOCATION_32_PER_THREAD;
        c.preload.r60 = c.preload.r61 = true; c.binary = 0x30000080; }
      g77_program(p, &(struct g77_program){.binary = 0x30000080, .stage = s > 3 ? 3 : s, .full_warps = s == 4, .registers = s == 1 ? 64 : 32, .preload = 3 << 12, .helper_threads = s == 2});
      same("shader program", p, ref, 32); }
    { NEW(l, 8); pan_cast_and_pack(ref, LOCAL_STORAGE, c) { c.wls_instances = MALI_LOCAL_STORAGE_NO_WORKGROUP_MEM; }
      g77_no_local_storage(l); same("local storage", l, ref, 32); }
    { NEW(l, 8); pan_cast_and_pack(ref, LOCAL_STORAGE, c) { c.wls_instances = 16; c.wls_size_scale = 10 /* pan_desc.h: log2 of the rounded size, plus 1 */; c.wls_base_pointer = 0x43000000; c.tls_size = 5; c.tls_address_mode = MALI_ADDRESS_MODE_PACKED; c.tls_base_pointer = 0x44000000 >> 8 /* as pan_emit_tls */; }
      g77_stack(l, 512, 0x44000000); g77_workgroup_memory(l, 512, 16, 0x43000000); same("workgroup memory", l, ref, 32); }
    { NEW(r, 4); pan_cast_and_pack(ref, RESOURCE, c) { c.address = 0x40000040; c.size = 64; }
      g77_resource(r, 0x40000040, 64); same("resource", r, ref, 16); }
    { NEW(b, 8); pan_cast_and_pack(ref, BUFFER, c) { c.size = 4096; c.address = 0x41000010; }
      g77_buffer(b, 0x41000010, 4096); same("buffer", b, ref, 32); }
    { NEW(a, 8); pan_cast_and_pack(ref, ATTRIBUTE, c) { c.attribute_type = MALI_ATTRIBUTE_TYPE_1D; c.offset_enable = true; c.format = MALI_RG32F << 12;
        c.table = 2; c.offset = 12; c.buffer_index = 5; c.stride = 32; }
      g77_attribute(a, 175 << 12, 12, 32, 2, 5); same("attribute", a, ref, 32); }
    { NEW(a, 8); pan_cast_and_pack(ref, ATTRIBUTE, c) { c.attribute_type = MALI_ATTRIBUTE_TYPE_1D; c.format = MALI_RGBA32F << 12;
        c.frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE; c.offset = 16; c.buffer_index = 6; c.stride = 48; }
      g77_attribute(a, 191 << 12, 16, 48, 0, 6); g77_attribute_per_instance(a, 1); same("attribute per instance", a, ref, 32); }
    for (unsigned n = 2; n < 40; n++) {
        NEW(a, 8);
        pan_cast_and_pack(ref, ATTRIBUTE, c) {
            c.format = MALI_RGBA32F << 12, c.frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE, c.buffer_index = 6, c.stride = 48, c.offset = 16;
            c.attribute_type = n & (n - 1) ? MALI_ATTRIBUTE_TYPE_1D_NPOT_DIVISOR : MALI_ATTRIBUTE_TYPE_1D_POT_DIVISOR;
            if (n & (n - 1)) c.divisor_d = pan_compute_npot_divisor(n, &c.divisor_r, &c.divisor_e);
            else c.divisor_r = __builtin_ctz(n);
        }
        g77_attribute(a, 191 << 12, 16, 48, 0, 6), g77_attribute_per_instance(a, n), same("attribute per some instances", a, ref, 32);
    }
    for (int l = 0; l < 4; l++) for (int n = 0; n < 2; n++) { NEW(s, 8); pan_cast_and_pack(ref, SAMPLER, c) { c.minify_nearest = l & 1; c.magnify_nearest = l >> 1; c.round_to_nearest_even = l != 3; c.normalized_coordinates = n;
        c.wrap_mode_s = l & 1 ? MALI_WRAP_MODE_REPEAT : MALI_WRAP_MODE_CLAMP_TO_BORDER; c.wrap_mode_t = l & 2 ? MALI_WRAP_MODE_MIRRORED_REPEAT : MALI_WRAP_MODE_MIRRORED_CLAMP_TO_EDGE;
        const float white = l == 2, one = 1; memcpy(&c.border_color_r, &white, 4); memcpy(&c.border_color_g, &white, 4); memcpy(&c.border_color_b, &white, 4); if (l) memcpy(&c.border_color_a, &one, 4); }
      g77_sampler_state(s, l & 1 ? G77_WRAP_REPEAT : G77_WRAP_BORDER, l & 2 ? G77_WRAP_MIRROR : G77_WRAP_MIRROR_ONCE, !(l & 1), !(l >> 1), l == 2, l > 0, n); same("sampler state", s, ref, 32); }
    { NEW(t, 8); pan_cast_and_pack(ref, TEXTURE, c) { c.dimension = MALI_TEXTURE_DIMENSION_2D; c.format = MALI_RGB_COMPONENT_ORDER_BGRA | MALI_RGBA8_UNORM << 12;
        c.width = 512; c.height = 256; c.swizzle = G77_SWIZZLE_RGBA; c.surfaces = 0x42000020; }
      g77_texture_2d(t, 512, 256, G77_FORMAT_BGRA8, 0x42000020); same("texture", t, ref, 32); }
    { NEW(t, 8); pan_cast_and_pack(ref, TEXTURE, c) { c.dimension = MALI_TEXTURE_DIMENSION_2D; c.format = MALI_RGBA8_UNORM << 12;
        c.width = 512; c.height = 256; c.swizzle = G77_SWIZZLE_RGBA; c.surfaces = 0x42000020; c.levels = 10; c.maximum_lod = 9; }
      g77_texture_2d(t, 512, 256, G77_FORMAT_RGBA8, 0x42000020); g77_texture_levels(t, 10); same("texture of 10 levels", t, ref, 32); }
    { NEW(t, 8); pan_cast_and_pack(ref, TEXTURE, c) { c.dimension = MALI_TEXTURE_DIMENSION_2D; c.format = MALI_RGBA8_UNORM << 12; c.texel_interleave = true;
        c.width = 512; c.height = 256; c.swizzle = G77_SWIZZLE_RGBA; c.surfaces = 0x42000020; }
      g77_texture_2d(t, 512, 256, G77_FORMAT_RGBA8, 0x42000020); g77_texture_interleaved(t); same("texture of blocks or tiles", t, ref, 32); }
    for (int l = 0; l < 2; l++) { NEW(s, 8); pan_cast_and_pack(ref, SAMPLER, c) { c.mipmap_mode = l ? MALI_MIPMAP_MODE_TRILINEAR : MALI_MIPMAP_MODE_NEAREST;
        c.minimum_lod = 1.5; c.maximum_lod = 15.99609375; }
      g77_sampler(s, G77_WRAP_CLAMP, 1, 1); g77_sampler_levels(s, l, 0x180, 0xfff); same("sampler of levels", s, ref, 32); }
    for (int l = 0; l < 2; l++) for (int n = 2; n <= 16; n++) { NEW(s, 8); pan_cast_and_pack(ref, SAMPLER, c) { c.mipmap_mode = l ? MALI_MIPMAP_MODE_PERFORMANCE_TRILINEAR : MALI_MIPMAP_MODE_NEAREST;
        c.maximum_lod = 15.99609375; c.maximum_anisotropy = n; c.lod_algorithm = MALI_LOD_ALGORITHM_ANISOTROPIC; }
      g77_sampler(s, G77_WRAP_CLAMP, 1, 1); g77_sampler_levels(s, l, 0, 0xfff); g77_sampler_anisotropic(s, n); same("anisotropic sampler", s, ref, 32); }
    { NEW(p, 8); pan_cast_and_pack(ref, GENERIC_PLANE, c) { c.clump_ordering = MALI_CLUMP_ORDERING_LINEAR; c.clump_format = MALI_CLUMP_FORMAT_RAW32;
        c.size = 2048 * 256; c.pointer = 0x43000000; c.row_stride = 2048; }
      g77_plane_linear(p, 0x43000000, 2048, 256, 2); same("plane", p, ref, 32); }
    { NEW(p, 8); pan_cast_and_pack(ref, GENERIC_PLANE, c) { c.clump_ordering = MALI_CLUMP_ORDERING_TILED_U_INTERLEAVED; c.clump_format = MALI_CLUMP_FORMAT_RAW32;
        c.size = 32768 * 16; c.pointer = 0x43000000; c.row_stride = 32768; }
      g77_plane_tiles(p, 0x43000000, 32768, 16, 2); same("plane of tiles", p, ref, 32); }
    for (int v = 0; v < 2; v++) { NEW(p, 8); pan_cast_and_pack(ref, AFBC_PLANE, c) { c.superblock_size = MALI_AFBC_SUPERBLOCK_SIZE_16X16; c.ytr = v; c.prefetch = true;
        c.compression_mode = v ? MALI_AFBC_COMPRESSION_MODE_R8G8B8A8 : MALI_AFBC_COMPRESSION_MODE_R8; c.size = 0x44000; c.pointer = 0x43000080; c.header_row_stride = 256; c.header_slice_size = 4096; }
      g77_plane_afbc(p, 0x43000080, 256, 4096, 0x44000, &(struct g77_afbc){.mode = v ? G77_AFBC_RGBA8 : G77_AFBC_R8, .ytr = v}); same("AFBC plane", p, ref, 32); }
    { const int modes[4][2] = {{G77_AFBC_R8, MALI_AFBC_COMPRESSION_MODE_R8}, {G77_AFBC_RG8, MALI_AFBC_COMPRESSION_MODE_R8G8}, {G77_AFBC_RGBA8, MALI_AFBC_COMPRESSION_MODE_R8G8B8A8}, {G77_AFBC_RGB10A2, MALI_AFBC_COMPRESSION_MODE_R10G10B10A2}};
      for (int i = 0; i < 4; i++) same("AFBC mode", &modes[i][0], &modes[i][1], 4); }
    for (int v = 0; v < 3; v++) { NEW(f, 48); /* targets in tiles; compressed, with and without YTR */
      const struct g77_target t = {.base = 0x7e7a0080, .row_stride = v ? 1024 : 65536, .layout = v ? G77_AFBC : G77_TILES, .afbc = {.mode = G77_AFBC_RGBA8, .body = 0x4000, .ytr = v == 2},
        .internal = G77_INTERNAL_RGBA8, .writeback = G77_COLOR_RGBA8, .swizzle = G77_SWIZZLE_RGBA, .tile_bytes_per_pixel = 4, .all_tiles = 1};
      struct g77_target plain = t; plain.layout = G77_LINEAR;
      struct g77_framebuffer g = {.width = 1024, .height = 256, .x1 = 1023, .y1 = 255, .pre_frame_dcds = 0x7000000, .preload = 2, .target_count = 1, .targets = &plain};
      g77_framebuffer(ref, &g); memset(ref + 32, 0, 64);
      if (v) pan_cast_and_pack(ref + 32, AFBC_RGB_RENDER_TARGET, c) { c.write_enable = c.clean_tile_write_enable = true; c.internal_format = G77_INTERNAL_RGBA8; c.writeback_format = G77_COLOR_RGBA8;
          c.writeback_block_format = MALI_BLOCK_FORMAT_AFBC; c.swizzle = G77_SWIZZLE_RGBA; c.yuv_transform = v == 2; c.compression_mode = MALI_AFBC_COMPRESSION_MODE_R8G8B8A8; c.header = t.base; c.row_stride = 1024; c.body_offset = 0x4000; }
      else pan_cast_and_pack(ref + 32, RGB_RENDER_TARGET, c) { c.write_enable = c.clean_tile_write_enable = true; c.internal_format = G77_INTERNAL_RGBA8; c.writeback_format = G77_COLOR_RGBA8;
          c.writeback_block_format = MALI_BLOCK_FORMAT_TILED_U_INTERLEAVED; c.swizzle = G77_SWIZZLE_RGBA; c.writeback_buffer.base = t.base; c.writeback_buffer.row_stride = 65536; }
      g.targets = &t; g77_framebuffer(f, &g); same(v ? "AFBC target" : "target in tiles", f, ref, 192); }
    for (int v = 0; v < 2; v++) { NEW(p, 8); pan_cast_and_pack(ref, ASTC_2D_PLANE, c) { c.clump_ordering = MALI_CLUMP_ORDERING_LINEAR; c.decode_wide = v; c.block_width = c.block_height = MALI_ASTC_2D_DIMENSION_8;
        c.size = 1024 * 64; c.pointer = 0x43000000; c.row_stride = 1024; }
      g77_plane_astc8(p, 0x43000000, 1024, 64, v); same("plane of 8x8 ASTC", p, ref, 32); }
    for (int v = MALI_CLUMP_FORMAT_BC1_UNORM; v <= MALI_CLUMP_FORMAT_BC7_UNORM; v++) { NEW(p, 8); pan_cast_and_pack(ref, GENERIC_PLANE, c) { c.clump_ordering = MALI_CLUMP_ORDERING_LINEAR; c.clump_format = v;
        c.size = 1024 * 16; c.pointer = 0x43000000; c.row_stride = 1024; }
      g77_plane_linear(p, 0x43000000, 1024, 16, v); same("plane of BC blocks", p, ref, 32); }
    for (int l = 0; l < 2; l++) { NEW(s, 8); pan_cast_and_pack(ref, SAMPLER, c) { c.minify_nearest = c.magnify_nearest = !l; c.round_to_nearest_even = l; }
      g77_sampler(s, G77_WRAP_CLAMP, l, 1); same("sampler", s, ref, 32); }
    for (int o = 0; o < 2; o++) { NEW(b, 4);
      pan_cast_and_pack(ref, BLEND, c) { c.load_destination = !o; c.round_to_fb_precision = true; c.equation.color_mask = 15;
        c.equation.rgb.a = c.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
        c.equation.rgb.b = c.equation.alpha.b = o ? MALI_BLEND_OPERAND_B_SRC : MALI_BLEND_OPERAND_B_DEST;
        c.equation.rgb.c = c.equation.alpha.c = o ? MALI_BLEND_OPERAND_C_ZERO : MALI_BLEND_OPERAND_C_SRC_ALPHA;
        c.equation.rgb.invert_c = c.equation.alpha.invert_c = !o;
        c.internal.mode = o ? MALI_BLEND_MODE_OPAQUE : MALI_BLEND_MODE_FIXED_FUNCTION; c.internal.fixed_function.num_comps = 4;
        c.internal.fixed_function.rt = o; c.internal.fixed_function.conversion.memory_format = G77_TILE_RGBA8; }
      g77_blend(b, o, o ? G77_BLEND_REPLACE : G77_BLEND_PREMULTIPLIED_OVER, !o, o, G77_TILE_RGBA8, 0); same(o ? "blend replace" : "blend over", b, ref, 16); }
    { NEW(b, 4); pan_cast_and_pack(ref, BLEND, c) { c.enable = false; c.internal.mode = MALI_BLEND_MODE_OFF; }
      g77_blend_off(b); same("blend off", b, ref, 16); }
    { NEW(z, 8); pan_cast_and_pack(ref, DEPTH_STENCIL, c) { c.front_compare_function = c.back_compare_function = c.depth_function = MALI_FUNC_ALWAYS; }
      g77_no_depth(z); same("depth", z, ref, 32); }
    for (int v = 0; v < 4; v++) { NEW(j, 96); const int o = v & 1, cull = v >> 1;
      const struct g77_draw d = {.restart = cull, .cull_front = cull && o, .cull_back = cull && !o, .front_ccw = cull, .mode = G77_TRIANGLES, .first = 4, .vertices = 6, .instances = 2, .index_type = o ? 2 : 0, .base_vertex = -3,
        .indices = o ? 0x44000000 : 0, .varying_bytes = 24, .x0 = 1, .y0 = 2, .x1 = 749, .y1 = 1333, .tiler = 0x45000040, .depth_stencil = 0x46000020, .z1 = 1,
        .blend = 0x47000010, .targets = 1 + o, .opaque = o, .kill = G77_AS_IT_LIKES, .update = G77_AS_IT_LIKES, .position = env, .varying = env, .fragment = env};
      pan_section_pack(ref, MALLOC_VERTEX_JOB, PRIMITIVE, c) { c.draw_mode = MALI_DRAW_MODE_TRIANGLES; c.primitive_restart = cull && o; c.index_type = o ? MALI_INDEX_TYPE_UINT16 : 0; c.secondary_shader = true; c.base_vertex_offset = o ? -3 : 4; c.index_count = 6; }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, INSTANCE_COUNT, c) { c.count = 2; }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, ALLOCATION, c) { c.vertex_packet_stride = 40; c.vertex_attribute_stride = 24; }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, TILER, c) { c.address = 0x45000040; }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, SCISSOR, c) { c.scissor_minimum_x = 1; c.scissor_minimum_y = 2; c.scissor_maximum_x = 749; c.scissor_maximum_y = 1333; }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, PRIMITIVE_SIZE, c) { c.fixed_sized = 1.0f; }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, INDICES, c) { c.address = d.indices; }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, DRAW, c) { c.flags_0.zs_update_operation = c.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_WEAK_EARLY; c.flags_0.allow_forward_pixel_to_kill = o;
        c.flags_0.front_face_ccw = cull; c.flags_0.cull_front_face = cull && o; c.flags_0.cull_back_face = cull && !o; c.flags_0.allow_forward_pixel_to_be_killed = true;
        c.flags_1.sample_mask = 0xffff; c.flags_1.render_target_mask = 1 + 2 * o; c.vertex_array.packet = true; c.maximum_z = 1.0f;
        c.depth_stencil = 0x46000020; c.blend = 0x47000010; c.blend_count = 1 + o; env_fill(&c.shader, &env); }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, POSITION, c) { env_fill(&c, &env); }
      pan_section_pack(ref, MALLOC_VERTEX_JOB, VARYING, c) { env_fill(&c, &env); }
      g77_malloc_vertex(j, &d); same("malloc vertex job", j, ref, 384); }
    for (int v = 0; v < 2; v++) { NEW(j, 96); /* only what depth and stencil change in a draw */
      const struct g77_draw d = {.mode = G77_TRIANGLES, .vertices = 3, .instances = 1, .kill = v ? G77_LATE : G77_EARLY, .update = v ? G77_EARLY : G77_LATE, .keep = v, .no_depth_clip = 1, .position = env, .fragment = env};
      struct g77_draw plain = d; plain.kill = plain.update = 0, plain.keep = 0;
      g77_malloc_vertex(ref, &plain); g77_malloc_vertex(j, &d);
      struct mali_dcd_flags_0_packed now;
      pan_pack(&now, DCD_FLAGS_0, c) { c.allow_forward_pixel_to_be_killed = !v;
        c.pixel_kill_operation = v ? MALI_PIXEL_KILL_FORCE_LATE : MALI_PIXEL_KILL_FORCE_EARLY; c.zs_update_operation = v ? MALI_PIXEL_KILL_FORCE_EARLY : MALI_PIXEL_KILL_FORCE_LATE; }
      memcpy(ref + 32, &now, 4); same("draw with depth", j, ref, 384);
      struct mali_primitive_packed near_far;
      pan_pack(&near_far, PRIMITIVE, c) { c.draw_mode = MALI_DRAW_MODE_TRIANGLES; c.low_depth_cull = c.high_depth_cull = false; c.index_count = 3; }
      same("no near and far planes", j + 8, &near_far, 4); }
    for (int v = 0; v < 4; v++) { NEW(z, 8); const int o = v & 1, two = v >> 1; /* depth and stencil of a draw */
      const struct g77_depth_state d = {.function = 1 + v, .write = o, .from_shader = two, .no_clip = v == 1, .bias = o, .bias_units = o ? 2 : 0, .bias_slope = o ? 1.5f : 0, .bias_clamp = o ? 0.25f : 0,
        .stencil = 1, .stencil_from_shader = two,
        .front = {4, G77_STENCIL_REPLACE, G77_STENCIL_INVERT, G77_STENCIL_INCREMENT, 0x12, 0x34, 0x56},
        .back = {6, G77_STENCIL_ZERO, G77_STENCIL_DECREMENT_WRAP, G77_STENCIL_DECREMENT, 0x9a, 0xbc, 0xde}};
      pan_cast_and_pack(ref, DEPTH_STENCIL, c) { c.depth_function = 1 + v; c.depth_write_enable = o; c.depth_cull_enable = v != 1; c.depth_clamp_mode = v == 1 ? MALI_DEPTH_CLAMP_MODE_BOUNDS : MALI_DEPTH_CLAMP_MODE_0_1; c.depth_source = two ? MALI_DEPTH_SOURCE_SHADER : MALI_DEPTH_SOURCE_FIXED_FUNCTION;
        c.depth_bias_enable = o; c.depth_units = o ? 2 : 0; c.depth_factor = o ? 1.5f : 0; c.depth_bias_clamp = o ? 0.25f : 0; c.stencil_test_enable = true; c.stencil_from_shader = two;
        c.front_compare_function = MALI_FUNC_GREATER; c.front_stencil_fail = MALI_STENCIL_OP_REPLACE; c.front_depth_fail = MALI_STENCIL_OP_INVERT; c.front_depth_pass = MALI_STENCIL_OP_INCR_SAT;
        c.front_write_mask = 0x12; c.front_value_mask = 0x34; c.front_reference_value = 0x56;
        c.back_compare_function = MALI_FUNC_GEQUAL; c.back_stencil_fail = MALI_STENCIL_OP_ZERO; c.back_depth_fail = MALI_STENCIL_OP_DECR_WRAP; c.back_depth_pass = MALI_STENCIL_OP_DECR_SAT;
        c.back_write_mask = 0x9a; c.back_value_mask = 0xbc; c.back_reference_value = 0xde; }
      g77_depth_state(z, &d); same("depth and stencil", z, ref, 32); }
    for (int v = 0; v < 4; v++) { NEW(f, 64); const int z = v & 1, st = v >> 1; /* where depth and stencil go */
      const struct g77_depth_target d = {.depth = z ? 0x51000000 : 0, .stencil = st ? 0x52000000 : 0, .depth_stride = z ? 3008 : 0, .stencil_stride = st ? 768 : 0, .clear_depth = 0.5f, .clear_stencil = 0x7f, .clean_depth = z, .clean_stencil = !z};
      const struct g77_target t = {.base = 0x7e7a0000, .row_stride = 3008, .internal = G77_INTERNAL_RGBA8, .writeback = G77_COLOR_RGBA8, .swizzle = G77_SWIZZLE_RGBA, .tile_bytes_per_pixel = 4};
      struct g77_framebuffer g = {.width = 750, .height = 1334, .x1 = 749, .y1 = 1333, .preload_depth = 1, .pre_frame_dcds = 0x7000000, .target_count = 1, .targets = &t};
      g77_framebuffer(ref, &g);
      uint32_t moved[16]; memcpy(moved, ref + 32, 64);
      if (v) { memset(ref + 32, 0, 64); memcpy(ref + 48, moved, 64); }
      struct mali_framebuffer_parameters_packed part = {0}, none = {0};
      pan_pack(&part, FRAMEBUFFER_PARAMETERS, c) { c.width = 750; c.height = 1334; c.effective_tile_size = 256; c.render_target_count = 1; c.color_buffer_allocation = 1024; c.pre_frame_1 = MALI_PRE_POST_FRAME_SHADER_MODE_INTERSECT; c.z_internal_format = MALI_Z_INTERNAL_FORMAT_D32; c.z_clear = 0.5f; c.s_clear = 0x7f;
        c.z_write_enable = z; c.s_write_enable = st; c.has_zs_crc_extension = v != 0; }
      pan_pack(&none, FRAMEBUFFER_PARAMETERS, c) { c.width = 750; c.height = 1334; c.effective_tile_size = 256; c.render_target_count = 1; c.color_buffer_allocation = 1024; c.pre_frame_1 = MALI_PRE_POST_FRAME_SHADER_MODE_INTERSECT; c.z_internal_format = MALI_Z_INTERNAL_FORMAT_D24; }
      for (int i = 0; i < 16; i++) ref[i] ^= ((uint32_t *)&part)[i] ^ ((uint32_t *)&none)[i];
      if (z) { struct mali_zs_target_packed p; pan_pack(&p, ZS_TARGET, c) { c.write_format = MALI_ZS_FORMAT_D32; c.block_format = MALI_BLOCK_FORMAT_LINEAR; c.msaa = 0; c.clean_tile_write_enable = true; c.base = d.depth; c.row_stride = 3008; }
        for (int i = 0; i < 16; i++) ref[32 + i] |= ((uint32_t *)&p)[i]; }
      if (st) { struct mali_s_target_packed p; pan_pack(&p, S_TARGET, c) { c.write_format = MALI_S_FORMAT_S8; c.block_format = MALI_BLOCK_FORMAT_LINEAR; c.msaa = 0; c.clean_tile_write_enable = true; c.base = d.stencil; c.row_stride = 768; }
        for (int i = 0; i < 16; i++) ref[32 + i] |= ((uint32_t *)&p)[i]; }
      g.depth = &d;
      const uint32_t tag = g77_framebuffer(f, &g); same("framebuffer with depth", f, ref, 256);
      struct mali_framebuffer_pointer_packed p;
      pan_pack(&p, FRAMEBUFFER_POINTER, c) { c.render_target_count = 1; c.zs_crc_extension_present = v != 0; }
      same("framebuffer pointer with depth", &tag, &p, 4); }
    for (int v = 0; v < 2; v++) { NEW(f, 80); /* 4 samples: each stored, or their average */
      const struct g77_depth_target z = {.depth = 0x51000000, .stencil = 0x52000000, .depth_stride = 1536, .stencil_stride = 384, .depth_surface = 1536 * 200, .stencil_surface = 384 * 200};
      const struct g77_target t[2] = {{.base = 0x7e7a0000, .row_stride = 1536, .surface_stride = v ? 0 : 1536 * 200, .internal = G77_INTERNAL_RGBA8, .writeback = G77_COLOR_RGBA8, .swizzle = G77_SWIZZLE_RGBA, .tile_bytes_per_pixel = 4, .all_tiles = v},
        {.base = 0x7f000000, .row_stride = 3072, .surface_stride = v ? 0 : 3072 * 200, .internal = G77_INTERNAL_RGBA16F, .writeback = G77_COLOR_RGBA16F, .swizzle = G77_SWIZZLE_RGBA, .tile_bytes_per_pixel = 8}};
      const struct g77_framebuffer g = {.width = 375, .height = 200, .x1 = 374, .y1 = 199, .samples4 = 1, .sample_table = 0x8000040, .depth = &z, .target_count = 2, .targets = t};
      pan_cast_and_pack(ref, FRAMEBUFFER_PARAMETERS, c) { c.width = 375; c.height = 200; c.bound_max_x = 374; c.bound_max_y = 199; c.sample_count = 4; c.sample_pattern = MALI_SAMPLE_PATTERN_ROTATED_4X_GRID; c.sample_locations = 0x8000040;
        c.tie_break_rule = MALI_TIE_BREAK_RULE_MINUS_180_IN_0_OUT; c.effective_tile_size = 64; c.first_provoking_vertex = true; c.point_sprite_coord_origin_max_y = false; c.render_target_count = 2; c.color_buffer_allocation = 3072; c.z_internal_format = MALI_Z_INTERNAL_FORMAT_D32;
        c.z_write_enable = c.s_write_enable = c.has_zs_crc_extension = true; }
      struct mali_zs_target_packed zp; struct mali_s_target_packed sp;
      pan_pack(&zp, ZS_TARGET, c) { c.write_format = MALI_ZS_FORMAT_D32; c.block_format = MALI_BLOCK_FORMAT_LINEAR; c.msaa = MALI_MSAA_LAYERED; c.base = z.depth; c.row_stride = 1536; c.surface_stride = z.depth_surface; }
      pan_pack(&sp, S_TARGET, c) { c.write_format = MALI_S_FORMAT_S8; c.block_format = MALI_BLOCK_FORMAT_LINEAR; c.msaa = MALI_MSAA_LAYERED; c.base = z.stencil; c.row_stride = 384; c.surface_stride = z.stencil_surface; }
      for (int i = 0; i < 16; i++) ref[32 + i] = ((uint32_t *)&zp)[i] | ((uint32_t *)&sp)[i];
      for (int k = 0; k < 2; k++) pan_cast_and_pack(ref + 48 + 16 * k, RGB_RENDER_TARGET, c) { c.write_enable = true; c.clean_tile_write_enable = v && !k; c.internal_buffer_offset = k ? 64 * 16 : 0;
        c.internal_format = k ? G77_INTERNAL_RGBA16F : G77_INTERNAL_RGBA8; c.writeback_format = k ? G77_COLOR_RGBA16F : G77_COLOR_RGBA8; c.writeback_block_format = MALI_BLOCK_FORMAT_LINEAR; c.swizzle = G77_SWIZZLE_RGBA;
        c.writeback_msaa = v ? MALI_MSAA_AVERAGE : MALI_MSAA_LAYERED; c.writeback_buffer.base = t[k].base; c.writeback_buffer.row_stride = t[k].row_stride; c.writeback_buffer.surface_stride = t[k].surface_stride; }
      g77_framebuffer(f, &g); same("framebuffer with 4 samples", f, ref, 320); }
    { NEW(f, 64); /* OpenGL: the last vertex provokes */
      const struct g77_target t = {.base = 0x7e7a0000, .row_stride = 3008, .internal = G77_INTERNAL_RGBA8, .writeback = G77_COLOR_RGBA8, .swizzle = G77_SWIZZLE_RGBA, .tile_bytes_per_pixel = 4};
      struct g77_framebuffer g = {.width = 750, .height = 1334, .x1 = 749, .y1 = 1333, .target_count = 1, .targets = &t};
      g77_framebuffer(ref, &g), g.provoking_last = 1, g77_framebuffer(f, &g);
      struct mali_framebuffer_parameters_packed first = {0}, last = {0};
      pan_pack(&first, FRAMEBUFFER_PARAMETERS, c) { c.width = 750; c.height = 1334; c.effective_tile_size = 256; c.render_target_count = 1; c.first_provoking_vertex = true; }
      pan_pack(&last, FRAMEBUFFER_PARAMETERS, c) { c.width = 750; c.height = 1334; c.effective_tile_size = 256; c.render_target_count = 1; c.first_provoking_vertex = false; }
      for (int i = 0; i < 16; i++) ref[i] ^= ((uint32_t *)&first)[i] ^ ((uint32_t *)&last)[i];
      same("framebuffer whose last vertex provokes", f, ref, 256); }
    { NEW(j, 96); /* what OpenGL changes in a draw: the width of lines, near and far, samples that are left alone */
      const struct g77_draw plain = {.mode = G77_LINES, .vertices = 2, .instances = 1, .z1 = 1, .position = env, .fragment = env};
      struct g77_draw d = plain; d.size = 2.5f, d.z0 = 0.25f, d.z1 = 0.75f, d.samples4 = 1, d.samples_off = 5;
      g77_malloc_vertex(ref, &plain); g77_malloc_vertex(j, &d);
      struct mali_primitive_size_packed size; struct mali_dcd_flags_0_packed flags; struct mali_dcd_flags_1_packed samples;
      pan_pack(&size, PRIMITIVE_SIZE, c) { c.fixed_sized = 2.5f; }
      pan_pack(&flags, DCD_FLAGS_0, c) { c.allow_forward_pixel_to_be_killed = true; c.aligned_line_ends = c.multisample_enable = c.shader_modifies_coverage = true; }
      pan_pack(&samples, DCD_FLAGS_1, c) { c.sample_mask = 0xaaaa; }
      memcpy(ref + 28, &size, 8), memcpy(ref + 32, &flags, 4), memcpy(ref + 33, &samples, 4);
      const float near_far[2] = {0.25f, 0.75f}; memcpy(ref + 38, near_far, 8);
      same("draw with OpenGL's settings", j, ref, 384); }
    { NEW(t, 48); pan_cast_and_pack(ref, TILER_CONTEXT, c) { c.hierarchy_mask = 0x28; c.sample_pattern = MALI_SAMPLE_PATTERN_ROTATED_4X_GRID; c.fb_width = 750; c.fb_height = 1334; c.heap = 0x20000040; c.first_provoking_vertex = true; }
      g77_tiler(t, 750, 1334, 0x28, 0x20000040, 1, 0); same("tiler context with 4 samples", t, ref, 192); }
    { NEW(t, 8); pan_cast_and_pack(ref, TEXTURE, c) { c.dimension = MALI_TEXTURE_DIMENSION_2D; c.format = G77_FORMAT_RGBA8; c.width = 512; c.height = 256; c.swizzle = G77_SWIZZLE_RGBA; c.array_size = 4; c.surfaces = 0x42000020; }
      g77_texture_2d(t, 512, 256, G77_FORMAT_RGBA8, 0x42000020); g77_texture_layers(t, 4); same("texture of 4 layers", t, ref, 32); }
    { NEW(j, 96); /* what 4 samples change in a draw */
      const struct g77_draw plain = {.mode = G77_TRIANGLES, .vertices = 3, .instances = 1, .position = env, .fragment = env};
      struct g77_draw d = plain; d.samples4 = d.per_sample = d.alpha_to_coverage = 1;
      g77_malloc_vertex(ref, &plain); g77_malloc_vertex(j, &d);
      struct mali_dcd_flags_0_packed now;
      pan_pack(&now, DCD_FLAGS_0, c) { c.allow_forward_pixel_to_be_killed = true; c.multisample_enable = c.evaluate_per_sample = c.alpha_to_coverage = c.shader_modifies_coverage = true; }
      memcpy(ref + 32, &now, 4); same("draw with 4 samples", j, ref, 384);
      const uint16_t places[8] = {96, 32, 224, 96, 32, 160, 160, 224}; uint32_t table[64] = {0};
      g77_sample_table(table, 1); same("places of 4 samples", table, places, 16); }
    { NEW(d, 32);
      pan_cast_and_pack(ref, DRAW, c) { c.flags_0.zs_update_operation = c.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
        c.flags_0.allow_forward_pixel_to_kill = c.flags_0.allow_forward_pixel_to_be_killed = c.flags_0.clean_fragment_write = true;
        c.flags_1.sample_mask = 0xffff; c.flags_1.render_target_mask = 3; c.maximum_z = 1.0f; c.blend = 0x47000010; c.blend_count = 2;
        c.depth_stencil = 0x46000020; env_fill(&c.shader, &env); }
      g77_preload_draw(d, 2, 0x47000010, 0x46000020, &env); same("preload draw", d, ref, 128); }
    { NEW(d, 32);
      pan_cast_and_pack(ref, DRAW, c) { c.flags_0.zs_update_operation = c.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_LATE;
        c.flags_0.allow_forward_pixel_to_be_killed = c.flags_0.clean_fragment_write = true;
        c.flags_1.sample_mask = 0xffff; c.maximum_z = 1.0f; c.depth_stencil = 0x46000020; env_fill(&c.shader, &env); }
      g77_preload_depth_draw(d, 0x46000020, &env); same("depth preload draw", d, ref, 128); }
}

/* write value -> flush in one chain, and a fragment job that clears the panel */
static void decode(void) {
    const uint64_t VA = 0x10000000;
    uint32_t *m = NULL;
    if (posix_memalign((void **)&m, 4096, 65536)) abort();
    memset(m, 0, 65536);
#define AT(off) (m + (off) / 4)
    g77_job_header(AT(0), G77_JOB_WRITE_VALUE, 1, 0, 0, 0, VA + 128);
    g77_write_value(AT(0), G77_WRITE_U32, VA + 0x8000, 0x47373737);
    g77_job_header(AT(128), G77_JOB_CACHE_FLUSH, 2, 1, 0, 0, 0);
    g77_cache_flush(AT(128), 0);
    const struct g77_framebuffer f = {.width = 750, .height = 1334, .x1 = 749, .y1 = 1333, .sample_table = VA + 2048, .target_count = 1,
        .targets = &(struct g77_target){.base = 0x7e7a0000, .row_stride = 3008, .internal = G77_INTERNAL_RGBA8, .writeback = G77_COLOR_RGBA8,
                   .swizzle = G77_SWIZZLE_BGRA, .tile_bytes_per_pixel = 4, .clear = 1, .clear_color = {0xff8040ff, 0xff8040ff, 0xff8040ff, 0xff8040ff}}};
    g77_sample_table(AT(2048), 0);
    const uint64_t tag = g77_framebuffer(AT(1024), &f);
    g77_job_header(AT(512), G77_JOB_FRAGMENT, 1, 0, 0, 0, 0);
    g77_fragment(AT(512), 0, 0, 749, 1333, (VA + 1024) | tag);
    struct pandecode_context *ctx = pandecode_create_context(true);
    pandecode_inject_mmap(ctx, VA, m, 65536, "jobs");
    simple_mtx_lock(&ctx->lock);
    pandecode_jc_v9(ctx, VA, 0x90800010);
    pandecode_jc_v9(ctx, VA + 512, 0x90800010);
}

int main(int argc, char **argv) {
    fields();
    if (argc > 1) decode();
    printf("%d comparisons with Mesa's v9 packers, %s\n", checks, bad ? "FAILED" : "all equal");
    return bad;
}
