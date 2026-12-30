/* SPDX-License-Identifier: MIT */
/* See mfv9_present.h. Its shaders are made like those of drivers/v3d71/metal/compositor/mfws.c, by Cosmo for Pectin and
 * cam396 for Malum (both MIT). */
#include "mfv9_present.h"

#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

static bool is_scaled(const struct mf_surface *picture, const struct mf_surface *panel) {
    return picture->width != panel->height || picture->height != panel->width;
}
static bool fits(const struct mf_surface *s, const struct mf_surface *panel) {
    if (!is_scaled(s, panel)) return true;
    /* 3:2, give or take the last rows and columns: they repeat */
    const int dx = (int)(panel->height * 3 / 2) - (int)s->width,
              dy = (int)(panel->width * 3 / 2) - (int)s->height;
    return dx >= 0 && dx <= 2 && dy >= 0 && dy <= 2;
}

struct mf_rect mfv9_present_rect(const struct mf_surface *picture, const struct mf_surface *panel,
                                 struct mf_rect r) {
    const int w = (int)panel->height, h = (int)panel->width; /* upright picture on the panel */
    if (is_scaled(picture, panel)) {                         /* output pixel i covers 1.5 i .. 1.5 i + 1.5 */
        /* what is missing at the right and at the bottom repeats the last pixel */
        if (r.x1 >= (int)picture->width) r.x1 = w * 3 / 2;
        if (r.y1 >= (int)picture->height) r.y1 = h * 3 / 2;
        r = (struct mf_rect){r.x0 * 2 / 3, r.y0 * 2 / 3, (r.x1 * 2 + 2) / 3, (r.y1 * 2 + 2) / 3};
    }
    if (r.x0 < 0) r.x0 = 0;
    if (r.y0 < 0) r.y0 = 0;
    if (r.x1 > w) r.x1 = w;
    if (r.y1 > h) r.y1 = h;
    return (struct mf_rect){h - r.y1, r.x0, h - r.y0, r.x1};
}

static nir_shader *vertex(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, mf_nir_options(dev), "present_vs");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec_type(2), "at");
    in->data.location = VERT_ATTRIB_GENERIC0;
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "position");
    out->data.location = VARYING_SLOT_POS;
    nir_def *p = nir_load_var(&b, in);
    nir_store_var(&b, out,
                  nir_vec4(&b, nir_channel(&b, p, 0), nir_channel(&b, p, 1), nir_imm_float(&b, 0),
                           nir_imm_float(&b, 1)),
                  0xf);
    return b.shader;
}

/* where in the picture the average of output pixel i's 1.5 pixels is: with t = floor(1.5 i), an even i covers
 * all of t and half of t + 1, an odd one half of t and all of t + 1. The filter's weights are then 2:1, 1:2. */
static nir_def *middle(nir_builder *b, nir_def *i) {
    nir_def *t = nir_ushr_imm(b, nir_imul_imm(b, i, 3), 1);
    nir_def *odd = nir_u2f32(b, nir_iand_imm(b, i, 1));
    return nir_fadd(b, nir_u2f32(b, t), nir_fadd_imm(b, nir_fmul_imm(b, odd, 1.0 / 3.0), 0.5 + 1.0 / 3.0));
}

static nir_shader *fragment(struct mf_device *dev, uint32_t panel_width, bool scaled) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "present_fs");
    nir_def *at = nir_u2u32(&b, nir_load_pixel_coord(&b));
    nir_def *x = nir_channel(&b, at, 1), *y = nir_isub_imm(&b, panel_width - 1, nir_channel(&b, at, 0));
    nir_tex_instr *t = nir_tex_instr_create(b.shader, 2);
    t->op = scaled ? nir_texop_txl : nir_texop_txf;
    t->sampler_dim = GLSL_SAMPLER_DIM_2D;
    t->dest_type = nir_type_float32;
    t->coord_components = 2;
    nir_def *c = scaled ? nir_vec2(&b, middle(&b, x), middle(&b, y)) : nir_vec2(&b, x, y);
    t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, c);
    t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, scaled ? nir_imm_float(&b, 0) : nir_imm_int(&b, 0));
    nir_def_init(&t->instr, &t->def, 4, 32);
    nir_builder_instr_insert(&b, &t->instr);
    nir_variable *o = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "o");
    o->data.location = FRAG_RESULT_DATA0;
    nir_store_var(&b, o, &t->def, 0xf);
    return b.shader;
}

