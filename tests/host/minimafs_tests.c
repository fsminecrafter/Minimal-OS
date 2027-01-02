// MinimaFS on a disk in memory: folders of any size, files that grow and
// shrink, a full or failing disk, and several threads at once.
//
//   minimafs_tests [seed]
//   minimafs_tests IMAGE FOLDER     is the folder in the image that tools/mkdisk made of it?
#include "x86_64/minimafs.h"
#include "x86_64/blockdev.h"
#include "time.h"
#include <assert.h>
#include <dirent.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define DISK_BLOCKS 8192u               // 32 MB
static uint8_t g_disk[DISK_BLOCKS * 4096u];
static uint64_t g_reads, g_writes;
static int64_t g_writes_left = -1;      // then the disk fails; -1 = never

static int g_failed;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_failed++; } } while (0)

// ---- what the kernel has ----
void* alloc(size_t n) { return calloc(1, n); }
void* alloc_unzeroed(size_t n) { void* p = malloc(n); if (p) memset(p, 0xA5, n); return p; }
void free_mem(void* p) { free(p); }
void* alloc_pages_zeroed(size_t n) {     // asked for once per drive and start
    static _Alignas(4096) uint8_t pages[16 * 4096];
    CHECK(n <= 16);
    return memset(pages, 0, sizeof(pages));
}
size_t pmm_total_pages(void) { return 16384; }        // room for 32 chunks in the read cache
void free_pages(void* p, size_t n) { (void)p; (void)n; }
bool blockdev_read(blockdev_t* d, uint64_t lba, uint32_t n, void* out) {
    (void)d; g_reads++;
    if ((lba + n) * 512 > sizeof(g_disk)) return false;
    memcpy(out, g_disk + lba * 512, (size_t)n * 512);
    return true;
}
bool blockdev_write(blockdev_t* d, uint64_t lba, uint32_t n, const void* in) {
    (void)d; g_writes++;
    if ((lba + n) * 512 > sizeof(g_disk)) return false;
    if (g_writes_left == 0) return false;
    if (g_writes_left > 0) g_writes_left--;
    memcpy(g_disk + lba * 512, in, (size_t)n * 512);
    return true;
}
uint64_t blockdev_size_bytes(const blockdev_t* d) { (void)d; return sizeof(g_disk); }
volatile uint32_t g_tlb_pending;
void tlb_service(void) {}
uint64_t trace_cli(const char* a, const char* b, int c) { (void)a; (void)b; (void)c; return 0; }
void trace_irq_restore(uint64_t f, const char* a, const char* b, int c) { (void)f; (void)a; (void)b; (void)c; }
void serial_write_str(const char* s) { if (getenv("V")) fputs(s, stdout); }
void serial_write_dec(uint64_t v) { if (getenv("V")) printf("%lu", (unsigned long)v); }
void serial_write_hex(uint64_t v) { if (getenv("V")) printf("%lx", (unsigned long)v); }
void hex_to_str(uint64_t v, char* out) { sprintf(out, "%lx", (unsigned long)v); }
datetime_t time_get_datetime(void) { datetime_t d; memset(&d, 0, sizeof(d)); d.day = 30; d.month = 12; d.year = 2026; return d; }
const char* time_get_month_name_short(uint8_t m) { (void)m; return "Dec"; }
uint64_t time_get_uptime_ms(void) { return 0; }

// ---- helpers ----
static blockdev_t g_dev = { .used = true, .sector_size = 512, .sectors = sizeof(g_disk) / 512, .mounted_drive = -1 };

static void fresh(void) {
    memset(g_disk, 0, sizeof(g_disk));
    g_dev.mounted_drive = -1;
    minimafs_init();
    CHECK(minimafs_format(&g_dev, sizeof(g_disk), 1, "test"));
    CHECK(minimafs_mount(&g_dev, 1) == 1);
}

