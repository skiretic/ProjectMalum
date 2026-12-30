/* SPDX-License-Identifier: MIT */
/* The last pass: the landscape picture onto the panel, which is mounted upright and scanned out as it is.
 * Landscape pixel (x, y) is panel pixel (panel width - 1 - y, x). In the scaled mode the desktop is drawn 1.5
 * times as large as the panel, and this pass brings it down as well: every panel pixel is the exact average of
 * the 1.5 x 1.5 pixels it covers, with one filtered texture access. */
#ifndef MFV9_PRESENT_H
#define MFV9_PRESENT_H
#include "mfv3d.h"

enum { MFV9_PRESENT_SLOTS = 3, MFV9_PRESENT_RECTS = 32 };
struct mfv9_present {
    struct mf_device *dev;
    struct mfv9_present_slot { /* one frame that may still be in flight */
        struct mf_job_pool pool;
        struct mf_bo *vertices;
    } slot[MFV9_PRESENT_SLOTS];
    uint32_t next;
    struct mfv9_present_pipe {
        bool ok, scaled;
        uint32_t width;
        struct mf_render_pipeline p;
    } pipe[4];
};
bool mfv9_present_init(struct mfv9_present *p, struct mf_device *dev);
void mfv9_present_finish(struct mfv9_present *p);
/* 'picture': BGRA8, panel height x panel width, or about 1.5 times that. 'damage': rectangles of the picture
 * that changed since 'panel' last got it, n 0: everything. Only they are written. The caller submits, and does
 * not come back to a slot (3 calls later) before that job has ended. */
bool mfv9_present_encode(struct mfv9_present *p, const struct mf_surface *picture,
                         const struct mf_surface *panel, const struct mf_rect *damage, uint32_t n,
                         struct mf_submit_cl *out);
/* the panel's rectangle for one of the picture's */
struct mf_rect mfv9_present_rect(const struct mf_surface *picture, const struct mf_surface *panel,
                                 struct mf_rect r);
#endif
