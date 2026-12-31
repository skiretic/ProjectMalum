#pragma once
#include <stddef.h>

/* What a QuartzCore texture stage reads ("_I<name>"). */
enum {
    RV_IN_NONE = 0,
    RV_IN_SRC,  /* the texture as it is */
    RV_IN_XRG,  /* (.rgb, 1) */
    RV_IN_SAR,  /* .grab: A R G B bytes in a BGRA8 texture */
    RV_IN_SXR,  /* (.gra, 1): X R G B bytes in a BGRA8 texture */
    RV_IN_ARA,  /* .abgr: A B G R bytes in an RGBA8 texture */
    RV_IN_ARX,  /* (.abg, 1): X B G R bytes in an RGBA8 texture */
    RV_IN_RED,  /* .rrrr */
    RV_IN_GRN,  /* .gggg */
    RV_IN_BLU,  /* .bbbb */
    RV_IN_ALP,  /* .aaaa */
    RV_IN_INV,  /* 1 - texture */
    RV_IN_AAA1, /* (.aaa, 1) */
    RV_IN_RRR1, /* (.rrr, 1) */
    RV_IN_RRRG, /* .rrrg */
    RV_IN_DFR,  /* sdf_rgba_image: (A.x r + A.y, A.z g + A.w, A.z b + A.w, 1) */
    RV_IN_DFA,  /* sdf_a_image: (A.x a + A.y, g, b, 1) */
    RV_IN_LAST_TEXTURED = RV_IN_DFA,
    RV_IN_BLK,  /* (0, 0, 0, 1) */
    RV_IN_WHT,  /* (1, 1, 1, 1) */
    RV_IN_ZERO, /* (0, 0, 0, 0) */
    RV_IN_SQR,  /* coverage of a square */
    RV_IN_CIR,  /* coverage of a circle */
    RV_IN_SUP,  /* coverage of a corner with continuous curvature */
    RV_IN_SCF,  /* the field of such a corner */
    RV_IN_RRG,  /* rr_gaussian_image: shadow of a rounded rectangle */
    RV_IN_REF,  /* rect_field_image: max(|x|, |y|) - 1 */
    RV_IN_RSD,  /* rect_sdf_image: (distance, normal.xy, 1) */
    RV_IN_SCD,  /* the same for corners with continuous curvature */
    RV_IN_UEC,  /* coverage of a rectangle whose corners have a radius of their own each */
    RV_IN_UES,  /* the same with continuous curvature */
    RV_IN_USD,  /* as RV_IN_SCD, with a radius for each corner */
    RV_IN_DST,  /* the current destination pixel */
};
#define RV_IN_TEXTURED(x) ((x) >= RV_IN_SRC && (x) <= RV_IN_LAST_TEXTURED)
#define RV_IN_UNEVEN(x) ((x) == RV_IN_UEC || (x) == RV_IN_UES)
/* only drawn here without a GPU: a working one runs the shader itself */
#define RV_IN_ALONE(x) (RV_IN_UNEVEN(x) || (x) == RV_IN_USD)
/* a distance and its direction that are worked out, not read */
#define RV_IN_DISTANCE(x) ((x) == RV_IN_RSD || (x) == RV_IN_SCD || (x) == RV_IN_USD)
/* inputs with parameters in the shader's image_arg */
#define RV_IN_HAS_ARG(x)                                                                                     \
    ((x) == RV_IN_SUP || (x) == RV_IN_SCF || (x) == RV_IN_RRG || (x) == RV_IN_RSD || (x) == RV_IN_SCD ||     \
     (x) == RV_IN_DFR || (x) == RV_IN_DFA || RV_IN_ALONE(x))