// What a restart does: only the disk stays.
static void restart(void) {
    g_dev.mounted_drive = -1;
    minimafs_init();
    CHECK(minimafs_mount(&g_dev, 1) == 1);
}

static uint32_t used_blocks(void) {
    static minimafs_storage_desc_t sd;
    minimafs_refresh_storage_desc(get_drive(1));
    CHECK(minimafs_get_storage_desc(1, &sd));
    return sd.used_blocks;
}

// Every block is accounted for: the number in use is the same when it is
// counted anew from the folders.
static void check_blocks(void) {
    uint32_t before = used_blocks();
    restart();
    uint32_t after = used_blocks();
    if (before != after) printf("  in use: %u, counted anew: %u\n", before, after);
    CHECK(before == after);
}

static uint8_t pattern(uint32_t seed, uint32_t i) { return (uint8_t)((seed * 31u + i) ^ (i >> 8)); }

static bool put(const char* path, uint32_t size, uint32_t seed) {
    minimafs_file_handle_t* h = minimafs_open(path, false);
    if (!h) return false;
    minimafs_truncate(h, 0);
    uint8_t piece[997];
    bool ok = true;
    for (uint32_t at = 0; at < size && ok; ) {
        uint32_t n = size - at < sizeof(piece) ? size - at : sizeof(piece);
        for (uint32_t i = 0; i < n; i++) piece[i] = pattern(seed, at + i);
        ok = minimafs_write(h, piece, n) == n;
        at += n;
    }
    return minimafs_close(h) && ok;
}

static bool same(const char* path, uint32_t size, uint32_t seed) {
    minimafs_file_handle_t* h = minimafs_open(path, true);
    if (!h) return false;
    bool ok = minimafs_size(h) == size;
    uint8_t* all = malloc(size + 1u);
    uint32_t got = 0, step = 1;
    while (ok && got < size) {                  // pieces of many sizes
        uint32_t n = minimafs_read(h, all + got, step);
        if (!n) break;
        got += n;
        step = step * 5 + 3;
        if (step > 300000) step = 7;
    }
    ok = ok && got == size && minimafs_read(h, all, 10) == 0;
    for (uint32_t i = 0; i < size && ok; i++) ok = all[i] == pattern(seed, i);
    for (int k = 0; k < 20 && size && ok; k++) { // and here and there
        uint32_t at = (uint32_t)rand() % size;
        uint8_t b[5000];
        minimafs_seek(h, at);
        uint32_t n = minimafs_read(h, b, 1 + (uint32_t)rand() % sizeof(b));
        for (uint32_t i = 0; i < n && ok; i++) ok = b[i] == pattern(seed, at + i);
    }
    free(all);
    minimafs_close(h);
    return ok;
}

static minimafs_dir_entry_t g_list[MINIMAFS_MAX_ROOT_ENTRIES + 8];

// ---- the tests ----
#define MANY 1024u
static void big_folder(void) {
    char p[200];
    fresh();
    uint32_t empty = used_blocks();
    CHECK(minimafs_mkdir("1:/include"));
    for (uint32_t i = 0; i < MANY; i++) {
        sprintf(p, "1:/include/%u_a_header_with_quite_a_long_name.h", i);
        CHECK(minimafs_create_file(p, "text", "txt"));
    }
    CHECK(minimafs_list_dir("1:/include", g_list, 5000) == MANY);
    check_blocks();
    CHECK(minimafs_list_dir("1:/include", g_list, 5000) == MANY);
    CHECK(!strcmp(g_list[1023].name, "1023_a_header_with_quite_a_long_name.h"));
    CHECK(!strcmp(g_list[7].name, "7_a_header_with_quite_a_long_name.h"));
    CHECK(put("1:/include/1000_a_header_with_quite_a_long_name.h", 10000, 5));
    CHECK(same("1:/include/1000_a_header_with_quite_a_long_name.h", 10000, 5));
    CHECK(!minimafs_exists("1:/include/1000_a_header"));
    CHECK(!minimafs_exists("1:/include/1000_a_header_with_quite_a_long_name.hh"));
    CHECK(!minimafs_rmdir("1:/include"));

    // Looking for names again and again does not go to the disk.
    g_reads = 0;
    for (int i = 0; i < 100; i++) CHECK(!minimafs_exists("1:/include/stdio.h"));
    CHECK(g_reads == 0);

    for (uint32_t i = 0; i < MANY; i++) {
        uint32_t k = (i * 7u) % MANY;
        sprintf(p, "1:/include/%u_a_header_with_quite_a_long_name.h", k);
        CHECK(minimafs_delete_file(p));
        CHECK(!minimafs_delete_file(p));
        if (i == 500) { check_blocks(); CHECK(minimafs_list_dir("1:/include", g_list, 5000) == 523); }
    }
    CHECK(minimafs_rmdir("1:/include"));
    CHECK(!minimafs_exists("1:/include"));
    CHECK(used_blocks() == empty);
}

