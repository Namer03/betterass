#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ass/ass.h"
#include "program.h"

struct ba_font_blob {
    char *name;
    char *data;
    int size;
    bool borrowed;
};

struct ass_library {
    char *fonts_dir;
    bool fonts_dir_loaded;
    pthread_mutex_t fonts_lock;
    int extract_fonts;
    char **overrides;
    struct ba_font_blob *fonts;
    int n_fonts;
    void (*msg)(int level, const char *fmt, va_list args, void *data);
    void *msg_data;
};

enum ba_section {
    SEC_NONE, SEC_INFO, SEC_STYLES, SEC_EVENTS, SEC_FONTS,
};

struct ba_index {
    int *order;
    long long *max_end;
    int n, leaves, looked;
    uint64_t generation;
    bool checked;
};

// Signs that follow the picture are often written as a line for each frame, the same but
// for \pos and \org. How fast such a line moves, script units per ms; 0 if it is not one.
struct ba_motion {
    struct ba_track_end *ends;  // the last line of each chain, by its hash
    float (*speed)[2];
    int n, cap;
    uint64_t generation;
};

struct parser_priv {
    enum ba_section section;
    unsigned headers;
    unsigned features;

    char *font_name;
    char *font_data;
    size_t font_len, font_cap;

    bool check_readorder;
    uint32_t *seen;
    size_t n_seen;

    long long prune_delay;
    long long prune_next;

    char *fields_src;
    uint8_t fields[32];
    int n_fields;

    uint64_t generation;
    pthread_mutex_t index_lock;
    struct ba_index index;
    struct ba_motion motion;
    struct ba_unpacker *unpacker;
};

struct render_priv {
    int top, height, left, width;
    unsigned round;
    struct ba_sheet *sheet;
};

void ba_msg(ASS_Library *lib, int level, const char *fmt, ...);
int ba_casecmp(const char *a, const char *b);
int ba_ncasecmp(const char *a, const char *b, size_t n);
int ba_numpad_align(int v);
void ba_unmark_seen(ASS_Track *track, int id);
void ba_track_defaults(ASS_Track *track);
