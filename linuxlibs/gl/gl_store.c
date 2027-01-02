// libGL: textures that are not being drawn are kept packed in the program's own memory.
//
// Games load far more textures than a picture needs: Project Zomboid uploads 2 GB of them before
// its menu. FarcadeGL surfaces are plain 32-bit pixels in the kernel's memory, so a large texture
// that only gets its image from the program stays here, packed without loss, until a draw uses it.
// Surfaces that have not been used for the longest time go again when there are too many of them.
// Textures that are drawn to, changed in part or given a new image again and again ("lazy" off)
// have only their surface.
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gl_int.h"

#define LAZY_TEXELS (64 * 64)           // smaller ones are not worth it

/* ---- packing: the QOI code for 32-bit texels ---- */

enum { OP_INDEX = 0x00, OP_DIFF = 0x40, OP_LUMA = 0x80, OP_RUN = 0xC0, OP_RGB = 0xFE, OP_RGBA = 0xFF };
static inline uint32_t slot(uint32_t v) { return ((v >> 16 & 255) * 3 + (v >> 8 & 255) * 5 + (v & 255) * 7 + (v >> 24) * 11) & 63; }

// out: room for 5 bytes a texel.
static size_t pack(const uint32_t* in, size_t n, uint8_t* out) {
    uint32_t seen[64] = { 0 }, last = 0xFF000000u;
    uint8_t* p = out;
    int run = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = in[i];
        if (v == last) {
            if (++run == 62) { *p++ = OP_RUN | 61; run = 0; }
            continue;
        }
        if (run) { *p++ = (uint8_t)(OP_RUN | (run - 1)); run = 0; }
        uint32_t s = slot(v);
        if (seen[s] == v) *p++ = (uint8_t)(OP_INDEX | s);
        else {
            seen[s] = v;
            if ((v ^ last) >> 24) { *p++ = OP_RGBA; memcpy(p, &v, 4); p += 4; }
            else {
                int r = (int8_t)((v >> 16) - (last >> 16)), g = (int8_t)((v >> 8) - (last >> 8)), b = (int8_t)(v - last);
                int rg = (int8_t)(r - g), bg = (int8_t)(b - g);
                if (r >= -2 && r <= 1 && g >= -2 && g <= 1 && b >= -2 && b <= 1) *p++ = (uint8_t)(OP_DIFF | (r + 2) << 4 | (g + 2) << 2 | (b + 2));
                else if (g >= -32 && g <= 31 && rg >= -8 && rg <= 7 && bg >= -8 && bg <= 7) { *p++ = (uint8_t)(OP_LUMA | (g + 32)); *p++ = (uint8_t)((rg + 8) << 4 | (bg + 8)); }
                else { *p++ = OP_RGB; memcpy(p, &v, 3); p += 3; }
            }
        }
        last = v;
    }
    if (run) *p++ = (uint8_t)(OP_RUN | (run - 1));
    return (size_t)(p - out);
}

static void unpack(const uint8_t* p, uint32_t* out, size_t n) {
    uint32_t seen[64] = { 0 }, v = 0xFF000000u;
    for (size_t i = 0; i < n;) {
        uint32_t k = *p++;
        if (k == OP_RGBA) { memcpy(&v, p, 4); p += 4; }
        else if (k == OP_RGB) { memcpy(&v, p, 3); p += 3; }     // the top byte stays
        else if (k >= OP_RUN) { for (k -= OP_RUN - 1; k; k--) out[i++] = v; continue; }
        else if (k >= OP_LUMA) {
            uint32_t g = k - OP_LUMA - 32, d = *p++;
            v = (v & 0xFF000000u) | ((v + ((g + (d >> 4) - 8) << 16)) & 0xFF0000u) | ((v + (g << 8)) & 0xFF00u) | ((v + g + (d & 15) - 8) & 0xFFu);
        } else if (k >= OP_DIFF)
            v = (v & 0xFF000000u) | ((v + (((k >> 4 & 3) - 2) << 16)) & 0xFF0000u) | ((v + (((k >> 2 & 3) - 2) << 8)) & 0xFF00u) | ((v + (k & 3) - 2) & 0xFFu);
        else { out[i++] = v = seen[k]; continue; }
        seen[slot(v)] = v;
        out[i++] = v;
    }
}

/* ---- textures ---- */

static int side(int s, int level) { s >>= level; return s ? s : 1; }
static size_t surface_bytes(const texture_t* t) { size_t n = (size_t)t->w * (size_t)t->h * 4; return t->levels > 1 ? n + n / 3 : n; }

static size_t budget(void) {
    static size_t bytes;
    if (bytes) return bytes;
    const char* mb = getenv("MOS_GL_TEXTURES_MB");
    if (mb && atoi(mb) > 0) return bytes = (size_t)atoi(mb) << 20;
    long pages = sysconf(_SC_PHYS_PAGES);
    size_t n = pages > 0 ? (size_t)pages * 4096 / 6 : 0;
    return bytes = n < (128u << 20) ? 128u << 20 : n > (1536u << 20) ? 1536u << 20 : n;
}