// A folder with as many files as there can be: found fast, listed, and changed.
static void full_folder(void) {
    char p[200];
    fresh();
    CHECK(minimafs_mkdir("1:/all") && put("1:/all/first", 5000, 1));
    minimafs_folder_desc_t* d = minimafs_folder_desc_new();
    CHECK(minimafs_read_folder_desc(get_drive(1), "/all", d) && d->entry_count == 1);
    minimafs_dir_entry_t* big = calloc(MINIMAFS_MAX_ROOT_ENTRIES, sizeof(*big));
    big[0] = d->entries[0];
    for (uint32_t i = 1; i < MINIMAFS_MAX_ROOT_ENTRIES - 1; i++) { big[i] = big[0]; sprintf(big[i].name, "chunkdata_%u_%u.bin", i / 100, i % 100); }
    free_mem(d->entries);
    d->entries = big;
    d->entry_room = MINIMAFS_MAX_ROOT_ENTRIES;
    d->entry_count = MINIMAFS_MAX_ROOT_ENTRIES - 1;
    CHECK(minimafs_write_folder_desc(get_drive(1), d));
    minimafs_folder_desc_free(d);

    for (int again = 0; again < 2; again++) {
        g_reads = 0;
        for (uint32_t i = 1; i < MINIMAFS_MAX_ROOT_ENTRIES - 1; i++) {
            sprintf(p, "1:/all/chunkdata_%u_%u.bin", i / 100, i % 100);
            CHECK(minimafs_exists(p));
        }
        CHECK(g_reads < 1000);
        for (int i = 0; i < 30000; i++) { sprintf(p, "1:/all/nothing%d", i); CHECK(!minimafs_exists(p)); }
        CHECK(g_reads < 1000);
        restart();
    }
    CHECK(put("1:/all/last", 7000, 2) && same("1:/all/last", 7000, 2));
    CHECK(!minimafs_create_file("1:/all/one_too_many", "text", "txt") && !minimafs_mkdir("1:/all/one_too_many"));
    CHECK(put("1:/outside", 1, 1) && !minimafs_rename("1:/outside", "1:/all/outside") && same("1:/outside", 1, 1));
    CHECK(!minimafs_exists("1:/all/one_too_many"));
    uint32_t n;
    minimafs_dir_entry_t* list = minimafs_list_dir_all("1:/all", &n);
    CHECK(list && n == MINIMAFS_MAX_ROOT_ENTRIES && !strcmp(list[n - 1].name, "last") && !strcmp(list[12345].name, "chunkdata_123_45.bin"));
    free_mem(list);
    CHECK(minimafs_list_dir("1:/all", g_list, 10) == 10);
    list = minimafs_list_dir_all("1:/nothing", &n);
    CHECK(list && n == 0);
    free_mem(list);
    // The index follows a change.
    CHECK(minimafs_rename("1:/all/last", "1:/all/renamed") && !minimafs_exists("1:/all/last") && same("1:/all/renamed", 7000, 2));
    CHECK(minimafs_rename("1:/all/renamed", "1:/renamed") && !minimafs_exists("1:/all/renamed") && same("1:/renamed", 7000, 2));
    CHECK(same("1:/all/first", 5000, 1));
}

