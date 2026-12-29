#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sys.h"

char *ba_strndup(const char *s, size_t n)
{
    size_t len = strnlen(s, n);
    char *copy = malloc(len + 1);
    if (!copy)
        return NULL;
    memcpy(copy, s, len);
    copy[len] = 0;
    return copy;
}

double ba_clock_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

#ifdef _WIN32

#include <malloc.h>
#include <windows.h>

size_t ba_memory_share(size_t bytes)
{
    return bytes;
}

int ba_cpus(void)
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors;
}

void *ba_aligned_alloc(size_t align, size_t size)
{
    return _aligned_malloc(size, align);
}

void ba_aligned_free(void *p)
{
    _aligned_free(p);
}

void *ba_pages_alloc(size_t size)
{
    return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

void ba_pages_free(void *p, size_t size)
{
    (void) size;
    VirtualFree(p, 0, MEM_RELEASE);
}

static wchar_t *widen(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc(n * sizeof(wchar_t)) : NULL;
    if (w)
        MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

FILE *ba_fopen(const char *path)
{
    wchar_t *w = widen(path);
    FILE *f = w ? _wfopen(w, L"rb") : NULL;
    free(w);
    return f;
}

void ba_list_dir(const char *path, void (*visit)(void *ctx, const char *name), void *ctx)
{
    wchar_t *w = widen(path);
    _WDIR *dir = w ? _wopendir(w) : NULL;
    free(w);
    if (!dir)
        return;
    struct _wdirent *ent;
    while ((ent = _wreaddir(dir))) {
        char name[1024];
        if (WideCharToMultiByte(CP_UTF8, 0, ent->d_name, -1, name, sizeof(name), NULL, NULL) > 0)
            visit(ctx, name);
    }
    _wclosedir(dir);
}

#else

#include <sys/mman.h>
#include <unistd.h>

size_t ba_memory_share(size_t bytes)
{
    static int known;
    int mb = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (!mb) {
        long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
        mb = pages > 0 && size > 0 ? pages / ((1 << 20) / size) : 1700;
        mb = mb < 400 ? 400 : mb > 1700 ? 1700 : mb;
        __atomic_store_n(&known, mb, __ATOMIC_RELAXED);
    }
    return bytes / 1700 * mb;
}

int ba_cpus(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n < 1 ? 1 : n;
}

void *ba_aligned_alloc(size_t align, size_t size)
{
    void *p;
    return posix_memalign(&p, align, size) ? NULL : p;
}

void ba_aligned_free(void *p)
{
    free(p);
}

void *ba_pages_alloc(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

void ba_pages_free(void *p, size_t size)
{
    munmap(p, size);
}

FILE *ba_fopen(const char *path)
{
    return fopen(path, "rb");
}

void ba_list_dir(const char *path, void (*visit)(void *ctx, const char *name), void *ctx)
{
    DIR *dir = opendir(path);
    if (!dir)
        return;
    struct dirent *ent;
    while ((ent = readdir(dir)))
        visit(ctx, ent->d_name);
    closedir(dir);
}

#endif
