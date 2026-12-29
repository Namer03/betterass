#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib.h"

static void print_msg(int level, const char *fmt, va_list args, void *data)
{
    (void) data;
    if (level > 4)
        return;
    fputs("[ass] ", stderr);
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
}

void ba_msg(ASS_Library *lib, int level, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    lib->msg(level, fmt, args, lib->msg_data);
    va_end(args);
}

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

int ba_ncasecmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        int d = lower((uint8_t) *a) - lower((uint8_t) *b);
        if (d || !*a)
            return d;
    }
    return 0;
}

int ba_casecmp(const char *a, const char *b)
{
    return ba_ncasecmp(a, b, SIZE_MAX);
}

int ass_library_version(void)
{
    return LIBASS_VERSION;
}

ASS_Library *ass_library_init(void)
{
    ASS_Library *lib = calloc(1, sizeof(*lib));
    if (!lib)
        return NULL;
    lib->msg = print_msg;
    pthread_mutex_init(&lib->fonts_lock, NULL);
    return lib;
}

void ass_library_done(ASS_Library *lib)
{
    if (!lib)
        return;
    ass_set_fonts_dir(lib, NULL);
    ass_set_style_overrides(lib, NULL);
    ass_clear_fonts(lib);
    pthread_mutex_destroy(&lib->fonts_lock);
    free(lib);
}

void ass_set_message_cb(ASS_Library *lib,
                        void (*cb)(int, const char *, va_list, void *), void *data)
{
    if (cb) {
        lib->msg = cb;
        lib->msg_data = data;
    }
}

void ass_set_fonts_dir(ASS_Library *lib, const char *dir)
{
    free(lib->fonts_dir);
    lib->fonts_dir = dir ? strdup(dir) : NULL;
    lib->fonts_dir_loaded = false;
}

void ass_set_extract_fonts(ASS_Library *lib, int extract)
{
    lib->extract_fonts = !!extract;
}

void ass_set_style_overrides(ASS_Library *lib, char **list)
{
    for (char **s = lib->overrides; s && *s; s++)
        free(*s);
    free(lib->overrides);
    lib->overrides = NULL;
    if (!list)
        return;

    int n = 0;
    while (list[n])
        n++;
    lib->overrides = calloc(n + 1, sizeof(char *));
    for (int i = 0; lib->overrides && i < n; i++)
        lib->overrides[i] = strdup(list[i]);
}

static void add_font(ASS_Library *lib, const char *name, const char *data, int size, bool borrowed)
{
    if (!name || !data || size <= 0)
        return;
    if (lib->n_fonts % 32 == 0) {
        void *grown = realloc(lib->fonts, (lib->n_fonts + 32) * sizeof(*lib->fonts));
        if (!grown)
            return;
        lib->fonts = grown;
    }
    struct ba_font_blob font = {strdup(name), borrowed ? (char *) data : malloc(size), size, borrowed};
    if (!font.name || !font.data) {
        free(font.name);
        if (!borrowed)
            free(font.data);
        return;
    }
    if (!borrowed)
        memcpy(font.data, data, size);
    lib->fonts[lib->n_fonts++] = font;
}

void ass_add_font(ASS_Library *lib, const char *name, const char *data, int size)
{
    add_font(lib, name, data, size, false);
}

void ass_add_font_borrowed(ASS_Library *lib, const char *name, const char *data, int size)
{
    add_font(lib, name, data, size, true);
}

void ass_clear_fonts(ASS_Library *lib)
{
    for (int i = 0; i < lib->n_fonts; i++) {
        free(lib->fonts[i].name);
        if (!lib->fonts[i].borrowed)
            free(lib->fonts[i].data);
    }
    free(lib->fonts);
    lib->fonts = NULL;
    lib->n_fonts = 0;
}

void *ass_malloc(size_t size)
{
    return malloc(size);
}

void ass_free(void *ptr)
{
    free(ptr);
}