// A program that looks at every file of a folder: most answers come with the last ones,
// and what is written meanwhile is seen.
static void looking_around(void) {
    char p[64];
    minimafs_stat_t st;
    fresh();
    for (uint32_t i = 0; i < 1500; i++) { sprintf(p, "1:/f%u", i); CHECK(put(p, i % 7000, i)); }
    restart();
    for (int again = 0; again < 2; again++) {
        g_reads = 0;
        for (uint32_t i = 0; i < 1500; i++) {
            sprintf(p, "1:/f%u", i);
            CHECK(minimafs_stat(p, &st) && st.size == i % 7000);
        }
        CHECK(g_reads < 400);
    }
    for (uint32_t i = 0; i < 1500; i++) {
        uint32_t k = (uint32_t)rand() % 1500, size = (uint32_t)rand() % 20000;
        sprintf(p, "1:/f%u", k);
        CHECK(put(p, size, i) && minimafs_stat(p, &st) && st.size == size && same(p, size, i));
        if (i % 100 == 0) { restart(); CHECK(same(p, size, i)); }
    }
    check_blocks();
}

static void names(void) {
    fresh();
    CHECK(put("1:/a, b,DIR,x.txt", 10, 1));
    CHECK(put("1:/a", 20, 2));
    CHECK(same("1:/a, b,DIR,x.txt", 10, 1) && same("1:/a", 20, 2));
    CHECK(minimafs_exists("1:/a, b,DIR,x.txt") && !minimafs_exists("1:/a, b"));
    CHECK(minimafs_rename("1:/a", "1:/c,d"));
    restart();
    CHECK(same("1:/c,d", 20, 2) && same("1:/a, b,DIR,x.txt", 10, 1));
    char longest[300] = "1:/", too_long[400] = "1:/";
    memset(longest + 3, 'n', 255);
    memset(too_long + 3, 'n', 256);
    CHECK(put(longest, 5, 3) && same(longest, 5, 3));
    CHECK(!put(too_long, 5, 3) && !minimafs_mkdir(too_long) && !minimafs_exists(too_long));
    CHECK(minimafs_rename(longest, "1:/short") && minimafs_rename("1:/short", longest));
    restart();
    CHECK(same(longest, 5, 3));
    memset(too_long + 3, 'n', 390);
    CHECK(!put(too_long, 5, 3) && !minimafs_mkdir(too_long) && !minimafs_exists(too_long));
    CHECK(minimafs_mkdir("1:/dir/") && minimafs_is_dir("1:/dir") && minimafs_is_dir("1:/dir/"));
    CHECK(minimafs_mkdir("1:/dir") && minimafs_mkdir("1:/"));
    CHECK(!minimafs_create_file("1:/dir", "text", "txt"));
    CHECK(!minimafs_open("1:/dir", false));
    CHECK(!minimafs_mkdir("1:/none/sub") && !put("1:/none/file", 1, 1));
    CHECK(put("1:/dir//x", 5, 9) && same("1:/dir/x", 5, 9));
    CHECK(!minimafs_exists("1:/c,d/x") && !put("1:/c,d/x", 1, 1));
}

