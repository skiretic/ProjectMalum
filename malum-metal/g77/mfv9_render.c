/* The general render passes that Metal pipelines from AIR need (mfcs/render_*.inc). Not written yet: everything here
 * answers 0, which refuses, and the plug-in does not ask. */
#define NOTHING(name) __asm__(".text\n.p2align 2\n.globl _" #name "\n_" #name ":\n  mov x0, #0\n  ret\n")
NOTHING(mf_air_cache_read);
NOTHING(mf_air_cache_write);
NOTHING(mf_format_is_int);
NOTHING(mf_format_norm);
NOTHING(mf_format_tlb_resolvable);
NOTHING(mf_job_begin_targets_layers);
NOTHING(mf_job_copy_rt0);
NOTHING(mf_job_count_samples);
NOTHING(mf_job_draw_new_bos);
NOTHING(mf_job_set_zs_targets);
NOTHING(mf_job_touched);
NOTHING(mf_miptree_layout);
NOTHING(mf_pipeline_borrow_vs);
NOTHING(mf_pipeline_compile_cs);
NOTHING(mf_pipeline_compile_fs_targets_cb);
NOTHING(mf_pipeline_compile_layered_vertex);
NOTHING(mf_pipeline_compile_vs_with_cs);
NOTHING(mf_pipeline_finish_vertex);
NOTHING(mf_pipeline_fs_inputs_equal);
NOTHING(mf_pipeline_vs_compatible);
NOTHING(mf_surface_init_miptree_level);
NOTHING(mf_validate_submit);
NOTHING(mf_vs_compile_for_inputs);
NOTHING(mf_vs_prepare);