static void evict(context_t* c, texture_t* t) {
    c->shared->lazy_bytes -= surface_bytes(t);
    gl_surface_drop(c, t);
}

// Frees surfaces that can be made again until `want` more bytes fit; those of waiting commands stay.
static bool make_room(context_t* c, size_t want, size_t limit) {
    shared_t* s = c->shared;
    if (s->refs > 1) return false;      // another context may have waiting commands with them
    bool any = false;
    while (s->lazy_bytes && s->lazy_bytes + want > limit) {
        texture_t* old = NULL;
        for (GLuint i = 1; i < s->textures.cap; i++) {
            texture_t* t = s->textures.v[i];
            if (t && t->lazy && t->surface && t->serial != c->serial && (!old || t->serial < old->serial)) old = t;
        }
        if (!old) break;
        evict(c, old);
        any = true;
    }
    return any;
}

static void drop_level(texture_t* t, int level) {
    free(t->packed[level]);
    t->packed[level] = NULL;
}

// The image goes, packed or not.
void gl_texture_clear(context_t* c, texture_t* t) {
    if (t->lazy && t->surface) evict(c, t);
    else gl_surface_drop(c, t);
    for (int i = 0; i < GL_LEVELS; i++) drop_level(t, i);
    t->lazy = t->generated = false;
}

// A new image of level 0 is coming, with its texels: true when it is to be kept packed.
bool gl_lazy_begin(context_t* c, texture_t* t, int w, int h) {
    if (!t->name || t->depth || t->target_use || w * h < LAZY_TEXELS) return false;
    bool again = (t->surface || t->lazy) && t->w == w && t->h == h;
    if (again && ++t->uploads > 2) return false;       // it keeps changing: a video or so
    gl_texture_clear(c, t);
    t->lazy = true;
    t->w = w;
    t->h = h;
    t->levels = 1;
    t->mips = false;
    return true;
}

// Texels of a whole level. False: no memory.
bool gl_lazy_store(context_t* c, texture_t* t, int level, const uint32_t* px) {
    shared_t* s = c->shared;
    size_t n = (size_t)side(t->w, level) * (size_t)side(t->h, level);
    if (t->surface) evict(c, t);
    if (s->scratch_size < n * 5) {
        free(s->scratch);
        s->scratch = malloc(n * 5);
        s->scratch_size = s->scratch ? n * 5 : 0;
        if (!s->scratch) return false;
    }
    size_t bytes = pack(px, n, s->scratch);
    uint8_t* p = malloc(bytes);
    if (!p) return false;
    memcpy(p, s->scratch, bytes);
    drop_level(t, level);
    t->packed[level] = p;
    if (t->levels <= level) t->levels = level + 1;
    return true;
}

// The smaller levels are to be made from level 0.
void gl_lazy_mipmaps(context_t* c, texture_t* t) {
    if (t->surface) evict(c, t);
    for (int i = 1; i < GL_LEVELS; i++) drop_level(t, i);
    t->generated = true;
    for (t->levels = 1; (t->w | t->h) >> t->levels; t->levels++) {}
}

// Makes sure that an image is where FarcadeGL can use it. Not between room() and the commands it is for.
void gl_resident(context_t* c, texture_t* t) {
    if (!t->lazy) return;
    if (t->surface) { t->serial = c->serial; return; }
    size_t bytes = surface_bytes(t);
    uint32_t* px = malloc((size_t)t->w * (size_t)t->h * 4);
    if (!px) { gl_fail(c, GL_OUT_OF_MEMORY, "unpacking a texture"); return; }
    make_room(c, bytes, budget());
    while (!gl_surface_try(c, t, t->w, t->h, t->levels > 1))
        if (!make_room(c, bytes, c->shared->lazy_bytes)) {
            if (c->words) { gl_submit(c); continue; }      // those of the waiting commands can go then
            gl_fail(c, GL_OUT_OF_MEMORY, "no memory for a %dx%d texture", t->w, t->h);
            free(px);
            return;
        }
    c->shared->lazy_bytes += bytes;
    for (int i = 0; i < t->levels && (!i || !t->generated); i++) {
        if (!t->packed[i]) continue;
        int w = side(t->w, i), h = side(t->h, i);
        unpack(t->packed[i], px, (size_t)w * (size_t)h);
        gl_surface_write(t, i, w, h, px);
    }
    free(px);
    if (t->generated && t->mips) *gl_emit(c, FGPU_OP_GENERATE_MIPMAPS, 1) = t->surface;
    t->serial = c->serial;
}

// The program is about to change a part of it or draw to it: from now on there is only the surface.
void gl_texture_own(context_t* c, texture_t* t) {
    if (!t->lazy) return;
    gl_resident(c, t);
    if (!t->surface) return;
    c->shared->lazy_bytes -= surface_bytes(t);
    for (int i = 0; i < GL_LEVELS; i++) drop_level(t, i);
    t->lazy = t->generated = false;
}