static void contents(void) {
    static const uint32_t sizes[] = { 0, 1, 511, 512, 513, 3000, 4096, 16384, 16385, 65536, 200000, 3000000 };
    char p[64];
    fresh();
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
        sprintf(p, "1:/f%u", i);
        CHECK(put(p, sizes[i], i));
    }
    check_blocks();
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
        sprintf(p, "1:/f%u", i);
        CHECK(same(p, sizes[i], i));
        minimafs_stat_t st;
        CHECK(minimafs_stat(p, &st) && st.size == sizes[i] && !st.is_dir);
        uint32_t other = sizes[(i * 5 + 3) % 12];
        CHECK(put(p, other, i + 50) && same(p, other, i + 50));
    }
    check_blocks();

    // Writing in the middle, shortening, and a hole that reads as zeros.
    CHECK(put("1:/m", 50000, 1));
    minimafs_file_handle_t* h = minimafs_open("1:/m", false);
    CHECK(minimafs_truncate(h, 1000) && minimafs_size(h) == 1000);
    CHECK(minimafs_truncate(h, 5000) && minimafs_seek(h, 4999) && minimafs_write(h, "xy", 2) == 2);
    CHECK(minimafs_close(h));
    h = minimafs_open("1:/m", true);
    static uint8_t b[6000];
    CHECK(!minimafs_truncate(h, 0));
    CHECK(minimafs_read(h, b, 6000) == 5001 && b[999] == pattern(1, 999) && !b[1000] && !b[4998] && b[4999] == 'x' && b[5000] == 'y');
    minimafs_close(h);

    CHECK(!minimafs_append_file("1:/log", "x", 1));
    CHECK(minimafs_create_file("1:/log", "text", "txt"));
    for (int i = 0; i < 300; i++) CHECK(minimafs_append_file("1:/log", "a line of the log\n", 18));
    h = minimafs_open("1:/log", true);
    CHECK(minimafs_size(h) == 5400);
    char line[64]; int lines = 0;
    while (minimafs_read_line(h, line, sizeof(line))) { CHECK(!strcmp(line, "a line of the log")); lines++; }
    CHECK(lines == 300);
    minimafs_close(h);

    CHECK(minimafs_write_file_segments("1:/seg", "one", 3, "two", 3, "text", "txt"));
    CHECK(minimafs_write_file_segments("1:/seg", "three", 5, NULL, 0, "text", "txt"));
    static minimafs_file_metadata_t md;
    CHECK(minimafs_get_metadata("1:/seg", &md) && md.data_length == 5 && !strcmp(md.filetype, "text"));
    md.hidden = true; strcpy(md.fileformat, "zzz");
    CHECK(minimafs_set_metadata("1:/seg", &md) && minimafs_exists("1:/seg"));
    CHECK(minimafs_get_metadata("1:/seg", &md) && md.data_length == 5 && md.hidden && !strcmp(md.fileformat, "zzz"));
    check_blocks();
}

static void deleted_while_open(void) {
    fresh();
    CHECK(put("1:/t", 9000, 1));
    minimafs_file_handle_t* h = minimafs_open("1:/t", false);
    CHECK(minimafs_delete_file("1:/t"));
    CHECK(put("1:/other", 9000, 2));            // may get the blocks /t had
    CHECK(minimafs_write(h, "zzzz", 4) == 4);
    CHECK(!minimafs_close(h));                  // there is no such file any more
    CHECK(!minimafs_exists("1:/t") && same("1:/other", 9000, 2));
    check_blocks();
    CHECK(minimafs_mkdir("1:/d") && put("1:/d/a", 100, 1) && put("1:/d/b", 200, 2));
    CHECK(minimafs_rename("1:/d/a", "1:/d/b") && same("1:/d/b", 100, 1) && !minimafs_exists("1:/d/a"));
    CHECK(minimafs_rename("1:/d/b", "1:/e") && same("1:/e", 100, 1));
    CHECK(minimafs_rename("1:/d", "1:/dd") && minimafs_rmdir("1:/dd"));
    check_blocks();
}