static const struct mf_render_pipeline *pipeline(struct mfv9_present *p, uint32_t width, bool scaled) {
    for (unsigned i = 0; i < sizeof(p->pipe) / sizeof(p->pipe[0]); i++) {
        struct mfv9_present_pipe *e = &p->pipe[i];
        if (e->ok && e->width == width && e->scaled == scaled) return &e->p;
        if (e->ok) continue;
        static const uint8_t components[] = {2};
        e->ok = mf_pipeline_compile(p->dev, vertex(p->dev), fragment(p->dev, width, scaled), 1, components,
                                    false, false, &e->p, stderr);
        e->width = width;
        e->scaled = scaled;
        return e->ok ? &e->p : NULL;
    }
    return NULL;
}

bool mfv9_present_init(struct mfv9_present *p, struct mf_device *dev) {
    memset(p, 0, sizeof(*p));
    p->dev = dev;
    for (unsigned i = 0; i < MFV9_PRESENT_SLOTS; i++) {
        p->slot[i].pool.bcl_size = p->slot[i].pool.indirect_size = 4096;
        p->slot[i].vertices = mf_bo_create(dev, MFV9_PRESENT_RECTS * 6 * 8, "present");
        if (!p->slot[i].vertices) return false;
    }
    return true;
}
void mfv9_present_finish(struct mfv9_present *p) {
    for (unsigned i = 0; i < MFV9_PRESENT_SLOTS; i++) {
        mf_job_pool_finish(p->dev, &p->slot[i].pool);
        mf_bo_destroy(p->dev, p->slot[i].vertices);
    }
    for (unsigned i = 0; i < sizeof(p->pipe) / sizeof(p->pipe[0]); i++)
        if (p->pipe[i].ok) mf_pipeline_destroy(p->dev, &p->pipe[i].p);
    memset(p, 0, sizeof(*p));
}

bool mfv9_present_encode(struct mfv9_present *p, const struct mf_surface *picture,
                         const struct mf_surface *panel, const struct mf_rect *damage, uint32_t n,
                         struct mf_submit_cl *out) {
    const struct mf_rect whole = {0, 0, (int)picture->width, (int)picture->height};
    if (!fits(picture, panel)) return false;
    const struct mf_render_pipeline *pl = pipeline(p, panel->width, is_scaled(picture, panel));
    if (!pl) return false;
    struct mfv9_present_slot *slot = &p->slot[p->next++ % MFV9_PRESENT_SLOTS];
    float *v = slot->vertices->map;
    uint32_t vertices = 0;
    struct mf_rect all = {0};
    if (!n || n > MFV9_PRESENT_RECTS) damage = &whole, n = 1;
    for (uint32_t i = 0; i < n; i++) {
        const struct mf_rect r = mfv9_present_rect(picture, panel, damage[i]);
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        const float x0 = (float)r.x0 * 2 / (float)panel->width - 1,
                    x1 = (float)r.x1 * 2 / (float)panel->width - 1;
        const float y0 = 1 - (float)r.y0 * 2 / (float)panel->height,
                    y1 = 1 - (float)r.y1 * 2 / (float)panel->height;
        const float q[12] = {x0, y0, x1, y0, x0, y1, x1, y0, x1, y1, x0, y1};
        memcpy(v + 2 * vertices, q, sizeof(q));
        vertices += 6;
        if (all.x1 <= all.x0) all = r;
        if (r.x0 < all.x0) all.x0 = r.x0;
        if (r.y0 < all.y0) all.y0 = r.y0;
        if (r.x1 > all.x1) all.x1 = r.x1;
        if (r.y1 > all.y1) all.y1 = r.y1;
    }
    /* a whole frame needs nothing of the old one */
    const bool everything =
        n == 1 && all.x0 == 0 && all.y0 == 0 && all.x1 == (int)panel->width && all.y1 == (int)panel->height;
    struct mf_job job;
    if (!mf_job_begin_pooled(p->dev, &job, &slot->pool, panel, everything ? MF_LOAD_DONT_CARE : MF_LOAD_LOAD,
                             NULL))
        return false;
    job.render_bbox_only = true;
    struct mf_draw d = {.pipeline = pl,
                        .vb = {.bo = slot->vertices, .stride = 8},
                        .vertex_count = vertices,
                        .num_textures = 1,
                        .vp_w = (float)panel->width,
                        .vp_h = (float)panel->height,
                        .has_scissor = true};
    d.sc_x0 = (uint32_t)all.x0, d.sc_y0 = (uint32_t)all.y0, d.sc_x1 = (uint32_t)all.x1,
    d.sc_y1 = (uint32_t)all.y1;
    d.textures[0] =
        (struct mf_texture_binding){.surface = picture, .linear_filter = true, .clamp_to_edge = true};
    const bool ok = vertices && mf_job_draw(&job, &d) && mf_job_end(&job, out);
    mf_job_destroy(&job);
    return ok;
}
