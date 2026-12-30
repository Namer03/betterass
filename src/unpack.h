#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Gets the text not used so far, all in one piece, and tells how much of it is used now.
typedef size_t (*ba_unpacked)(void *ctx, const char *text, size_t len, bool last);

// Unpacks zlib data. The text only ever lies in a buffer that fits the processor's cache.
// The checksum at the end is not looked at.
bool ba_unpack(const uint8_t *data, size_t len, ba_unpacked use, void *ctx);
