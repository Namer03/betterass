#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ba_mosaic {
    uint32_t *px;
    int cols, rows;
    char *sample;
};

// What a cell and the first byte after it have to look like, for comparing many at a time.
struct ba_tile_look {
    uint8_t plain[64], plain_mask[64], tint[64], tint_mask[64];
    int tell, tell_tint;    // the byte that tells the two apart and its value in a tinted one
    int blocks;             // of 16 bytes, 0 if there is no such way
    bool known;
};

struct ba_tiler {
    struct ba_mosaic m;
    int row_room, col;
    uint32_t color;
    bool started, drawing, broken;
    char scale;
    char cell[64], plain[96], tint[96];
    int cell_len, plain_len, tint_len, hole;
    struct ba_tile_look look;
};

size_t ba_tiler_feed(struct ba_tiler *t, const char *text, size_t len, bool last);
bool ba_tiler_finish(struct ba_tiler *t, struct ba_mosaic *out);
void ba_mosaic_free(struct ba_mosaic *m);

bool ba_mosaic_parse(struct ba_mosaic *out, const char *text, size_t len);
bool ba_mosaic_inflate(struct ba_mosaic *out, const uint8_t *data, size_t len, int skip_fields);
