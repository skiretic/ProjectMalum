/* What the plug-in calls of the AIR renderer (malum-air2v3d/runtime/mfcs.h), for a build without it. Metal functions are
 * not compiled for the Mali yet: there are no pipelines and no passes from AIR, so nothing is ever queued, busy or worth
 * waiting for. The plug-in asks mfcs_init() and mfrp_backend_available() first, and both say no there. */
#include "mfcs.h"
#include "mfv3d_iokit.h"

#include <string.h>

void mfcs_clean(uint32_t conn, uint32_t handle, uint32_t va, uint32_t bytes, int app) {
    mf_iokit_clean(conn, handle, va, bytes, app ? MF_CLEAN_APP : MF_CLEAN_BLIT);
}
void mfcs_set_cleaning(int ranges, int reads) {
    mf_iokit_set_cleaning(ranges, reads);
}
void mfcs_perf_take(struct mfcs_perf_frame *out) { /* NULL: the frame is over, nobody wants the numbers */
    if (out) memset(out, 0, sizeof(*out));
}
void mfrp_merge_stats(struct mfrp_merge_stats *out) {
    memset(out, 0, sizeof(*out));
}
void mfrp_debug_counts(uint64_t *translations, uint64_t *compiles, uint32_t *queued, uint32_t *threads) {
    *translations = *compiles = 0;
    *queued = *threads = 0;
}
const char *mfrp_alone_reason_name(unsigned reason) {
    (void)reason;
    return "none";
}
const char *mfrp_run_reason_name(unsigned reason) {
    (void)reason;
    return "none";
}
/* Rows of depth and stencil planes in memory. */
uint32_t mfrp_zs_pitch(uint32_t width, uint32_t height) {
    (void)height;
    return (width * 4 + 63) & ~63u;
}
uint32_t mfrp_s8_pitch(uint32_t width, uint32_t height) {
    (void)height;
    return (width + 63) & ~63u;
}

/* The rest does nothing and answers 0. */
#define NOTHING(name) __asm__(".text\n.p2align 2\n.globl _" #name "\n_" #name ":\n  mov x0, #0\n  ret\n")
NOTHING(mfcs_bind_depth_plane);
NOTHING(mfcs_bind_stencil_plane);
NOTHING(mfcs_dispatch);
NOTHING(mfcs_invalidate_bo);
NOTHING(mfcs_log_failure);
NOTHING(mfcs_perf_add_sync);
NOTHING(mfcs_pipeline_destroy);
NOTHING(mfcs_pipeline_imageblock_pixel_bytes);
NOTHING(mfcs_pipeline_max_threads);
NOTHING(mfcs_pipeline_most_threads);
NOTHING(mfcs_pipeline_static_shared);
NOTHING(mfcs_pipeline_tex_write_mask);
NOTHING(mfcs_pipeline_tile_rt_mask);
NOTHING(mfcs_surface_written);
NOTHING(mfrp_buffer_reads);
NOTHING(mfrp_can_join);
NOTHING(mfrp_cancel_background);
NOTHING(mfrp_desktop_barrier);
NOTHING(mfrp_draw);
NOTHING(mfrp_draw_barrier);
NOTHING(mfrp_draw_ready);
NOTHING(mfrp_enqueue);
NOTHING(mfrp_finish);
NOTHING(mfrp_pass_abort);
NOTHING(mfrp_pass_barrier);
NOTHING(mfrp_pass_begin);
NOTHING(mfrp_pass_count);
NOTHING(mfrp_pass_counts);
NOTHING(mfrp_pass_end_mip);
NOTHING(mfrp_pass_note_range);
NOTHING(mfrp_pass_set_color_store);
NOTHING(mfrp_pass_set_prepare_split);
NOTHING(mfrp_pass_set_zs_store);
NOTHING(mfrp_pipeline_config);
NOTHING(mfrp_pipeline_destroy);
NOTHING(mfrp_pipeline_indirect);
NOTHING(mfrp_pipeline_indirect_texture);
NOTHING(mfrp_pipeline_writes_memory);
NOTHING(mfrp_range_busy);
NOTHING(mfrp_reclaim);
NOTHING(mfrp_resource_busy);
NOTHING(mfrp_s8_move);
NOTHING(mfrp_self_read_mask);
NOTHING(mfrp_set_async);
NOTHING(mfrp_set_bin_window);
NOTHING(mfrp_set_compile_threads);
NOTHING(mfrp_set_depth);
NOTHING(mfrp_set_foreign_wait);
NOTHING(mfrp_track_output);
NOTHING(mfrp_wait_cpu);
NOTHING(mfrp_wait_draw);
NOTHING(mfrp_wait_queued_access);
NOTHING(mfrp_wait_range);
NOTHING(mfrp_wait_resource);
NOTHING(mfrp_ws_bound_draws);

/* mfv3d_device.c is built for its buffers and statistics. What it does for the V3D itself is never called. */
NOTHING(v3d_compiler_free);
NOTHING(v3d_compiler_init);
NOTHING(v3d_get_device_info);