// The disk stops taking writes at every possible moment: after a restart the
// file is the old or the new one, and the others are untouched.
static void failing_disk(void) {
    for (int after = 0; after < 40; after++) {
        fresh();
        char p[64];
        for (int i = 0; i < 90; i++) { sprintf(p, "1:/file_number_%d_with_a_name", i); CHECK(put(p, 100, (uint32_t)i)); }
        CHECK(put("1:/f", 200000, 1));
        g_writes_left = after;
        bool ok = put("1:/f", 100000, 2);
        minimafs_delete_file("1:/file_number_3_with_a_name");
        put("1:/new_file_at_the_end", 10, 3);
        minimafs_mkdir("1:/new_folder");
        g_writes_left = -1;
        restart();
        CHECK(same("1:/f", 100000, 2) || (!ok && same("1:/f", 200000, 1)));
        for (int i = 0; i < 90; i++) {
            sprintf(p, "1:/file_number_%d_with_a_name", i);
            if (i != 3) CHECK(same(p, 100, (uint32_t)i));
        }
    }
}

static void full_disk(void) {
    fresh();
    CHECK(put("1:/keep", 1000000, 1));
    int n = 0;
    char p[64];
    for (;; n++) { sprintf(p, "1:/%d", n); if (!put(p, 3000000, (uint32_t)n)) break; }
    CHECK(n == 9 || n == 10);
    // `put` made the file but could not fill it.
    CHECK(same(p, 0, 0));
    CHECK(same("1:/keep", 1000000, 1));
    CHECK(put("1:/0", 2900000, 7) && same("1:/0", 2900000, 7));     // in place
    for (int i = 1; i < n; i++) { sprintf(p, "1:/%d", i); CHECK(same(p, 3000000, (uint32_t)i)); }
    check_blocks();
}

static void* worker(void* arg) {
    int id = (int)(intptr_t)arg;
    char p[64], q[64];
    for (int round = 0; round < 60; round++) {
        sprintf(p, "1:/shared/%d_%d", id, round);
        sprintf(q, "1:/shared/%d_%d_moved", id, round);
        CHECK(put(p, (uint32_t)(id * 700 + round * 300), (uint32_t)(id + round)));
        CHECK(same(p, (uint32_t)(id * 700 + round * 300), (uint32_t)(id + round)));
        if (round % 3 == 0) CHECK(minimafs_delete_file(p));
        if (round % 3 == 1) CHECK(minimafs_rename(p, q));
    }
    return NULL;
}

static void threads(void) {
    fresh();
    CHECK(minimafs_mkdir("1:/shared"));
    pthread_t t[8];
    for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, worker, (void*)(intptr_t)i);
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
    CHECK(minimafs_list_dir("1:/shared", g_list, 5000) == 8 * 40);
    check_blocks();
    for (int id = 0; id < 8; id++)
        for (int r = 0; r < 60; r++) {
            char p[64];
            sprintf(p, "1:/shared/%d_%d%s", id, r, r % 3 == 1 ? "_moved" : "");
            CHECK(minimafs_exists(p) == (r % 3 != 0));
            if (r % 3) CHECK(same(p, (uint32_t)(id * 700 + r * 300), (uint32_t)(id + r)));
        }
}

// A disk written before folders could be longer than a block.
static void old_disk(void) {
    fresh();
    static minimafs_storage_desc_t sd;
    minimafs_get_storage_desc(1, &sd);
    char* root = (char*)g_disk + sd.root_block * 4096u;
    memset(root, 0, 4096);
    strcpy(root, "FOLDER:/\nENTRIES:2\nENTRY:etc,DIR,BLOCK:100,COUNT:1,HIDDEN:0\nENTRY:a.txt,FILE,BLOCK:101,COUNT:1,HIDDEN:1\n@END\n");
    strcpy((char*)g_disk + 100 * 4096, "FOLDER:/etc\nENTRIES:0\n@END\n");
    strcpy((char*)g_disk + 101 * 4096, "@HEADER@\n@FILETYPE:text@\n@FILEFORMAT:txt@\n@FILELEN:0@\n@DATALEN:5@\n@FILENAME:'a.txt'@\n@DATA@\nhello@END\n");
    restart();
    CHECK(minimafs_is_dir("1:/etc") && !minimafs_is_dir("1:/a.txt") && used_blocks() == 4);
    minimafs_file_handle_t* h = minimafs_open("1:/a.txt", true);
    char b[10] = {0};
    CHECK(h && minimafs_read(h, b, 10) == 5 && !strcmp(b, "hello"));
    minimafs_close(h);
    CHECK(put("1:/etc/x", 100, 4) && same("1:/etc/x", 100, 4));
    // A damaged chain ends instead of going round in circles.
    strcpy(root, "FOLDER:/\nENTRIES:1\nNEXT:100\nENTRY:q,FILE,BLOCK:101,COUNT:1,HIDDEN:0\n@END\n");
    strcpy((char*)g_disk + 100 * 4096, "FOLDER:/\nPART:1\nNEXT:100\nENTRY:r,FILE,BLOCK:101,COUNT:1,HIDDEN:0\n@END\n");
    restart();
    CHECK(minimafs_list_dir("1:/", g_list, 10) == 2 && minimafs_exists("1:/r") && !minimafs_exists("1:/s"));
}

