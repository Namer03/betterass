#pragma once

#include <stdbool.h>
#include <stdint.h>

#define BA_SOFT_BREAK 0xffffffffu

enum ba_opcode {
    OP_XBORD, OP_YBORD, OP_BORD,
    OP_XSHAD, OP_YSHAD, OP_SHAD,
    OP_FAX, OP_FAY,
    OP_FRX, OP_FRY, OP_FRZ,
    OP_FSCX, OP_FSCY, OP_FSC, OP_FSP, OP_FS,
    OP_BLUR, OP_BE,
    OP_FN, OP_FE, OP_B, OP_I, OP_U, OP_S,
    OP_COLOR, OP_ALPHA, OP_ALPHA_ALL,
    OP_ALIGN,
    OP_POS, OP_MOVE, OP_ORG, OP_FADE,
    OP_CLIP, OP_VCLIP,
    OP_ANIM,
    OP_RESET,
    OP_KT, OP_KF, OP_KO, OP_K,
    OP_PBO, OP_P, OP_Q,
};

struct ba_str {
    uint32_t off, len;
};

struct ba_op {
    uint8_t code;
    bool has_arg;
    uint8_t sel;
    int32_t anim;
    union {
        double d;
        int32_t i;
        uint32_t color;
        struct ba_str str;
        double pt[2];
        struct { double x1, y1, x2, y2; } move;
        int32_t rect[4];
        struct { int32_t a[3], t[4]; bool simple; } fade;
        struct { struct ba_str text; int32_t scale; } vclip;
    };
    int32_t t1, t2;
    int32_t over;       // from this time of the line on, a later one has replaced it
};

struct ba_anim {
    int32_t t1, t2;
    double accel;
};

struct ba_span {
    uint32_t op, n_ops;
    uint32_t cp, n_cps;
    struct ba_str drawing;
};

struct ba_program {
    const char *text;
    struct ba_op *ops;
    struct ba_anim *anims;
    struct ba_span *spans;
    uint32_t *cps;
    uint32_t n_ops, n_anims, n_spans, n_cps;
    bool hard_overrides;
    bool time_varying;
};

struct ba_program *ba_compile(const char *text, size_t len);
