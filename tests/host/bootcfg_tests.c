// Host tests for the display lines of the boot partition (src/impl/install/bootcfg.c) on a volume made by the
// installer's own FAT32 writer: a change touches nothing but those characters, and anything unexpected on
// the partition means nothing is written. Build and run: make test-host
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "x86_64/bootcfg.h"
#include "x86_64/fat32.h"

static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); failures++; } } while (0)

void* alloc(size_t n) { return calloc(1, n); }
void* alloc_unzeroed(size_t n) { return malloc(n); }
void* alloc_resize(void* p, size_t n) { return realloc(p, n); }
void free_mem(void* p) { free(p); }
void serial_write_str(const char* s) { (void)s; }

#define SECTORS (64u * 2048u)       // 64 MiB
static uint8_t* disk;
static int writes, fail_write_at, corrupt_write_at;
static uint8_t touched[SECTORS];     // written since the volume was made
bool blockdev_read(blockdev_t* d, uint64_t lba, uint32_t n, void* out) {
    if (lba + n > d->sectors) return false;
    memcpy(out, disk + lba * 512u, n * 512u);
    return true;
}
bool blockdev_write(blockdev_t* d, uint64_t lba, uint32_t n, const void* in) {
    writes++;
    if (lba + n > d->sectors || writes == fail_write_at) return false;
    memcpy(disk + lba * 512u, in, n * 512u);
    memset(touched + lba, 1, n);
    if (writes == corrupt_write_at) disk[lba * 512u + 7u] ^= 1u;
    return true;
}
static blockdev_t dev = { .sector_size = 512, .sectors = SECTORS };

// pad: text before the lines, to put them across a sector or cluster border.
static void make_volume(uint32_t pad, const char* lines) {
    memset(disk, 0, SECTORS * 512u);
    writes = fail_write_at = corrupt_write_at = 0;
    char* cfg = calloc(1, 70000);
    memset(cfg, '#', pad);
    if (pad) cfg[pad - 1] = '\n';
    strcat(cfg, lines);
    strcat(cfg, "menuentry \"Minimal-OS\" {\n\tboot\n}\n");
    static uint8_t kernel[300000];
    for (size_t i = 0; i < sizeof(kernel); i++) kernel[i] = (uint8_t)(i * 7u);
    fat32_builder_t* fs = fat32_create(&dev, "MOSBOOT", 1);
    uint32_t boot = fat32_mkdir(fs, fat32_root(fs), "BOOT"), grub = fat32_mkdir(fs, boot, "GRUB");
    CHECK(fat32_add_file(fs, boot, "KERNEL.BIN", kernel, sizeof(kernel)) &&
          fat32_add_file(fs, grub, "GRUB.CFG", cfg, (uint32_t)strlen(cfg)) && fat32_finish(fs), "volume made");
    free(cfg);
    writes = 0;
    memset(touched, 0, sizeof(touched));
}

static size_t changed(const uint8_t* before, size_t* first, size_t* last) {
    size_t n = 0;
    for (size_t i = 0; i < SECTORS * 512u; i++)
        if (!touched[i / 512u]) i += 511u;      // nobody else writes to the disk
        else if (before[i] != disk[i]) { if (!n) *first = i; *last = i; n++; }
    return n;
}

