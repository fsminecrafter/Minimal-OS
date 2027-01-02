// A drive that tools/mkdisk made, used by a Linux program: a folder with as many files as
// a game's map has, a large file, and changes. tools/debug/ci_linux.py makes the drive
// (1:/, which Linux programs see as /mnt/1) and runs this.
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL drvtest:%d %s\n", __LINE__, #x); failed++; } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const int files = argc > 1 ? atoi(argv[1]) : 12000, mb = argc > 2 ? atoi(argv[2]) : 64;
    char at_top[64] = "";
    CHECK(chdir("/mnt/1") == 0 && getcwd(at_top, sizeof(at_top)) && !strcmp(at_top, "/mnt/1"));     // no "/" at the end
    CHECK(chdir("/mnt/1/media/maps/Some Town, KY") == 0);

    double t = now();
    int seen = 0;
    DIR* d = opendir(".");
    CHECK(d != NULL);
    for (struct dirent* e; d && (e = readdir(d)) != NULL; ) seen += strncmp(e->d_name, "lot_", 4) == 0;
    if (d) closedir(d);
    CHECK(seen == files);
    printf("drvtest: a list of %d files: %.0f ms\n", seen, (now() - t) * 1e3);

    t = now();
    int good = 0;
    for (int i = 0; i < 2000; i++) {
        char name[40], text[16] = "", want[16];
        int n = (int)((unsigned)i * 7919u % (unsigned)files);
        snprintf(name, sizeof(name), "lot_%d.bin", n);
        snprintf(want, sizeof(want), "%d", n);
        struct stat st;
        int fd = open(name, O_RDONLY);
        if (fd < 0) continue;
        good += fstat(fd, &st) == 0 && st.st_size == (off_t)strlen(want) && read(fd, text, 15) == st.st_size && !strcmp(text, want);
        close(fd);
    }
    CHECK(good == 2000);
    CHECK(access("lot_none.bin", F_OK) != 0);
    printf("drvtest: 2000 files opened and read: %.0f ms\n", (now() - t) * 1e3);

    // Every 8 bytes of it hold their own number.
    t = now();
    int fd = open("/mnt/1/large.bin", O_RDONLY);
    static uint64_t part[1 << 17];
    uint64_t at = 0;
    int wrong = 0;
    for (ssize_t n; fd >= 0 && (n = read(fd, part, sizeof(part))) > 0; )
        for (ssize_t i = 0; i < n / 8; i++) wrong += part[i] != at++;
    CHECK(fd >= 0 && at == (uint64_t)mb << 17 && !wrong);
    printf("drvtest: %d MB read: %.0f ms\n", mb, (now() - t) * 1e3);
    size_t size = (size_t)mb << 20;
    uint64_t* map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(map != MAP_FAILED);
    if (map != MAP_FAILED) {
        for (size_t i = 0; i < size / 8; i += 99991) wrong += map[i] != i;
        CHECK(!wrong && munmap(map, size) == 0);
    }
    close(fd);

    CHECK(mkdir("/mnt/1/saved", 0755) == 0);
    FILE* f = fopen("/mnt/1/saved/new", "w");
    CHECK(f && fputs("saved", f) >= 0 && fclose(f) == 0);
    CHECK(rename("/mnt/1/saved/new", "/mnt/1/saved/game") == 0);
    char text[8] = "";
    CHECK((f = fopen("/mnt/1/saved/game", "r")) != NULL && fgets(text, 8, f) && !strcmp(text, "saved"));
    if (f) fclose(f);
    // /mnt has the drives. Java asks about every folder on the way to itself.
    char* real = realpath("/mnt/1/media/..", NULL);
    CHECK(real && !strcmp(real, "/mnt/1"));
    free(real);
    seen = 0;
    d = opendir("/mnt");
    for (struct dirent* e; d && (e = readdir(d)) != NULL; ) seen += !strcmp(e->d_name, "1") || !strcmp(e->d_name, "0");
    if (d) closedir(d);
    CHECK(seen == 2);

    // Names as long as on Linux.
    char longest[300] = "/mnt/1/saved/", text2[8] = "";
    memset(longest + 13, 'n', 255);
    CHECK((f = fopen(longest, "w")) != NULL && fputs("long", f) >= 0 && fclose(f) == 0);
    CHECK((f = fopen(longest, "r")) != NULL && fgets(text2, 8, f) && !strcmp(text2, "long"));
    if (f) fclose(f);
    seen = 0;
    d = opendir("/mnt/1/saved");
    for (struct dirent* e; d && (e = readdir(d)) != NULL; ) seen += !strcmp(e->d_name, longest + 13);
    if (d) closedir(d);
    CHECK(seen == 1);
    longest[13 + 255] = 'n';
    CHECK(fopen(longest, "w") == NULL);
    printf(failed ? "DRVTEST FAIL\n" : "DRVTEST PASS\n");
    return failed;
}