/* CA::OGL::ImageFunction. The generic shader selects an input by number, a specialized one by name. */
static const struct {
    unsigned char function;
    char name[4];
    unsigned char input;
} kImageInputs[] = {
    {0, "src", RV_IN_SRC},   {1, "xrg", RV_IN_XRG},   {2, "sar", RV_IN_SAR},   {3, "sxr", RV_IN_SXR},
    {6, "ara", RV_IN_ARA},   {7, "arx", RV_IN_ARX},   {8, "blk", RV_IN_BLK},   {9, "sqr", RV_IN_SQR},
    {10, "cir", RV_IN_CIR},  {14, "rrg", RV_IN_RRG},  {19, "ref", RV_IN_REF},  {20, "rsd", RV_IN_RSD},
    {23, "clr", RV_IN_ZERO}, {24, "red", RV_IN_RED},  {25, "alp", RV_IN_ALP},  {32, "inv", RV_IN_INV},
    {33, "sa1", RV_IN_AAA1}, {34, "sr1", RV_IN_RRR1}, {35, "srg", RV_IN_RRRG}, {37, "wht", RV_IN_WHT},
    {38, "grn", RV_IN_GRN},  {39, "blu", RV_IN_BLU},  {42, "dst", RV_IN_DST},  {46, "dfr", RV_IN_DFR},
    {47, "dfa", RV_IN_DFA},  {11, "sup", RV_IN_SUP},  {18, "scf", RV_IN_SCF},  {21, "scd", RV_IN_SCD},
    {15, "uec", RV_IN_UEC},  {16, "ues", RV_IN_UES},  {22, "usd", RV_IN_USD},
};

/* RV_IN_NONE: an input the built-in renderer does not know */
static inline int rv_input_for_function(unsigned function) {
    for (size_t i = 0; i < sizeof(kImageInputs) / sizeof(kImageInputs[0]); ++i)
        if (kImageInputs[i].function == function) return kImageInputs[i].input;
    return RV_IN_NONE;
}

/* What becomes of an image's coordinates before it is read: byte 1 of its record in the generic shader's
 * configuration, or a token after the input's name. The built-in renderer reads the image where the vertices say.
 * A clamp to the source rectangle makes no difference to it as long as the vertices stay on the picture
 * (rv_reads_outside); a radial or conic gradient ("Crd") and the repeated
 * middle of a control ("Ctl") would become something else. */
enum { RV_COORD_NONE = 0, RV_COORD_RADIAL = 1, RV_COORD_CONIC = 2, RV_COORD_CLAMP = 5 };
/* RV_COORD_RADIAL or RV_COORD_CONIC if the token names nothing else, otherwise RV_COORD_NONE */
static inline int rv_input_gradient(const char *token) {
    if (token[0] != 'C' || (token[1] && token[2] && token[3] && token[3] != '_')) return RV_COORD_NONE;
    if (token[1] == 'r' && token[2] == 'd') return RV_COORD_RADIAL;
    if (token[1] == 'c' && token[2] == 'n') return RV_COORD_CONIC;
    return RV_COORD_NONE;
}
/* Where a gradient's row of colors is read, for coordinates around its center */
static inline void rv_gradient_coordinates(int kind, float *u, float *v) {
    if (kind == RV_COORD_RADIAL)
        *u = __builtin_sqrtf(*u * *u + *v * *v);
    else if (kind == RV_COORD_CONIC) {
        const float turn = __builtin_atan2f(*v, -*u) * 0.15915494f;
        *u = turn < 0.0f ? turn + 1.0f : turn;
    } else
        return;
    *v = 0.5f;
}
static inline int rv_input_moves(const char *token) {
    for (; *token && *token != '_'; ++token)
        if (token[0] == 'C' && token[1] >= 'a' && token[1] <= 'z' && !(token[1] == 'c' && token[2] == 'l'))
            return 1;
    return 0;
}

static inline int rv_input_for_name(const char *name) {
    for (size_t i = 0; i < sizeof(kImageInputs) / sizeof(kImageInputs[0]); ++i) {
        const char *k = kImageInputs[i].name;
        if (name[0] == k[0] && name[1] == k[1] && name[2] == k[2]) return kImageInputs[i].input;
    }
    return RV_IN_NONE;
}
