#include "x86_64/bootcfg.h"
#include "x86_64/allocator.h"
#include "string.h"

#define CFG_MAX     (64u * 1024u)
#define MODE_WIDTH  16u         // "3840x2160,auto  "
#define LOGO_WIDTH  8u          // "l1610   "
#define MODE_KEY    "set gfxmode="
#define LOGO_KEY    "set moslogo="

/* ------------------------------------------------------------ the text */

static size_t put(char* out, size_t at, const char* text, size_t width) {
    size_t n = 0;
    for (; text[n]; n++) out[at + n] = text[n];
    for (; n < width; n++) out[at + n] = ' ';
    return at + n;
}

static size_t put_number(char* out, size_t at, uint32_t v) {
    char digits[10];
    size_t n = 0;
    do { digits[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) out[at++] = digits[--n];
    return at;
}

// The loading picture (boot/grub/theme) whose shape is nearest: GRUB stretches it over the screen.
static const char* logo_for(uint32_t w, uint32_t h) {
    static const struct { const char* name; uint32_t w, h; } shapes[] = {
        { "l169", 16, 9 }, { "l1610", 16, 10 }, { "l32", 3, 2 }, { "l43", 4, 3 }, { "l219", 64, 27 },
    };
    if (!w || !h) return shapes[0].name;
    uint32_t best = 0, best_d = UINT32_MAX;
    for (uint32_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        uint32_t a = (uint32_t)((uint64_t)w * 1000u / h), b = shapes[i].w * 1000u / shapes[i].h;
        uint32_t d = a > b ? a - b : b - a;
        if (d < best_d) { best_d = d; best = i; }
    }
    return shapes[best].name;
}

size_t bootcfg_lines(char* out, size_t cap, uint32_t width, uint32_t height, uint32_t screen_w, uint32_t screen_h) {
    const size_t need = sizeof(BOOTCFG_MARK) - 1 + sizeof(MODE_KEY) - 1 + MODE_WIDTH + 1 +
                        sizeof(LOGO_KEY) - 1 + LOGO_WIDTH + 1;
    if (cap <= need || width > 9999u || height > 9999u) return 0;
    char mode[MODE_WIDTH + 1] = "auto";
    if (width && height) {
        size_t n = put_number(mode, 0, width);
        mode[n++] = 'x';
        n = put_number(mode, n, height);
        mode[put(mode, n, ",auto", 0)] = '\0';
        screen_w = width;
        screen_h = height;
    }
    size_t at = put(out, 0, BOOTCFG_MARK, 0);
    at = put(out, at, MODE_KEY, 0);
    at = put(out, at, mode, MODE_WIDTH);
    out[at++] = '\n';
    at = put(out, at, LOGO_KEY, 0);
    at = put(out, at, logo_for(screen_w, screen_h), LOGO_WIDTH);
    out[at++] = '\n';
    out[at] = '\0';
    return at;
}

static bool field_ok(const uint8_t* p, size_t width) {      // [a-z0-9,x]+ then spaces, then the line's end
    size_t n = 0;
    while (n < width && ((p[n] >= 'a' && p[n] <= 'z') || (p[n] >= '0' && p[n] <= '9') || p[n] == ',')) n++;
    if (!n) return false;
    while (n < width && p[n] == ' ') n++;
    return n == width && p[width] == '\n';
}

// Where the lines start in the file, or -1. Checks all of them, not only the mark.
static int32_t find_lines(const uint8_t* text, uint32_t size, uint32_t* w, uint32_t* h) {
    const uint32_t mark = sizeof(BOOTCFG_MARK) - 1, key = sizeof(MODE_KEY) - 1;
    const uint32_t total = mark + key + MODE_WIDTH + 1 + key + LOGO_WIDTH + 1;
    for (uint32_t i = 0; size >= total && i <= size - total; i++) {
        if (memcmp(text + i, BOOTCFG_MARK, mark) != 0) continue;
        const uint8_t* mode = text + i + mark;
        const uint8_t* logo = mode + key + MODE_WIDTH + 1;
        if (memcmp(mode, MODE_KEY, key) != 0 || !field_ok(mode + key, MODE_WIDTH) ||
            memcmp(logo, LOGO_KEY, key) != 0 || !field_ok(logo + key, LOGO_WIDTH)) return -1;
        uint32_t v[2] = { 0, 0 }, k = 0;
        for (const uint8_t* p = mode + key; k < 2u; p++) {
            if (*p >= '0' && *p <= '9' && v[k] < 10000u) v[k] = v[k] * 10u + (uint32_t)(*p - '0');
            else if (*p == 'x' && k == 0) k = 1;
            else break;
        }
        if (w) *w = v[1] ? v[0] : 0;
        if (h) *h = v[1];
        return (int32_t)i;
    }
    return -1;
}

/* ------------------------------------------------------------ FAT32, reading only */

typedef struct {
    blockdev_t* dev;
    uint32_t sector;            // bytes
    uint32_t per_cluster;       // sectors
    uint64_t fat_lba, data_lba;
    uint32_t clusters;          // the last valid number is clusters + 1
    uint32_t root;
    uint8_t* buf;               // one sector
} fat_t;

static uint32_t rd16(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t rd32(const uint8_t* p) { return rd16(p) | (rd16(p + 2) << 16); }

static bool fat_open(fat_t* f, blockdev_t* dev) {
    memset(f, 0, sizeof(*f));
    f->dev = dev;
    f->sector = dev->sector_size;
    if (f->sector < 512u || f->sector > 4096u) return false;
    f->buf = (uint8_t*)alloc(f->sector);
    if (!f->buf || !blockdev_read(dev, 0, 1, f->buf)) return false;
    const uint8_t* b = f->buf;
    const uint32_t reserved = rd16(b + 14), fats = b[16], fat_size = rd32(b + 36), total = rd32(b + 32);
    f->per_cluster = b[13];
    f->root = rd32(b + 44);
    if (b[510] != 0x55 || b[511] != 0xAA || rd16(b + 11) != f->sector || !f->per_cluster ||
        (f->per_cluster & (f->per_cluster - 1u)) || !reserved || !fats || fats > 2u || !fat_size ||
        rd16(b + 17) || rd16(b + 22) || !total || total > dev->sectors) return false;
    f->fat_lba = reserved;
    f->data_lba = reserved + (uint64_t)fats * fat_size;
    if (f->data_lba >= total) return false;
    f->clusters = (uint32_t)((total - f->data_lba) / f->per_cluster);
    return (uint64_t)f->clusters + 2u <= (uint64_t)fat_size * (f->sector / 4u);
}

static bool cluster_ok(const fat_t* f, uint32_t c) { return c >= 2u && c < f->clusters + 2u; }
static uint64_t cluster_lba(const fat_t* f, uint32_t c) { return f->data_lba + (uint64_t)(c - 2u) * f->per_cluster; }

// The cluster after c; 0 at the end of the chain or when it is broken.
static uint32_t next_cluster(fat_t* f, uint32_t c) {
    if (!blockdev_read(f->dev, f->fat_lba + c / (f->sector / 4u), 1, f->buf)) return 0;
    uint32_t n = rd32(f->buf + (c % (f->sector / 4u)) * 4u) & 0x0FFFFFFFu;
    return cluster_ok(f, n) ? n : 0;
}

// Looks an 8.3 name ("GRUB    CFG") up in the directory that starts at cluster c.
static bool find_entry(fat_t* f, uint32_t c, const char name[12], bool dir, uint32_t* first, uint32_t* size) {
    for (uint32_t hops = 0; cluster_ok(f, c) && hops < 64u; hops++) {
        for (uint32_t s = 0; s < f->per_cluster; s++) {
            if (!blockdev_read(f->dev, cluster_lba(f, c) + s, 1, f->buf)) return false;
            for (uint32_t i = 0; i < f->sector; i += 32u) {
                const uint8_t* e = f->buf + i;
                if (e[0] == 0) return false;
                if (e[0] == 0xE5 || (e[11] & 0x0Fu) == 0x0Fu || (e[11] & 0x08u) ||
                    ((e[11] & 0x10u) != 0) != dir || memcmp(e, name, 11) != 0) continue;
                *first = (rd16(e + 20) << 16) | rd16(e + 26);
                *size = rd32(e + 28);
                return cluster_ok(f, *first);
            }
        }
        c = next_cluster(f, c);
    }
    return false;
}

// The whole of BOOT/GRUB/GRUB.CFG, and which sector holds each part of it.
typedef struct {
    uint8_t* text;              // size bytes, room for whole sectors
    uint64_t* lba;              // of each sector of the text
    uint32_t size, sectors;
} cfg_file_t;

static bool load_cfg(fat_t* f, cfg_file_t* out) {
    uint32_t dir, file, size;
    if (!find_entry(f, f->root, "BOOT       ", true, &dir, &size) ||
        !find_entry(f, dir, "GRUB       ", true, &dir, &size) ||
        !find_entry(f, dir, "GRUB    CFG", false, &file, &size) || !size || size > CFG_MAX) return false;
    out->size = size;
    out->sectors = (size + f->sector - 1u) / f->sector;
    out->text = (uint8_t*)alloc((size_t)out->sectors * f->sector);
    out->lba = (uint64_t*)alloc((size_t)out->sectors * sizeof(uint64_t));
    if (!out->text || !out->lba) return false;
    uint32_t c = file;
    for (uint32_t s = 0; s < out->sectors; s++) {
        if (s && s % f->per_cluster == 0) c = next_cluster(f, c);
        if (!cluster_ok(f, c)) return false;
        out->lba[s] = cluster_lba(f, c) + s % f->per_cluster;
        if (!blockdev_read(f->dev, out->lba[s], 1, out->text + (size_t)s * f->sector)) return false;
    }
    return true;
}

static void close_all(fat_t* f, cfg_file_t* c) {
    if (f->buf) free_mem(f->buf);
    if (c->text) free_mem(c->text);
    if (c->lba) free_mem(c->lba);
}

/* ------------------------------------------------------------ both together */

bool bootcfg_read(blockdev_t* esp, uint32_t* width, uint32_t* height) {
    if (!esp) return false;
    fat_t f;
    cfg_file_t c = { 0 };
    bool ok = fat_open(&f, esp) && load_cfg(&f, &c) && find_lines(c.text, c.size, width, height) >= 0;
    close_all(&f, &c);
    return ok;
}

// Writes the sectors [first, last] of the text and reads them back.
static bool store(fat_t* f, const cfg_file_t* c, uint32_t first, uint32_t last) {
    for (uint32_t s = first; s <= last; s++) {
        const uint8_t* want = c->text + (size_t)s * f->sector;
        if (!blockdev_write(f->dev, c->lba[s], 1, want) || !blockdev_read(f->dev, c->lba[s], 1, f->buf) ||
            memcmp(f->buf, want, f->sector) != 0) return false;
    }
    return true;
}

bool bootcfg_write(blockdev_t* esp, uint32_t width, uint32_t height, uint32_t screen_w, uint32_t screen_h) {
    char lines[160], old[160];
    const size_t n = bootcfg_lines(lines, sizeof(lines), width, height, screen_w, screen_h);
    if (!esp || !n) return false;
    fat_t f;
    cfg_file_t c = { 0 };
    bool ok = fat_open(&f, esp) && load_cfg(&f, &c);
    const int32_t at = ok ? find_lines(c.text, c.size, NULL, NULL) : -1;
    ok = at >= 0;
    if (ok && memcmp(c.text + at, lines, n) != 0) {
        const uint32_t first = (uint32_t)at / f.sector, last = ((uint32_t)at + (uint32_t)n - 1u) / f.sector;
        memcpy(old, c.text + at, n);
        memcpy(c.text + at, lines, n);
        ok = store(&f, &c, first, last);
        if (!ok) {
            memcpy(c.text + at, old, n);
            store(&f, &c, first, last);
        }
    }
    close_all(&f, &c);
    return ok;
}