// ---- an image of tools/mkdisk ----
static void same_folder(const char* source, const char* path, unsigned* files) {
    uint32_t n, seen = 0;
    minimafs_dir_entry_t* list = minimafs_list_dir_all(path, &n);
    DIR* d = opendir(source);
    CHECK(list && d && minimafs_is_dir(path));
    for (struct dirent* e; d && (e = readdir(d)) != NULL; ) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char from[2000], to[2000];
        struct stat st;
        snprintf(from, sizeof(from), "%s/%s", source, e->d_name);
        snprintf(to, sizeof(to), "%s/%s", path, e->d_name);
        seen++;
        CHECK(stat(from, &st) == 0);
        if (S_ISDIR(st.st_mode)) { same_folder(from, to, files); continue; }
        uint8_t* a = malloc((size_t)st.st_size + 1), *b = malloc((size_t)st.st_size + 1);
        FILE* f = fopen(from, "rb");
        CHECK(f && fread(a, 1, (size_t)st.st_size, f) == (size_t)st.st_size);
        if (f) fclose(f);
        minimafs_file_handle_t* h = minimafs_open(to, true);
        minimafs_stat_t ms;
        CHECK(h && minimafs_size(h) == st.st_size && minimafs_read(h, b, (uint32_t)st.st_size) == st.st_size && !memcmp(a, b, (size_t)st.st_size));
        CHECK(minimafs_stat(to, &ms) && ms.size == (uint64_t)st.st_size && ms.last_changed[0]);
        if (h) minimafs_close(h);
        free(a); free(b);
        ++*files;
    }
    if (d) closedir(d);
    CHECK(seen == n);
    free_mem(list);
}
static int image(const char* file, const char* folder) {
    FILE* f = fopen(file, "rb");
    size_t n = f ? fread(g_disk, 1, sizeof(g_disk), f) : 0;
    if (f) fclose(f);
    g_dev.sectors = n / 512;
    unsigned files = 0;
    static minimafs_storage_desc_t sd;
    sscanf(strstr((char*)g_disk, "@USED_BLOCKS:"), "@USED_BLOCKS:%u@", &sd.used_blocks);
    uint32_t used = sd.used_blocks;
    restart();
    CHECK(used_blocks() == used);
    same_folder(folder, "1:", &files);
    CHECK(put("1:/added", 9000, 1) && same("1:/added", 9000, 1));
    check_blocks();
    return (int)files;
}

int main(int argc, char** argv) {
    if (argc == 3) {
        int files = image(argv[1], argv[2]);
        printf("minimafs_tests: %d files in the image, %d checks failed\n", files, g_failed);
        return g_failed || !files;
    }
    srand(argc > 1 ? (unsigned)atoi(argv[1]) : 1);
    big_folder();
    full_folder();
    looking_around();
    names();
    contents();
    deleted_while_open();
    failing_disk();
    full_disk();
    threads();
    old_disk();
    if (g_failed) { printf("minimafs_tests: %d checks failed\n", g_failed); return 1; }
    printf("minimafs_tests: all passed\n");
    return 0;
}