int main(void) {
    disk = malloc(SECTORS * 512u);
    uint8_t* before = malloc(SECTORS * 512u);
    char lines[160];
    const size_t n = bootcfg_lines(lines, sizeof(lines), 0, 0, 1920, 1080);
    CHECK(n && strstr(lines, "set gfxmode=auto ") && strstr(lines, "set moslogo=l169 "), "automatic lines");
    char small[60];
    CHECK(!bootcfg_lines(small, sizeof(small), 0, 0, 0, 0), "a short buffer is refused");

    // Every place the lines can have relative to a sector's end.
    for (uint32_t pad = 0; pad < 1100u; pad += pad < 380u ? 97u : 13u) {
        make_volume(pad, lines);
        memcpy(before, disk, SECTORS * 512u);
        uint32_t w = 1, h = 1;
        CHECK(bootcfg_read(&dev, &w, &h) && w == 0 && h == 0 && !writes, "automatic is read");
        CHECK(bootcfg_write(&dev, 1280, 1024, 1920, 1080), "a mode is written");
        CHECK(bootcfg_read(&dev, &w, &h) && w == 1280 && h == 1024, "and read again");
        size_t first = 0, last = 0, c = changed(before, &first, &last);
        CHECK(c && last - first < n && c <= 24u, "only the mode and logo characters differ");
        const int used = writes;
        CHECK(bootcfg_write(&dev, 1280, 1024, 1920, 1080) && writes == used, "the same mode writes nothing");
        CHECK(bootcfg_write(&dev, 0, 0, 1920, 1080) && !changed(before, &first, &last), "back to automatic is byte for byte");
    }

    // A failed write, and one that stores something else, leave the old text.
    for (int kind = 0; kind < 2; kind++)
        for (int at = 1; at <= 2; at++) {
            make_volume(440, lines);        // the lines are in two sectors
            memcpy(before, disk, SECTORS * 512u);
            if (kind) corrupt_write_at = at; else fail_write_at = at;
            size_t first, last;
            CHECK(!bootcfg_write(&dev, 3840, 2160, 1920, 1080), "a bad write is reported");
            CHECK(!changed(before, &first, &last), "and undone");
        }

    // Text that is not ours.
    static const char* const foreign[] = {
        "", "set gfxmode=auto\n",
        BOOTCFG_MARK "set gfxmode=auto\nset moslogo=l169\n",                            // edited: other widths
        BOOTCFG_MARK "set gfxmode=auto            \nset moslogo=$(x)    \n",
        BOOTCFG_MARK "set gfxmode=au to           \nset moslogo=l169    \n",
        BOOTCFG_MARK "set timeout=auto            \nset moslogo=l169    \n",
    };
    for (size_t i = 0; i < sizeof(foreign) / sizeof(foreign[0]); i++) {
        make_volume(0, foreign[i]);
        CHECK(!bootcfg_read(&dev, NULL, NULL) && !bootcfg_write(&dev, 1280, 720, 0, 0) && !writes, "other text is left alone");
    }

    // Damaged volumes: every byte of the first sector, and random damage to the FATs and directories.
    make_volume(440, lines);
    memcpy(before, disk, SECTORS * 512u);
    srand(1);
    int refused = 0;
    for (int i = 0; i < 6000; i++) {
        const size_t at = i < 512 ? (size_t)i : i < 1500 ? 512u + (size_t)rand() % (2u * 1024 * 1024)
                                                         : (size_t)(rand() % 64) + 32u * 512u;
        const uint8_t was = disk[at];
        disk[at] = (uint8_t)rand();
        writes = 0;
        // Whatever it finds, it writes only sectors that hold the lines.
        if (bootcfg_write(&dev, 1600, 900, 1920, 1080)) {
            disk[at] = was;
            size_t first = 0, last = 0;
            CHECK(changed(before, &first, &last) <= 24u && last - first < n, "a damaged volume: only the lines change");
            bootcfg_write(&dev, 0, 0, 1920, 1080);
        } else {
            refused++;
            CHECK(!writes, "a damaged volume: nothing written");
            disk[at] = was;
        }
        if (failures > 5) break;
    }
    CHECK(refused > 20, "damage is noticed");
    memset(disk, 0, 512);
    CHECK(!bootcfg_write(&dev, 1280, 720, 0, 0), "no FAT, no write");

    if (failures) { printf("%d bootcfg checks failed\n", failures); return 1; }
    printf("bootcfg: all checks passed (%d damaged volumes refused)\n", refused);
    return 0;
}
