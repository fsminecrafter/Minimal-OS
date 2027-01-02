#include "x86_64/minimafs.h"
#include "serial.h"
#include "string.h"
#include "x86_64/allocator.h"
#include "x86_64/pmm.h"
#include "time.h"
#include "x86_64/ahci.h"
#include "x86_64/exec_trace.h"
#include "x86_64/safeints.h"
#include "x86_64/blockdev.h"
#include "x86_64/tlb.h"

/* A drive's device_handle is the blockdev_t (whole disk or partition) it
 * lives on. */
typedef blockdev_t minimafs_disk_device_t;

/* ================================================================
 * HEAP-ALLOCATION HELPERS
 * These exist solely to keep the large structs off the stack.
 * ================================================================ */

/* ----------------------------------------------------------------
 * FOLDER_DESC SCRATCH POOL
 *
 * minimafs_folder_desc_t is ~80KB, and nearly
 * every directory/file op (mkdir, rmdir, delete, close-after-write,
 * set_metadata, write_file_segments, append_file, scan_directory...)
 * allocates one, uses it briefly, and frees it again. Doing that
 * through the general heap interleaves a constant stream of same-
 * sized alloc/free pairs with all of MinimaFS's other,
 * differently-sized traffic (4096-byte block buffers, 1KB path
 * strings, etc). That fragments the heap into holes that are
 * individually smaller than that, so a later folder_desc_t
 * request can fail with "ALLOC FAILED" even while total_free is
 * still hundreds of MB - the allocator is a first-fit walk of the
 * free list, so it needs one *contiguous* free block big enough,
 * not just enough free bytes somewhere in aggregate.
 *
 * Handing these out from a small static pool instead keeps this one
 * large, extremely common size class off the general heap entirely
 * in the common case, so it can no longer fragment (or be blocked
 * by fragmentation of) everything else. minimafs_scan_directory()
 * recurses (one folder_desc_t live per directory-nesting level), so
 * more than one slot can be in use at once; if every slot is taken
 * (deep nesting, or several of these paths nested some other way),
 * minimafs_folder_desc_new() falls back to the general heap rather than
 * fail, so correctness never depends on the pool being big enough -
 * only the fragmentation-avoidance benefit does.
 * ---------------------------------------------------------------- */
#define FOLDER_DESC_POOL_SLOTS 6
static minimafs_folder_desc_t folder_desc_pool[FOLDER_DESC_POOL_SLOTS];
static bool                   folder_desc_pool_used[FOLDER_DESC_POOL_SLOTS];
/* MinimaFS's locks keep interrupts off while held, like the kernel's spinlock_acquire(): a holder that was
 * preempted on a CPU where a syscall then waits for the same lock (syscalls run with interrupts off) would
 * never run again, and that CPU would spin for good (the hang watchdog caught mosWM listing a folder while
 * the installer wrote a disk). The disk I/O under them runs with interrupts off anyway (polled). */
static inline void mfs_lock_acquire(volatile int* lock, uint64_t* saved) {
    uint64_t flags;
#ifdef MINIMAFS_HOST_TEST               // tests/host/minimafs_tests.c: an ordinary program
    flags = 0;
#else
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
#endif
    while (__sync_lock_test_and_set(lock, 1)) {
        tlb_poll();                 // a TLB shootdown waits for this CPU too
        __asm__ volatile("pause" ::: "memory");
    }
    *saved = flags;
}

static inline void mfs_lock_release(volatile int* lock, uint64_t* saved) {
    uint64_t flags = *saved;
    __sync_lock_release(lock);
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
}

#define MFS_LOCK(l)   mfs_lock_acquire(&(l), &l##_irq)
#define MFS_UNLOCK(l) mfs_lock_release(&(l), &l##_irq)

static volatile int           folder_desc_pool_lock;
static uint64_t folder_desc_pool_lock_irq;

// The entries beyond entry_count are never looked at, so they stay as they are.
static void folder_desc_clear(minimafs_folder_desc_t* d) {
    d->path[0] = '\0';
    d->block_offset = d->part_count = d->entry_count = 0;
}

minimafs_folder_desc_t* minimafs_folder_desc_new(void) {
    MFS_LOCK(folder_desc_pool_lock);
    for (int i = 0; i < FOLDER_DESC_POOL_SLOTS; i++) {
        if (!folder_desc_pool_used[i]) {
            folder_desc_pool_used[i] = true;
            MFS_UNLOCK(folder_desc_pool_lock);
            folder_desc_clear(&folder_desc_pool[i]);
            return &folder_desc_pool[i];
        }
    }
    MFS_UNLOCK(folder_desc_pool_lock);
    /* Pool exhausted - fall back to the heap. Rare, and no worse than
     * the old always-heap behavior. */
    return (minimafs_folder_desc_t*)alloc(sizeof(minimafs_folder_desc_t));
}

/* Makes room for `need` entries or parts; what is there is kept. */
static bool folder_desc_grow(void** array, uint32_t* room, uint32_t used, uint32_t need, uint32_t first, size_t size) {
    if (need <= *room) return true;
    uint32_t n = *room ? *room : first;
    while (n < need) n *= 2;
    void* grown = alloc_unzeroed(n * size);
    if (!grown) { serial_write_str("MinimaFS: OOM for a folder\n"); return false; }
    if (*array) {
        memcpy(grown, *array, used * size);
        free_mem(*array);
    }
    *array = grown;
    *room = n;
    return true;
}
static bool folder_desc_room(minimafs_folder_desc_t* d, uint32_t entries, uint32_t parts) {
    return folder_desc_grow((void**)&d->entries, &d->entry_room, d->entry_count, entries, 64, sizeof(*d->entries)) &&
           folder_desc_grow((void**)&d->parts, &d->part_room, d->part_count, parts, 8, sizeof(*d->parts));
}
/* One more entry, all zeros, or NULL: the folder is full, or there is no memory. */
static minimafs_dir_entry_t* folder_desc_add(minimafs_folder_desc_t* d) {
    if (d->entry_count >= MINIMAFS_MAX_ROOT_ENTRIES || !folder_desc_room(d, d->entry_count + 1, 0)) return NULL;
    return memset(&d->entries[d->entry_count++], 0, sizeof(*d->entries));
}

#define FOLDER_DESC_KEEP 1024       /* a pool slot keeps its arrays up to this many entries */
static void folder_desc_drop_arrays(minimafs_folder_desc_t* d) {
    if (d->entries) free_mem(d->entries);
    if (d->parts) free_mem(d->parts);
    d->entries = NULL;
    d->parts = NULL;
    d->entry_room = d->part_room = 0;
}

void minimafs_folder_desc_free(minimafs_folder_desc_t* d) {
    if (!d) return;
    if (d->entry_room > FOLDER_DESC_KEEP) folder_desc_drop_arrays(d);
    if (d >= folder_desc_pool && d < folder_desc_pool + FOLDER_DESC_POOL_SLOTS) {
        int i = (int)(d - folder_desc_pool);
        MFS_LOCK(folder_desc_pool_lock);
        folder_desc_pool_used[i] = false;
        MFS_UNLOCK(folder_desc_pool_lock);
        return;
    }
    folder_desc_drop_arrays(d);
    free_mem(d);
}

/* ================================================================
 * GLOBAL STATE
 * ================================================================ */

static minimafs_drive_t g_drives[MINIMAFS_MAX_DRIVES];
static bool             g_initialized = false;
static char                   g_folder_block_buffer[MINIMAFS_BLOCK_SIZE + 1];
static volatile int           g_folder_block_buffer_lock;
static uint64_t g_folder_block_buffer_lock_irq;

#define MINIMAFS_HANDLE_POOL_SIZE 64
static minimafs_file_handle_t g_file_handle_pool[MINIMAFS_HANDLE_POOL_SIZE];
static bool                    g_file_handle_used[MINIMAFS_HANDLE_POOL_SIZE];
static volatile int            g_file_handle_pool_lock;
static uint64_t g_file_handle_pool_lock_irq;

#define MINIMAFS_METADATA_POOL_SIZE 16
static minimafs_file_metadata_t g_file_metadata_pool[MINIMAFS_METADATA_POOL_SIZE];
static bool                      g_file_metadata_used[MINIMAFS_METADATA_POOL_SIZE];
static volatile int              g_file_metadata_pool_lock;
static uint64_t g_file_metadata_pool_lock_irq;

#define MINIMAFS_DMA_BOUNCE_BLOCKS  16
static void* g_dma_bounce[MINIMAFS_MAX_DRIVES];
static bool  g_self_test_done[MINIMAFS_MAX_DRIVES];
static volatile int g_block_io_lock;
static uint64_t g_block_io_lock_irq;

#define MINIMAFS_ENABLE_SELF_TEST  1
#define MINIMAFS_DEBUG_IO          1

/* ================================================================
 * FORWARD DECLARATIONS
 * ================================================================ */

static bool     minimafs_read_blocks(minimafs_drive_t*, uint32_t, uint32_t, void*);
static bool     minimafs_write_blocks(minimafs_drive_t*, uint32_t, uint32_t, const void*);
static bool     minimafs_self_test_drive(minimafs_drive_t*);
static uint32_t block_alloc_run(uint8_t, uint32_t);
static void     block_free_run(uint8_t, uint32_t, uint32_t);
bool            minimafs_read_folder_desc(minimafs_drive_t*, const char*, minimafs_folder_desc_t*);
bool            minimafs_write_folder_desc(minimafs_drive_t*, minimafs_folder_desc_t*);
bool            minimafs_write_storage_desc(minimafs_drive_t*);
bool            minimafs_storage_add_entry(minimafs_drive_t*, minimafs_dir_entry_t*);
static bool     minimafs_read_storage_desc(minimafs_drive_t*, minimafs_storage_desc_t*);
void            minimafs_refresh_storage_desc(minimafs_drive_t*);

/* ================================================================
 * INTERNAL HELPERS
 * ================================================================ */

static inline bool minimafs_irq_enabled(uint64_t flags) {
    return (flags & (1ULL << 9)) != 0;
}

static minimafs_file_handle_t* minimafs_acquire_file_handle(void) {
    MFS_LOCK(g_file_handle_pool_lock);
    for (uint32_t i = 0; i < MINIMAFS_HANDLE_POOL_SIZE; i++) {
        if (!g_file_handle_used[i]) {
            g_file_handle_used[i] = true;
            MFS_UNLOCK(g_file_handle_pool_lock);
            memset(&g_file_handle_pool[i], 0, sizeof(g_file_handle_pool[i]));
            return &g_file_handle_pool[i];
        }
    }
    MFS_UNLOCK(g_file_handle_pool_lock);
    return (minimafs_file_handle_t*)alloc(sizeof(minimafs_file_handle_t));
}

static bool minimafs_is_pooled_file_handle(const minimafs_file_handle_t* handle,
                                           uint32_t* index) {
    if (!handle) return false;
    uintptr_t first = (uintptr_t)&g_file_handle_pool[0];
    uintptr_t last = (uintptr_t)&g_file_handle_pool[MINIMAFS_HANDLE_POOL_SIZE];
    uintptr_t address = (uintptr_t)handle;
    if (address < first || address >= last) return false;
    uintptr_t offset = address - first;
    if (offset % sizeof(g_file_handle_pool[0]) != 0) return false;
    if (index) *index = (uint32_t)(offset / sizeof(g_file_handle_pool[0]));
    return true;
}

static void minimafs_release_file_handle(minimafs_file_handle_t* handle) {
    uint32_t index;
    if (!minimafs_is_pooled_file_handle(handle, &index)) {
        free_mem(handle);
        return;
    }
    MFS_LOCK(g_file_handle_pool_lock);
    g_file_handle_used[index] = false;
    MFS_UNLOCK(g_file_handle_pool_lock);
}

static minimafs_file_metadata_t* minimafs_acquire_file_metadata(void) {
    MFS_LOCK(g_file_metadata_pool_lock);
    for (uint32_t i = 0; i < MINIMAFS_METADATA_POOL_SIZE; i++) {
        if (!g_file_metadata_used[i]) {
            g_file_metadata_used[i] = true;
            MFS_UNLOCK(g_file_metadata_pool_lock);
            memset(&g_file_metadata_pool[i], 0, sizeof(g_file_metadata_pool[i]));
            return &g_file_metadata_pool[i];
        }
    }
    MFS_UNLOCK(g_file_metadata_pool_lock);
    return (minimafs_file_metadata_t*)alloc(sizeof(minimafs_file_metadata_t));
}

static void minimafs_release_file_metadata(minimafs_file_metadata_t* metadata) {
    if (!metadata) return;
    uintptr_t first = (uintptr_t)&g_file_metadata_pool[0];
    uintptr_t last = (uintptr_t)&g_file_metadata_pool[MINIMAFS_METADATA_POOL_SIZE];
    uintptr_t address = (uintptr_t)metadata;
    if (address < first || address >= last ||
        ((address - first) % sizeof(g_file_metadata_pool[0])) != 0) {
        free_mem(metadata);
        return;
    }
    uint32_t index = (uint32_t)((address - first) / sizeof(g_file_metadata_pool[0]));
    MFS_LOCK(g_file_metadata_pool_lock);
    g_file_metadata_used[index] = false;
    MFS_UNLOCK(g_file_metadata_pool_lock);
}

/*
 * Sleep for approximately `ms` milliseconds during block I/O pacing.
 *
 * SAFETY CONTRACT: this function must return in bounded time under ALL
 * circumstances - even if the PIT has stopped ticking, interrupts are
 * (correctly or incorrectly) disabled when we're called, or this
 * kernel's interrupt-audit bookkeeping (exec_trace.c / safeints.h) has
 * desynced from the real CPU state.
 *
 * For that reason this function deliberately never executes `hlt`.
 * `hlt` with real IF=0 halts the CPU until the next interrupt, and
 * nothing guarantees one will ever arrive - so a single wrong
 * assumption about interrupt state turns "sleep 5ms" into "freeze
 * forever". A calibrated busy-spin wastes some CPU time but is
 * guaranteed to terminate.
 */
static void minimafs_sleep_ms(uint32_t ms) {
    if (ms == 0) return;

    uint64_t start = time_get_uptime_ms();

    /* Primary path: poll the uptime clock. This works as long as the
     * PIT is still ticking somewhere in the system, regardless of our
     * own interrupt-enable state right here - it only requires that
     * *something* is still calling pit_irq_handler(), not that this
     * function itself has interrupts enabled. */
    const uint32_t MAX_POLL_ITERATIONS = 20000000u; /* hard upper bound */
    uint32_t iterations = 0;

    while ((time_get_uptime_ms() - start) < ms) {
        asm volatile("pause" ::: "memory");
        if (++iterations >= MAX_POLL_ITERATIONS) {
            /* Clock genuinely isn't advancing (timer stalled/masked).
             * Stop polling a dead clock and fall through to the fixed
             * fallback below instead. */
            break;
        }
    }

    /* Fallback path: a fixed-iteration nop spin that does not depend on
     * time_get_uptime_ms() advancing at all. Guarantees this function
     * always returns even if the timer has completely stopped. The
     * iteration count is a rough estimate, not calibrated to exact CPU
     * speed - it only needs to be "a short, bounded delay". */
    if ((time_get_uptime_ms() - start) < ms) {
        for (volatile uint32_t i = 0; i < (ms * 100000u); i++) {
            asm volatile("nop");
        }
    }
}

minimafs_drive_t* get_drive(uint8_t drive_number) {
    if (drive_number >= MINIMAFS_MAX_DRIVES) return NULL;
    return &g_drives[drive_number];
}

static bool ensure_dma_bounce(uint8_t drive_number) {
    if (drive_number >= MINIMAFS_MAX_DRIVES) return false;
    if (g_dma_bounce[drive_number])          return true;

    serial_write_str("MinimaFS: Allocating DMA bounce buffer\n");

    void* base = alloc_pages_zeroed(MINIMAFS_DMA_BOUNCE_BLOCKS);
    if (!base) {
        // Every transfer uses up to MINIMAFS_DMA_BOUNCE_BLOCKS blocks, so a
        // smaller buffer would be overrun.
        serial_write_str("MinimaFS: alloc_pages_zeroed failed\n");
        return false;
    }

    if ((uintptr_t)base & 0xFFF) {
        serial_write_str("MinimaFS: ERROR DMA buffer misaligned!\n");
        return false;
    }

    g_dma_bounce[drive_number] = base;

    serial_write_str("MinimaFS: DMA bounce buffer at 0x");
    serial_write_hex((uintptr_t)base);
    serial_write_str("\n");
    return true;
}

/* ================================================================
 * INITIALIZATION
 * ================================================================ */

void minimafs_init(void) {
    serial_write_str("MinimaFS: Initializing...\n");

    memset(g_drives,        0, sizeof(g_drives));
    memset(g_dma_bounce,    0, sizeof(g_dma_bounce));
    memset(g_self_test_done,0, sizeof(g_self_test_done));

    for (int i = 0; i < MINIMAFS_MAX_DRIVES; i++) {
        g_drives[i].mounted      = false;
        g_drives[i].drive_number = (uint8_t)i;
    }

    g_initialized = true;
    serial_write_str("MinimaFS: Ready\n");
}

/* ================================================================
 * DATE/TIME HELPER
 * ================================================================ */

void minimafs_get_datetime(char* buffer, size_t size) {
    datetime_t dt = time_get_datetime();
    const char* mon = time_get_month_name_short(dt.month);
    if (!mon || mon[0] == '\0') mon = "???";
    if (size < 10) return;

    buffer[0] = '0' + (dt.day / 10);
    buffer[1] = '0' + (dt.day % 10);
    buffer[2] = mon[0];
    buffer[3] = mon[1];
    buffer[4] = mon[2];
    buffer[5] = '0' + ((dt.year / 1000) % 10);
    buffer[6] = '0' + ((dt.year / 100)  % 10);
    buffer[7] = '0' + ((dt.year / 10)   % 10);
    buffer[8] = '0' + (dt.year % 10);
    buffer[9] = '\0';
}

/* ================================================================
 * PATH PARSING
 * ================================================================ */

bool minimafs_parse_path(const char* path, uint8_t* drive_number, char* local_path) {
    if (!path || !drive_number || !local_path) return false;

    const char* colon = strchr(path, ':');
    if (!colon) {
        serial_write_str("MinimaFS: Invalid path (missing ':'): ");
        serial_write_str(path);
        serial_write_str("\n");
        return false;
    }

    size_t drive_len = (size_t)(colon - path);
    if (drive_len == 0 || drive_len > 63) return false;

    char drive_str[64];
    memcpy(drive_str, path, drive_len);
    drive_str[drive_len] = '\0';

    if (drive_str[0] >= '0' && drive_str[0] <= '9') {
        *drive_number = 0;
        for (size_t i = 0; i < drive_len; i++) {
            if (drive_str[i] < '0' || drive_str[i] > '9') return false;
            *drive_number = (uint8_t)((*drive_number * 10) + (drive_str[i] - '0'));
        }
        if (*drive_number >= MINIMAFS_MAX_DRIVES) return false;
    } else {
        bool found = false;
        for (int i = 0; i < MINIMAFS_MAX_DRIVES; i++) {
            if (g_drives[i].mounted && strcmp(g_drives[i].drive_name, drive_str) == 0) {
                *drive_number = g_drives[i].drive_number;
                found = true;
                break;
            }
        }
        if (!found) {
            serial_write_str("MinimaFS: Drive not found: ");
            serial_write_str(drive_str);
            serial_write_str("\n");
            return false;
        }
    }

    strcpy(local_path, colon + 1);
    return true;
}

/* ================================================================
 * FILE FORMAT PARSING
 * ================================================================ */

static bool parse_tag(const char* line, const char* tag, char* value, size_t max_len) {
    char tag_start[128];
    snprintf(tag_start, sizeof(tag_start), "@%s:", tag);

    const char* start = strstr(line, tag_start);
    if (!start) return false;
    start += strlen(tag_start);

    if (*start == '\'') {
        start++;
        const char* end = strchr(start, '\'');
        if (!end) return false;
        size_t len = (size_t)(end - start);
        if (len >= max_len) len = max_len - 1;
        memcpy(value, start, len);
        value[len] = '\0';
        return true;
    } else {
        const char* end = strchr(start, '@');
        if (!end) return false;
        size_t len = (size_t)(end - start);
        if (len >= max_len) len = max_len - 1;
        memcpy(value, start, len);
        value[len] = '\0';
        while (len > 0 && (value[len-1]==' '||value[len-1]=='\t'))
            value[--len] = '\0';
        return true;
    }
}

static bool parse_tag_bool(const char* line, const char* tag) {
    char value[16];
    if (!parse_tag(line, tag, value, sizeof(value))) return false;
    return strcmp(value,"True")==0 || strcmp(value,"true")==0 || strcmp(value,"1")==0;
}

static uint64_t parse_tag_uint64(const char* line, const char* tag) {
    char value[32];
    if (!parse_tag(line, tag, value, sizeof(value))) return 0;

    if (value[0]=='0' && (value[1]=='x'||value[1]=='X')) {
        uint64_t r = 0;
        for (int i = 2; value[i]; i++) {
            r <<= 4;
            if (value[i]>='0'&&value[i]<='9') r += value[i]-'0';
            else if (value[i]>='a'&&value[i]<='f') r += value[i]-'a'+10;
            else if (value[i]>='A'&&value[i]<='F') r += value[i]-'A'+10;
        }
        return r;
    }

    uint64_t r = 0;
    for (int i = 0; value[i]; i++)
        if (value[i]>='0'&&value[i]<='9') r = r*10 + (value[i]-'0');
    return r;
}

bool minimafs_parse_file_header(const char* data, minimafs_file_metadata_t* metadata) {
    if (!data || !metadata) return false;
    if (strncmp(data, "@HEADER@", 8) != 0) {
        serial_write_str("MinimaFS: Missing @HEADER@\n");
        return false;
    }

    memset(metadata, 0, sizeof(minimafs_file_metadata_t));

    const char* line = data;
    while (*line) {
        const char* line_end = strchr(line, '\n');
        if (!line_end) line_end = line + strlen(line);

        if (strncmp(line, "@DATA@", 6) == 0) break;

        /* Only what the line starts with: looking for each tag in all that
         * follows made every stat() search the block over a hundred times. */
        if (*line == '@') {
            #define TAG(t) (strncmp(line, "@" t ":", sizeof(t) + 1) == 0)
            if      (TAG("FILETYPE"))     parse_tag(line,"FILETYPE",   metadata->filetype,       sizeof(metadata->filetype));
            else if (TAG("FILEFORMAT"))   parse_tag(line,"FILEFORMAT", metadata->fileformat,     sizeof(metadata->fileformat));
            else if (TAG("FILELEN"))      metadata->file_length  = (uint32_t)parse_tag_uint64(line,"FILELEN");
            else if (TAG("DATALEN"))      metadata->data_length  = (uint32_t)parse_tag_uint64(line,"DATALEN");
            else if (TAG("FILENAME"))     parse_tag(line,"FILENAME",   metadata->filename,       sizeof(metadata->filename));
            else if (TAG("CREATEDDATE"))  parse_tag(line,"CREATEDDATE",metadata->created_date,  sizeof(metadata->created_date));
            else if (TAG("LASTCHANGED"))  parse_tag(line,"LASTCHANGED",metadata->last_changed,  sizeof(metadata->last_changed));
            else if (TAG("PARENTFOLDER")) parse_tag(line,"PARENTFOLDER",metadata->parent_folder,sizeof(metadata->parent_folder));
            else if (TAG("RUNNABLE"))     metadata->runnable    = parse_tag_bool(line,"RUNNABLE");
            else if (TAG("ENTRYPOINT"))   metadata->entrypoint  = parse_tag_uint64(line,"ENTRYPOINT");
            else if (TAG("RUNWITH"))      parse_tag(line,"RUNWITH",    metadata->run_with,       sizeof(metadata->run_with));
            else if (TAG("HIDDEN"))       metadata->hidden      = parse_tag_bool(line,"HIDDEN");
            #undef TAG
        }

        line = (*line_end == '\n') ? line_end + 1 : line_end;
    }
    return true;
}

/* ================================================================
 * FILE FORMAT GENERATION
 * ================================================================ */

static char* minimafs_generate_file_header(const minimafs_file_metadata_t* metadata,
                                           uint32_t* header_size) {
    if (!metadata || !header_size) return NULL;

    size_t capacity = 256 +
                      strlen(metadata->filetype) +
                      strlen(metadata->fileformat) +
                      strlen(metadata->filename) +
                      strlen(metadata->created_date) +
                      strlen(metadata->last_changed) +
                      strlen(metadata->parent_folder) +
                      strlen(metadata->run_with);
    char* header = (char*)alloc_unzeroed(capacity);
    if (!header) return NULL;

    char* ptr = header;
    ptr += sprintf(ptr, "@HEADER@\n");
    ptr += sprintf(ptr, "@FILETYPE:%s@\n",        metadata->filetype);
    ptr += sprintf(ptr, "@FILEFORMAT:%s@\n",      metadata->fileformat);
    ptr += sprintf(ptr, "@FILELEN:%u@\n",         metadata->file_length);
    ptr += sprintf(ptr, "@DATALEN:%u@\n",         metadata->data_length);
    ptr += sprintf(ptr, "@FILENAME:'%s'@\n",      metadata->filename);
    ptr += sprintf(ptr, "@CREATEDDATE:'%s'@\n",   metadata->created_date);
    ptr += sprintf(ptr, "@LASTCHANGED:'%s'@\n",   metadata->last_changed);
    ptr += sprintf(ptr, "@PARENTFOLDER:'%s'@\n",  metadata->parent_folder);

    if (metadata->runnable) {
        ptr += sprintf(ptr, "@RUNNABLE:True@\n");
        if (metadata->entrypoint != 0) {
            char hexbuf[32];
            hex_to_str(metadata->entrypoint, hexbuf);
            ptr += sprintf(ptr, "@ENTRYPOINT:0x%s@\n", hexbuf);
        }
        if (metadata->run_with[0] != '\0')
            ptr += sprintf(ptr, "@RUNWITH:%s@\n", metadata->run_with);
    } else {
        ptr += sprintf(ptr, "@RUNNABLE:False@\n");
    }

    ptr += sprintf(ptr, "@HIDDEN:%s@\n", metadata->hidden ? "True" : "False");
    ptr += sprintf(ptr, "@DATA@\n");

    *header_size = (uint32_t)(ptr - header);
    return header;
}

/* Copies what of [src_start, src_start + src_len) of the file falls into the
 * `room` bytes of it that start at `at`. */
static void minimafs_copy_segment(uint8_t* out, uint32_t at, uint32_t room,
                                  const uint8_t* src, uint32_t src_len, uint32_t src_start) {
    if (!src || src_len == 0) return;
    uint64_t out_end = (uint64_t)at + room;
    uint64_t src_end = (uint64_t)src_start + src_len;
    if (src_end <= at || src_start >= out_end) return;
    uint32_t from = (src_start > at) ? src_start : at;
    uint32_t to   = (uint32_t)((src_end < out_end) ? src_end : out_end);
    memcpy(out + (from - at), src + (from - src_start), to - from);
}

/* ================================================================
 * BLOCK I/O
 * ================================================================ */

/* THE READ CACHE: the parts of the drives read last, in chunks of 64 KB.
 *
 * Finding out about a file reads the block its header is in, and a program that
 * looks at thousands of files does nothing else. Files that were written
 * together lie together, so a chunk usually answers for many of them, and the
 * file itself is mostly there already when it is opened next.
 *
 * Writes go to the disk at once and into the chunk if there is one. All of it
 * is used under g_block_io_lock. */
#define READ_CACHE_BLOCKS MINIMAFS_DMA_BOUNCE_BLOCKS
#define READ_CACHE_SLOTS  1024          /* 64 MB, on a PC with 2 GB or more */
#define READ_CACHE_HASH   1024
typedef struct {
    uint32_t chunk;                     // block number / READ_CACHE_BLOCKS
    uint8_t  drive;
    bool     valid;
    uint16_t blocks;                    // fewer at the end of the drive
    int16_t  next;                      // with the same hash
    int16_t  newer, older;              // by last use
    uint8_t* data;
} read_cache_slot_t;
static read_cache_slot_t g_read_cache[READ_CACHE_SLOTS];
static int16_t  g_read_cache_hash[READ_CACHE_HASH];         // slot + 1; 0 = none
static int16_t  g_read_cache_newest = -1, g_read_cache_last = -1;
static uint32_t g_read_cache_used, g_read_cache_room;

static uint32_t read_cache_hash(uint8_t drive, uint32_t chunk) {
    return (chunk ^ chunk >> 10 ^ (uint32_t)drive * 37u) % READ_CACHE_HASH;
}
static void read_cache_unlink(int16_t i) {
    read_cache_slot_t* s = &g_read_cache[i];
    if (s->newer >= 0) g_read_cache[s->newer].older = s->older; else g_read_cache_newest = s->older;
    if (s->older >= 0) g_read_cache[s->older].newer = s->newer; else g_read_cache_last = s->newer;
}
static void read_cache_to_front(int16_t i) {
    read_cache_slot_t* s = &g_read_cache[i];
    s->newer = -1;
    s->older = g_read_cache_newest;
    if (s->older >= 0) g_read_cache[s->older].newer = i; else g_read_cache_last = i;
    g_read_cache_newest = i;
}
static read_cache_slot_t* read_cache_find(uint8_t drive, uint32_t chunk) {
    for (int16_t i = g_read_cache_hash[read_cache_hash(drive, chunk)]; i; i = g_read_cache[i - 1].next)
        if (g_read_cache[i - 1].chunk == chunk && g_read_cache[i - 1].drive == drive) return &g_read_cache[i - 1];
    return NULL;
}
static void read_cache_drop(read_cache_slot_t* s) {
    int16_t i = (int16_t)(s - g_read_cache) + 1;
    int16_t* at = &g_read_cache_hash[read_cache_hash(s->drive, s->chunk)];
    while (*at && *at != i) at = &g_read_cache[*at - 1].next;
    if (*at) *at = s->next;
    s->valid = false;
}
static void read_cache_forget_drive(uint8_t drive) {
    MFS_LOCK(g_block_io_lock);
    for (uint32_t i = 0; i < g_read_cache_used; i++)
        if (g_read_cache[i].valid && g_read_cache[i].drive == drive) read_cache_drop(&g_read_cache[i]);
    MFS_UNLOCK(g_block_io_lock);
}
/* A slot to fill: a new one while there is room, else the one not used for longest. */
static read_cache_slot_t* read_cache_slot(void) {
    if (!g_read_cache_room) {
        /* A 32nd of the memory. */
        uint64_t slots = pmm_total_pages() / 32u / READ_CACHE_BLOCKS;
        g_read_cache_room = slots < 16 ? 16 : slots > READ_CACHE_SLOTS ? READ_CACHE_SLOTS : (uint32_t)slots;
    }
    int16_t i;
    if (g_read_cache_used < g_read_cache_room) {
        uint8_t* data = (uint8_t*)alloc_unzeroed(READ_CACHE_BLOCKS * MINIMAFS_BLOCK_SIZE);
        if (data) {
            i = (int16_t)g_read_cache_used++;
            g_read_cache[i].data = data;
            g_read_cache[i].valid = false;
            read_cache_to_front(i);
            return &g_read_cache[i];
        }
        if (g_read_cache_used) g_read_cache_room = g_read_cache_used;       // memory is short: no more
    }
    i = g_read_cache_last;
    if (i < 0) return NULL;
    if (g_read_cache[i].valid) read_cache_drop(&g_read_cache[i]);
    read_cache_unlink(i);
    read_cache_to_front(i);
    return &g_read_cache[i];
}
/* The chunk, read if need be, or NULL: then the blocks have to be read on their own. */
static read_cache_slot_t* read_cache_get(minimafs_disk_device_t* disk, uint8_t drive, uint32_t chunk, uint8_t* bounce) {
    read_cache_slot_t* s = read_cache_find(drive, chunk);
    if (s) {
        int16_t i = (int16_t)(s - g_read_cache);
        if (i != g_read_cache_newest) { read_cache_unlink(i); read_cache_to_front(i); }
        return s;
    }
    uint32_t per_block = MINIMAFS_BLOCK_SIZE / disk->sector_size;
    uint64_t first = (uint64_t)chunk * READ_CACHE_BLOCKS, total = disk->sectors / per_block;
    if (first >= total) return NULL;
    uint32_t n = total - first < READ_CACHE_BLOCKS ? (uint32_t)(total - first) : READ_CACHE_BLOCKS;
    if ((s = read_cache_slot()) == NULL) return NULL;
    if (!blockdev_read(disk, first * per_block, n * per_block, bounce)) return NULL;
    memcpy(s->data, bounce, n * MINIMAFS_BLOCK_SIZE);
    s->drive = drive;
    s->chunk = chunk;
    s->blocks = (uint16_t)n;
    s->valid = true;
    int16_t* head = &g_read_cache_hash[read_cache_hash(drive, chunk)];
    s->next = *head;
    *head = (int16_t)(s - g_read_cache) + 1;
    return s;
}
/* What is written replaces what is cached; `in` is NULL when the write failed and the disk may have either. */
static void read_cache_written(uint8_t drive, uint32_t block, uint32_t count, const uint8_t* in) {
    while (count) {
        uint32_t at = block % READ_CACHE_BLOCKS, n = READ_CACHE_BLOCKS - at;
        if (n > count) n = count;
        read_cache_slot_t* s = read_cache_find(drive, block / READ_CACHE_BLOCKS);
        if (s && (!in || at + n > s->blocks)) read_cache_drop(s);
        else if (s) memcpy(s->data + at * MINIMAFS_BLOCK_SIZE, in, n * MINIMAFS_BLOCK_SIZE);
        if (in) in += n * MINIMAFS_BLOCK_SIZE;
        block += n;
        count -= n;
    }
}

static bool minimafs_read_blocks(minimafs_drive_t* drive, uint32_t block_num,
                                 uint32_t count, void* buffer) {
    if (!drive || !drive->device_handle) return false;
    minimafs_disk_device_t* disk = (minimafs_disk_device_t*)drive->device_handle;
    if (disk->sector_size == 0 || (MINIMAFS_BLOCK_SIZE % disk->sector_size) != 0) return false;
    if (!ensure_dma_bounce(drive->drive_number)) return false;
    if (!buffer || count == 0) return count == 0;

    MFS_LOCK(g_block_io_lock);

    uint8_t*  out       = (uint8_t*)buffer;
    uint8_t*  bounce    = (uint8_t*)g_dma_bounce[drive->drive_number];
    uint32_t  remaining = count;
    uint32_t  cur_block = block_num;

    /* More than a chunk at once is a large file being read: that goes past the
     * cache (the disk always has what the cache has). */
    while (count <= READ_CACHE_BLOCKS && remaining > 0) {
        uint32_t at = cur_block % READ_CACHE_BLOCKS;
        read_cache_slot_t* s = read_cache_get(disk, drive->drive_number, cur_block / READ_CACHE_BLOCKS, bounce);
        if (!s || at >= s->blocks) break;
        uint32_t n = s->blocks - at < remaining ? s->blocks - at : remaining;
        memcpy(out, s->data + at * MINIMAFS_BLOCK_SIZE, n * MINIMAFS_BLOCK_SIZE);
        out       += n * MINIMAFS_BLOCK_SIZE;
        cur_block += n;
        remaining -= n;
    }

    while (remaining > 0) {
        uint32_t chunk = (remaining > MINIMAFS_DMA_BOUNCE_BLOCKS) ?
                          MINIMAFS_DMA_BOUNCE_BLOCKS : remaining;

        uint32_t sectors_per_block = MINIMAFS_BLOCK_SIZE / disk->sector_size;
        uint64_t start_sector      = (uint64_t)cur_block * sectors_per_block;
        uint32_t sector_count      = chunk * sectors_per_block;

        if (!blockdev_read(disk, start_sector, sector_count, bounce)) {
            MFS_UNLOCK(g_block_io_lock);
            return false;
        }

        memcpy(out, bounce, chunk * MINIMAFS_BLOCK_SIZE);
        out       += chunk * MINIMAFS_BLOCK_SIZE;
        cur_block += chunk;
        remaining -= chunk;
    }
    MFS_UNLOCK(g_block_io_lock);
    return true;
}

static bool minimafs_write_blocks(minimafs_drive_t* drive, uint32_t block_num,
                                  uint32_t count, const void* buffer) {
    if (!drive || !drive->device_handle) return false;
    minimafs_disk_device_t* disk = (minimafs_disk_device_t*)drive->device_handle;
    if (disk->sector_size == 0) return false;
    if (!ensure_dma_bounce(drive->drive_number)) return false;
    if (!buffer || count == 0) return count == 0;
    if ((MINIMAFS_BLOCK_SIZE % disk->sector_size) != 0) return false;

    MFS_LOCK(g_block_io_lock);

    const uint8_t* in         = (const uint8_t*)buffer;
    uint8_t*       bounce     = (uint8_t*)g_dma_bounce[drive->drive_number];
    uint32_t       remaining  = count;
    uint32_t       cur_block  = block_num;

    const uint32_t MAX_CHUNK  = 16;   /* 64 KB at a time – keeps AHCI happy */

    while (remaining > 0) {
        uint32_t chunk = (remaining > MAX_CHUNK) ? MAX_CHUNK : remaining;

        memcpy(bounce, in, chunk * MINIMAFS_BLOCK_SIZE);

        uint32_t sectors_per_block = MINIMAFS_BLOCK_SIZE / disk->sector_size;
        uint64_t start_sector      = (uint64_t)cur_block * sectors_per_block;
        uint32_t sector_count      = chunk * sectors_per_block;

        bool ok = blockdev_write(disk, start_sector, sector_count, bounce);
        read_cache_written(drive->drive_number, cur_block, chunk, ok ? in : NULL);

        if (!ok) {
            serial_write_str("MinimaFS: write_blocks AHCI error at block ");
            serial_write_dec(cur_block);
            serial_write_str("\n");
            MFS_UNLOCK(g_block_io_lock);
            return false;
        }

        in        += chunk * MINIMAFS_BLOCK_SIZE;
        cur_block += chunk;
        remaining -= chunk;
    }
    MFS_UNLOCK(g_block_io_lock);
    return true;
}

/* ================================================================
 * BLOCK ALLOCATOR
 * ================================================================ */

/*
 * Free space is tracked as a sorted list of used extents (start, count),
 * rebuilt from the directory tree at mount time. Files are contiguous, so
 * the list has about one entry per file and its size does not depend on
 * the volume size. (The old bitmap was a fixed 8 KiB per drive, which
 * capped a volume at 64 Ki blocks = 256 MiB.) Block numbers are 32-bit,
 * so a volume holds up to 2^32 4 KiB blocks = 16 TiB.
 */

typedef struct {
    uint32_t start;
    uint32_t count;
} minimafs_extent_t;

typedef struct {
    minimafs_extent_t* ext;
    uint32_t n;
    uint32_t cap;
    uint32_t total_blocks;
    uint32_t free_blocks;
    volatile int lock;
    uint64_t lock_irq;
} minimafs_block_alloc_t;

static minimafs_block_alloc_t g_block_alloc[MINIMAFS_MAX_DRIVES];

static void ba_lock(minimafs_block_alloc_t* a) {
    mfs_lock_acquire(&a->lock, &a->lock_irq);
}

static void ba_unlock(minimafs_block_alloc_t* a) {
    mfs_lock_release(&a->lock, &a->lock_irq);
}

static bool ba_reserve(minimafs_block_alloc_t* a, uint32_t need) {
    if (need <= a->cap) return true;
    uint32_t cap = a->cap ? a->cap : 256;
    while (cap < need) cap *= 2;
    minimafs_extent_t* grown =
        (minimafs_extent_t*)alloc_unzeroed((size_t)cap * sizeof(minimafs_extent_t));
    if (!grown) {
        serial_write_str("MinimaFS: OOM growing extent list\n");
        return false;
    }
    if (a->ext) {
        memcpy(grown, a->ext, (size_t)a->n * sizeof(minimafs_extent_t));
        free_mem(a->ext);
    }
    a->ext = grown;
    a->cap = cap;
    return true;
}

static void block_alloc_init(uint8_t drive_num, uint32_t total_blocks) {
    minimafs_block_alloc_t* a = &g_block_alloc[drive_num];
    ba_lock(a);
    a->n = 0;
    a->total_blocks = total_blocks;
    a->free_blocks = total_blocks;
    ba_unlock(a);
}

// Adds [start, start+count) to the used list. Caller holds the lock.
static void ba_mark_used_locked(minimafs_block_alloc_t* a, uint32_t start,
                                uint32_t count) {
    if (count == 0 || start >= a->total_blocks) return;
    uint64_t s = start;
    uint64_t e = (uint64_t)start + count;
    if (e > a->total_blocks) e = a->total_blocks;

    // First extent that ends at or after s (touching extents merge too).
    uint32_t i = 0;
    while (i < a->n && (uint64_t)a->ext[i].start + a->ext[i].count < s) i++;

    uint64_t ms = s, me = e;
    uint64_t already = 0;
    uint32_t j = i;
    while (j < a->n && a->ext[j].start <= me) {
        uint64_t xs = a->ext[j].start;
        uint64_t xe = xs + a->ext[j].count;
        uint64_t os = xs > s ? xs : s;
        uint64_t oe = xe < e ? xe : e;
        if (oe > os) already += oe - os;
        if (xs < ms) ms = xs;
        if (xe > me) me = xe;
        j++;
    }

    uint64_t newly = (e - s) - already;
    a->free_blocks = a->free_blocks > newly ? a->free_blocks - (uint32_t)newly : 0;

    if (j == i) {
        if (!ba_reserve(a, a->n + 1)) return;
        memmove(&a->ext[i + 1], &a->ext[i], (size_t)(a->n - i) * sizeof(minimafs_extent_t));
        a->n++;
    } else if (j > i + 1) {
        memmove(&a->ext[i + 1], &a->ext[j], (size_t)(a->n - j) * sizeof(minimafs_extent_t));
        a->n -= (j - i - 1);
    }
    a->ext[i].start = (uint32_t)ms;
    a->ext[i].count = (uint32_t)(me - ms);
}

static void block_alloc_mark_used(uint8_t drive_num, uint32_t block_num, uint32_t count) {
    minimafs_block_alloc_t* a = &g_block_alloc[drive_num];
    ba_lock(a);
    ba_mark_used_locked(a, block_num, count);
    ba_unlock(a);
}

// First fit. Block 0 (storage.desc) is never handed out.
static uint32_t block_alloc_run(uint8_t drive_num, uint32_t count) {
    if (count == 0) return 0xFFFFFFFF;
    minimafs_block_alloc_t* a = &g_block_alloc[drive_num];
    ba_lock(a);
    uint64_t cursor = 1;
    uint32_t found = 0xFFFFFFFF;
    for (uint32_t i = 0; i <= a->n; i++) {
        uint64_t gap_end = (i < a->n) ? a->ext[i].start : a->total_blocks;
        if (gap_end > cursor && gap_end - cursor >= count) {
            found = (uint32_t)cursor;
            break;
        }
        if (i < a->n) {
            uint64_t xe = (uint64_t)a->ext[i].start + a->ext[i].count;
            if (xe > cursor) cursor = xe;
        }
    }
    if (found != 0xFFFFFFFF) ba_mark_used_locked(a, found, count);
    ba_unlock(a);
    return found;
}

static uint32_t block_alloc(uint8_t drive_num) {
    return block_alloc_run(drive_num, 1);
}

static void block_free_run(uint8_t drive_num, uint32_t block_num, uint32_t count) {
    if (count == 0) return;
    minimafs_block_alloc_t* a = &g_block_alloc[drive_num];
    uint64_t s = block_num, e = (uint64_t)block_num + count;
    ba_lock(a);
    for (uint32_t i = 0; i < a->n; i++) {
        uint64_t xs = a->ext[i].start;
        uint64_t xe = xs + a->ext[i].count;
        if (xe <= s) continue;
        if (xs >= e) break;
        uint64_t os = xs > s ? xs : s;
        uint64_t oe = xe < e ? xe : e;
        a->free_blocks += (uint32_t)(oe - os);
        bool left = xs < s, right = xe > e;
        if (left && right) {
            if (!ba_reserve(a, a->n + 1)) break;
            memmove(&a->ext[i + 2], &a->ext[i + 1],
                    (size_t)(a->n - i - 1) * sizeof(minimafs_extent_t));
            a->n++;
            a->ext[i].count = (uint32_t)(s - xs);
            a->ext[i + 1].start = (uint32_t)e;
            a->ext[i + 1].count = (uint32_t)(xe - e);
            break;
        } else if (left) {
            a->ext[i].count = (uint32_t)(s - xs);
        } else if (right) {
            a->ext[i].start = (uint32_t)e;
            a->ext[i].count = (uint32_t)(xe - e);
            break;
        } else {
            memmove(&a->ext[i], &a->ext[i + 1],
                    (size_t)(a->n - i - 1) * sizeof(minimafs_extent_t));
            a->n--;
            i--;
        }
    }
    ba_unlock(a);
}

/* ================================================================
 * STORAGE.DESC
 * ================================================================ */

bool minimafs_write_storage_desc(minimafs_drive_t* drive) {
    if (!drive) return false;
    minimafs_storage_desc_t* sd = &drive->storage_desc;

    MFS_LOCK(g_folder_block_buffer_lock);
    char* buffer = g_folder_block_buffer;
    memset(buffer, 0, MINIMAFS_BLOCK_SIZE);
    char* ptr = buffer;

    ptr += sprintf(ptr, "@MAGIC:%u@\n",            sd->magic);
    ptr += sprintf(ptr, "@DRIVE_NUMBER:%u@\n",     sd->drive_number);
    ptr += sprintf(ptr, "@DRIVE_NAME:'%s'@\n",     sd->drive_name);
    ptr += sprintf(ptr, "@PASSWORD:'%s'@\n",       sd->password);
    ptr += sprintf(ptr, "@PASSWORDPROTECTED:%s@\n",sd->password_protected ? "True" : "False");
    ptr += sprintf(ptr, "@TOTAL_SIZE_HI:%u@\n",   (uint32_t)(sd->total_size >> 32));
    ptr += sprintf(ptr, "@TOTAL_SIZE_LO:%u@\n",   (uint32_t)(sd->total_size & 0xFFFFFFFF));
    ptr += sprintf(ptr, "@USED_SIZE_HI:%u@\n",    (uint32_t)(sd->used_size  >> 32));
    ptr += sprintf(ptr, "@USED_SIZE_LO:%u@\n",    (uint32_t)(sd->used_size  & 0xFFFFFFFF));
    ptr += sprintf(ptr, "@FREE_SIZE_HI:%u@\n",    (uint32_t)(sd->free_size  >> 32));
    ptr += sprintf(ptr, "@FREE_SIZE_LO:%u@\n",    (uint32_t)(sd->free_size  & 0xFFFFFFFF));
    ptr += sprintf(ptr, "@TOTAL_BLOCKS:%u@\n",     sd->total_blocks);
    ptr += sprintf(ptr, "@USED_BLOCKS:%u@\n",      sd->used_blocks);
    ptr += sprintf(ptr, "@FREE_BLOCKS:%u@\n",      sd->free_blocks);
    ptr += sprintf(ptr, "@ROOT_BLOCK:%u@\n",       sd->root_block);
    ptr += sprintf(ptr, "@FILESYSTEM_LABEL:'%s'@\n",sd->filesystem_label);
    ptr += sprintf(ptr, "@CREATEDDATE:'%s'@\n",    sd->created_date);
    ptr += sprintf(ptr, "@LASTMOUNTED:'%s'@\n",    sd->last_mounted);
    ptr += sprintf(ptr, "@END@\n");

    if ((size_t)(ptr - buffer) >= MINIMAFS_BLOCK_SIZE) {
        serial_write_str("ERROR: storage.desc too large\n");
        MFS_UNLOCK(g_folder_block_buffer_lock);
        return false;
    }

    bool ok = minimafs_write_blocks(drive, 0, 1, buffer);
    MFS_UNLOCK(g_folder_block_buffer_lock);
    return ok;
}

static bool minimafs_read_storage_desc(minimafs_drive_t* drive,
                                       minimafs_storage_desc_t* desc) {
    if (!drive || !desc) return false;

    char* buffer = (char*)alloc_unzeroed(MINIMAFS_BLOCK_SIZE + 1);
    if (!buffer) { serial_write_str("MinimaFS: OOM reading storage.desc\n"); return false; }

    if (!minimafs_read_blocks(drive, 0, 1, buffer)) {
        serial_write_str("MinimaFS: Read storage.desc failed\n");
        free_mem(buffer);
        return false;
    }
    buffer[MINIMAFS_BLOCK_SIZE] = '\0';

    memset(desc, 0, sizeof(minimafs_storage_desc_t));

    desc->magic           = (uint32_t)parse_tag_uint64(buffer, "MAGIC");
    desc->drive_number    = (uint8_t) parse_tag_uint64(buffer, "DRIVE_NUMBER");
    parse_tag(buffer, "DRIVE_NAME",        desc->drive_name,       sizeof(desc->drive_name));
    parse_tag(buffer, "PASSWORD",          desc->password,         sizeof(desc->password));
    desc->password_protected = parse_tag_bool(buffer, "PASSWORDPROTECTED");
    desc->total_size  = ((uint64_t)parse_tag_uint64(buffer,"TOTAL_SIZE_HI")<<32)
                       | (uint64_t)parse_tag_uint64(buffer,"TOTAL_SIZE_LO");
    desc->used_size   = ((uint64_t)parse_tag_uint64(buffer,"USED_SIZE_HI")<<32)
                       | (uint64_t)parse_tag_uint64(buffer,"USED_SIZE_LO");
    desc->free_size   = ((uint64_t)parse_tag_uint64(buffer,"FREE_SIZE_HI")<<32)
                       | (uint64_t)parse_tag_uint64(buffer,"FREE_SIZE_LO");
    desc->total_blocks = (uint32_t)parse_tag_uint64(buffer,"TOTAL_BLOCKS");
    desc->used_blocks  = (uint32_t)parse_tag_uint64(buffer,"USED_BLOCKS");
    desc->free_blocks  = (uint32_t)parse_tag_uint64(buffer,"FREE_BLOCKS");
    desc->root_block   = (uint32_t)parse_tag_uint64(buffer,"ROOT_BLOCK");
    parse_tag(buffer, "FILESYSTEM_LABEL", desc->filesystem_label, sizeof(desc->filesystem_label));
    parse_tag(buffer, "CREATEDDATE",      desc->created_date,     sizeof(desc->created_date));
    parse_tag(buffer, "LASTMOUNTED",      desc->last_mounted,     sizeof(desc->last_mounted));

    if (desc->magic != MINIMAFS_MAGIC || desc->total_blocks == 0 ||
        desc->total_size == 0 || desc->root_block == 0) {
        serial_write_str("MinimaFS: storage.desc invalid\n");
        free_mem(buffer);
        return false;
    }

    free_mem(buffer);
    return true;
}

static volatile int g_storage_desc_lock;
static uint64_t     g_storage_desc_lock_irq;

void minimafs_refresh_storage_desc(minimafs_drive_t* drive) {
    if (!drive) return;

    MFS_LOCK(g_storage_desc_lock);
    minimafs_storage_desc_t* desc = &drive->storage_desc;

    minimafs_block_alloc_t* ba = &g_block_alloc[drive->drive_number];
    ba_lock(ba);
    desc->free_blocks = ba->free_blocks;
    desc->used_blocks = ba->total_blocks - ba->free_blocks;
    ba_unlock(ba);
    desc->used_size   = (uint64_t)desc->used_blocks * MINIMAFS_BLOCK_SIZE;
    desc->free_size   = desc->total_size - desc->used_size;
    minimafs_get_datetime(desc->last_mounted, sizeof(desc->last_mounted));

    if (desc->magic != MINIMAFS_MAGIC || desc->total_blocks == 0)
        serial_write_str("ERROR: Refusing to write invalid storage.desc\n");
    else
        minimafs_write_storage_desc(drive);
    MFS_UNLOCK(g_storage_desc_lock);
}

bool minimafs_storage_add_entry(minimafs_drive_t* drive, minimafs_dir_entry_t* entry) {
    if (!drive || !entry) return false;
    return minimafs_write_storage_desc(drive);
}

/* ================================================================
 * FOLDER.DESC PARSING
 * ================================================================ */

static uint32_t parse_uint32(const char* str) {
    uint32_t r = 0;
    if (!str) return 0;
    while (*str && (*str < '0' || *str > '9')) str++;
    while (*str >= '0' && *str <= '9') r = r * 10 + (*str++ - '0');
    return r;
}

/*
 * A folder on disk: one block of text, or a chain of them.
 *
 *   FOLDER:/dir
 *   ENTRIES:2                                   (in this block)
 *   PART:1                                      (from the second block on)
 *   NEXT:57                                     (when another block follows)
 *   ENTRY:etc,DIR,BLOCK:3,COUNT:1,HIDDEN:0
 *   ENTRY:hello.txt,FILE,BLOCK:8,COUNT:1,HIDDEN:0
 *   @END
 *
 * g_folder_lock is held for every look at a folder and for the whole of every
 * change (read, edit, write), so two programs that create files in the same
 * folder at the same time both get their entry. The functions here that take
 * a block or a desc expect their caller to hold it. File contents are never
 * read or written under it.
 */
static volatile int g_folder_lock;
static uint64_t     g_folder_lock_irq;

/* The folder blocks used last. A compiler looks for every header in every
 * include folder, and most of the answers are "not here". Only folder blocks
 * are in it, and a block that stops being one is taken out (folder_forget). */
#define FOLDER_CACHE_SLOTS 1024     /* 4 MB when all are in use */
typedef struct {
    uint32_t block;             // 0 = empty: block 0 is never a folder
    uint32_t used_at;
    uint8_t  drive;
    char*    text;              // MINIMAFS_BLOCK_SIZE + 1 bytes, or NULL: never used
} folder_cache_slot_t;
static folder_cache_slot_t g_folder_cache[FOLDER_CACHE_SLOTS];
static uint32_t            g_folder_cache_clock;

static folder_cache_slot_t* folder_cached(uint8_t drive, uint32_t block) {
    for (uint32_t i = 0; i < FOLDER_CACHE_SLOTS; i++) {
        folder_cache_slot_t* s = &g_folder_cache[i];
        if (s->block == block && s->drive == drive && block) {
            s->used_at = ++g_folder_cache_clock;
            return s;
        }
    }
    return NULL;
}

/* A slot for another block, or NULL without memory. */
static folder_cache_slot_t* folder_cache_oldest(void) {
    folder_cache_slot_t* oldest = NULL;
    for (uint32_t i = 0; i < FOLDER_CACHE_SLOTS; i++) {
        folder_cache_slot_t* s = &g_folder_cache[i];
        if (!s->text) {
            /* The first one without text: none after it has any. */
            if ((s->text = (char*)alloc_unzeroed(MINIMAFS_BLOCK_SIZE + 1)) != NULL) return s;
            break;
        }
        if (!s->block) return s;
        if (!oldest || g_folder_cache_clock - s->used_at > g_folder_cache_clock - oldest->used_at) oldest = s;
    }
    return oldest;
}

/* Where the names of the large folders used last are: a hash of each name and the
 * block that has it. Programs look at each of thousands of files in a folder, and
 * reading the folder from the start for each of them would take minutes. */
#define FOLDER_INDEX_SLOTS 8
#define FOLDER_INDEX_FROM  4        /* parts; a smaller folder is read */
typedef struct { uint32_t hash, block; } folder_index_name_t;       // block 0 = empty
typedef struct {
    uint32_t block;             // the folder's first; 0 = empty
    uint32_t used_at;
    uint32_t mask;              // names - 1, a power of two
    uint8_t  drive;
    folder_index_name_t* names;
} folder_index_t;
static folder_index_t g_folder_index[FOLDER_INDEX_SLOTS];

static void folder_index_drop(folder_index_t* x) {
    if (x->names) free_mem(x->names);
    x->names = NULL;
    x->block = 0;
}
static folder_index_t* folder_indexed(uint8_t drive, uint32_t block) {
    for (uint32_t i = 0; i < FOLDER_INDEX_SLOTS; i++) {
        folder_index_t* x = &g_folder_index[i];
        if (block && x->block == block && x->drive == drive) {
            x->used_at = ++g_folder_cache_clock;
            return x;
        }
    }
    return NULL;
}
static uint32_t name_hash(const char* name, size_t len) {
    uint32_t h = 2166136261u;
    while (len--) h = (h ^ (uint8_t)*name++) * 16777619u;
    return h ^ h >> 15;
}

/* `block` is no longer the folder block it was. */
static void folder_forget(uint8_t drive, uint32_t block) {
    folder_cache_slot_t* s = folder_cached(drive, block);
    if (s) s->block = 0;
    folder_index_t* x = folder_indexed(drive, block);
    if (x) folder_index_drop(x);
}

static void folder_forget_drive(uint8_t drive) {
    read_cache_forget_drive(drive);
    MFS_LOCK(g_folder_lock);
    for (uint32_t i = 0; i < FOLDER_CACHE_SLOTS; i++)
        if (g_folder_cache[i].drive == drive) g_folder_cache[i].block = 0;
    for (uint32_t i = 0; i < FOLDER_INDEX_SLOTS; i++)
        if (g_folder_index[i].drive == drive) folder_index_drop(&g_folder_index[i]);
    MFS_UNLOCK(g_folder_lock);
}

/* The text of a folder block, or NULL. Valid until the next call. */
static const char* folder_text(minimafs_drive_t* drive, uint32_t block) {
    if (block == 0) return NULL;
    folder_cache_slot_t* s = folder_cached(drive->drive_number, block);
    if (s) return s->text;
    s = folder_cache_oldest();
    if (!s) return NULL;
    s->block = 0;
    if (!minimafs_read_blocks(drive, block, 1, s->text)) return NULL;
    s->text[MINIMAFS_BLOCK_SIZE] = '\0';
    s->drive = drive->drive_number;
    s->block = block;
    s->used_at = ++g_folder_cache_clock;
    return s->text;
}

/* Writes a folder block, unless the disk already has exactly that. */
static bool folder_store_text(minimafs_drive_t* drive, uint32_t block, const char* text) {
    folder_cache_slot_t* s = folder_cached(drive->drive_number, block);
    if (s && memcmp(s->text, text, MINIMAFS_BLOCK_SIZE) == 0) return true;
    if (s) s->block = 0;
    if (!minimafs_write_blocks(drive, block, 1, text)) return false;
    if (!s) s = folder_cache_oldest();
    if (!s) return true;
    memcpy(s->text, text, MINIMAFS_BLOCK_SIZE);
    s->text[MINIMAFS_BLOCK_SIZE] = '\0';
    s->drive = drive->drive_number;
    s->block = block;
    s->used_at = ++g_folder_cache_clock;
    return true;
}

static const char* line_end_of(const char* line) {
    while (*line && *line != '\n') line++;
    return line;
}

/* "ENTRY:name,FILE,BLOCK:8,...": the end of the name, or NULL. Looked for from
 * the right, because a name may have commas in it. */
static const char* entry_name_end(const char* line, const char* end, bool* is_dir) {
    for (const char* p = end; p-- > line + 6; ) {
        if (*p != ',') continue;
        size_t left = (size_t)(end - p);
        if (left >= 12 && strncmp(p, ",FILE,BLOCK:", 12) == 0) { *is_dir = false; return p; }
        if (left >= 11 && strncmp(p, ",DIR,BLOCK:", 11) == 0)  { *is_dir = true;  return p; }
    }
    return NULL;
}

static bool parse_folder_entry_line(const char* line, const char* end, minimafs_dir_entry_t* entry) {
    bool is_dir;
    const char* name_end = entry_name_end(line, end, &is_dir);
    if (!name_end) return false;

    size_t name_len = (size_t)(name_end - (line + 6));
    if (name_len >= MINIMAFS_MAX_ENTRY_NAME) name_len = MINIMAFS_MAX_ENTRY_NAME - 1;
    memcpy(entry->name, line + 6, name_len);
    entry->name[name_len] = '\0';

    const char* p = name_end + (is_dir ? 11 : 12);
    entry->type         = is_dir ? MINIMAFS_TYPE_DIR : MINIMAFS_TYPE_FILE;
    entry->block_offset = parse_uint32(p);
    entry->block_count  = 1;
    entry->hidden       = false;
    for (; p < end; p++) {
        if (*p != ',') continue;
        if (strncmp(p, ",COUNT:", 7) == 0)  entry->block_count = parse_uint32(p + 7);
        if (strncmp(p, ",HIDDEN:", 8) == 0) entry->hidden = parse_uint32(p + 8) != 0;
    }
    return true;
}

/* Reads the folder whose first block is `block`. */
static bool folder_read_at(minimafs_drive_t* drive, uint32_t block, minimafs_folder_desc_t* desc) {
    folder_desc_clear(desc);
    desc->block_offset = block;

    while (block) {
        const char* text = folder_text(drive, block);
        if (!text) return false;
        /* A crash can leave the last NEXT pointing at a block that was never
         * written: the folder ends there. */
        if (desc->part_count && strncmp(text, "FOLDER:", 7) != 0) break;
        if (!folder_desc_room(desc, 0, desc->part_count + 1)) return false;
        desc->parts[desc->part_count++] = block;
        block = 0;

        for (const char* line = text; *line; ) {
            const char* end = line_end_of(line);
            if (strncmp(line, "ENTRY:", 6) == 0) {
                if (desc->entry_count < MINIMAFS_MAX_ROOT_ENTRIES) {
                    if (!folder_desc_room(desc, desc->entry_count + 1, 0)) return false;
                    if (parse_folder_entry_line(line, end, &desc->entries[desc->entry_count])) desc->entry_count++;
                }
            } else if (strncmp(line, "FOLDER:", 7) == 0 && desc->part_count == 1) {
                size_t len = (size_t)(end - (line + 7));
                if (len >= MINIMAFS_MAX_PATH) len = MINIMAFS_MAX_PATH - 1;
                memcpy(desc->path, line + 7, len);
                desc->path[len] = '\0';
            } else if (strncmp(line, "NEXT:", 5) == 0) {
                block = parse_uint32(line + 5);
            }
            line = *end ? end + 1 : end;
        }
        if (desc->part_count == MINIMAFS_FOLDER_MAX_PARTS) break;
        for (uint32_t i = 0; block && i < desc->part_count; i++)
            if (desc->parts[i] == block) block = 0;      /* damaged: a loop */
    }
    return true;
}

/* Looks for a name in one block of a folder. *next: the block after it, or 0. */
static bool folder_block_find(const char* text, const char* name, size_t len, minimafs_dir_entry_t* out, uint32_t* next) {
    *next = 0;
    for (const char* line = text; *line; ) {
        const char* end = line_end_of(line);
        bool is_dir;
        if (strncmp(line, "NEXT:", 5) == 0) {
            *next = parse_uint32(line + 5);
        } else if ((size_t)(end - line) > 6 + len && line[6 + len] == ',' &&
                   strncmp(line, "ENTRY:", 6) == 0 && strncmp(line + 6, name, len) == 0 &&
                   entry_name_end(line, end, &is_dir) == line + 6 + len) {
            return parse_folder_entry_line(line, end, out);
        }
        line = *end ? end + 1 : end;
    }
    return false;
}

/* Makes the index of the folder that starts at `first`, or NULL. */
static folder_index_t* folder_index_make(minimafs_drive_t* drive, uint32_t first) {
    uint32_t names = 0;
    folder_index_t* x = &g_folder_index[0];
    for (uint32_t i = 0; i < FOLDER_INDEX_SLOTS; i++) {
        folder_index_t* o = &g_folder_index[i];
        if (!o->block) { x = o; break; }
        if (g_folder_cache_clock - o->used_at > g_folder_cache_clock - x->used_at) x = o;
    }
    folder_index_drop(x);
    for (int pass = 0; pass < 2; pass++) {      /* counts, then fills in */
        if (pass) {
            x->mask = 64;
            while (x->mask < names * 2) x->mask *= 2;
            x->names = (folder_index_name_t*)alloc(x->mask-- * sizeof(*x->names));
            if (!x->names) return NULL;
        }
        uint32_t block = first;
        for (uint32_t parts = 0; block && parts < MINIMAFS_FOLDER_MAX_PARTS; parts++) {
            const char* text = folder_text(drive, block);
            uint32_t next = 0;
            if (!text) { folder_index_drop(x); return NULL; }
            if (parts && strncmp(text, "FOLDER:", 7) != 0) break;
            for (const char* line = text; *line; ) {
                const char* end = line_end_of(line);
                const char* name_end;
                bool is_dir;
                if (strncmp(line, "NEXT:", 5) == 0) {
                    next = parse_uint32(line + 5);
                } else if (strncmp(line, "ENTRY:", 6) == 0 && !pass) {
                    names++;
                } else if (strncmp(line, "ENTRY:", 6) == 0 && (name_end = entry_name_end(line, end, &is_dir)) != NULL) {
                    uint32_t h = name_hash(line + 6, (size_t)(name_end - line - 6)), i = h & x->mask;
                    while (x->names[i].block) i = (i + 1) & x->mask;
                    x->names[i] = (folder_index_name_t){ h, block };
                }
                line = *end ? end + 1 : end;
            }
            block = next;
        }
    }
    x->drive = drive->drive_number;
    x->block = first;
    x->used_at = ++g_folder_cache_clock;
    return x;
}

/* Finds a name in the folder that starts at `block`. */
static bool folder_find(minimafs_drive_t* drive, uint32_t block, const char* name, size_t len, minimafs_dir_entry_t* out) {
    uint32_t first = block, next;
    folder_index_t* x = folder_indexed(drive->drive_number, first);
    for (uint32_t parts = 0; !x && block && parts < MINIMAFS_FOLDER_MAX_PARTS; parts++, block = next) {
        if (parts == FOLDER_INDEX_FROM && (x = folder_index_make(drive, first)) != NULL) break;
        const char* text = folder_text(drive, block);
        if (!text || (parts && strncmp(text, "FOLDER:", 7) != 0)) return false;
        if (folder_block_find(text, name, len, out, &next)) return true;
    }
    if (!x) return false;
    uint32_t h = name_hash(name, len);
    for (uint32_t i = h & x->mask; x->names[i].block; i = (i + 1) & x->mask) {
        if (x->names[i].hash != h) continue;
        const char* text = folder_text(drive, x->names[i].block);
        if (!text) return false;
        if (folder_block_find(text, name, len, out, &next)) return true;
    }
    return false;
}

/* What `path` on this drive is; "/" is a folder too. */
static bool folder_lookup(minimafs_drive_t* drive, const char* path, minimafs_dir_entry_t* out) {
    memset(out, 0, sizeof(*out));
    out->type = MINIMAFS_TYPE_DIR;
    out->block_offset = drive->storage_desc.root_block;
    out->block_count = 1;

    for (;;) {
        while (*path == '/') path++;
        if (!*path) return true;
        size_t len = 0;
        while (path[len] && path[len] != '/') len++;
        if (out->type != MINIMAFS_TYPE_DIR || len >= MINIMAFS_MAX_ENTRY_NAME) return false;
        if (!folder_find(drive, out->block_offset, path, len, out)) return false;
        path += len;
    }
}

static bool folder_read(minimafs_drive_t* drive, const char* path, minimafs_folder_desc_t* desc) {
    minimafs_dir_entry_t e;
    if (!folder_lookup(drive, path, &e) || e.type != MINIMAFS_TYPE_DIR) return false;
    if (!folder_read_at(drive, e.block_offset, desc)) return false;
    if (desc->path[0] == '\0') {
        strncpy(desc->path, path, sizeof(desc->path) - 1);
        desc->path[sizeof(desc->path) - 1] = '\0';
    }
    return true;
}

/* Writes the folder back. Blocks that a longer folder needs are taken here and
 * those it no longer needs are given back. New blocks go to the disk before
 * the block that points at them, and a removal closes up from the front: a
 * crash in between can leave an entry twice, but never loses one. */
static bool folder_write(minimafs_drive_t* drive, minimafs_folder_desc_t* desc) {
    if (desc->block_offset == 0) return false;
    if (desc->entry_count > MINIMAFS_MAX_ROOT_ENTRIES) {
        serial_write_str("ERROR: folder.desc entry limit exceeded\n");
        return false;
    }
    if (desc->part_count == 0) {
        if (!folder_desc_room(desc, 0, 1)) return false;
        desc->parts[0] = desc->block_offset;
        desc->part_count = 1;
    }

    /* Room for entries in a block, after its own lines. */
    size_t room = MINIMAFS_BLOCK_SIZE - 64 - strlen(desc->path);
    /* first[p]: the first entry of block p, and after the last block the number of entries. */
    uint32_t few[16], first_room = 16;
    uint32_t* first = few;
    bool ok = false;
    char line[MINIMAFS_MAX_ENTRY_NAME + 64];
    uint32_t parts = 1, old_parts = desc->part_count;
    size_t used = 0;
    first[0] = 0;
#define ENTRY_LINE(e) sprintf(line, "ENTRY:%s,%s,BLOCK:%u,COUNT:%u,HIDDEN:%u\n", (e)->name, \
        (e)->type == MINIMAFS_TYPE_DIR ? "DIR" : "FILE", (e)->block_offset, (e)->block_count, (e)->hidden ? 1 : 0)
    for (uint32_t i = 0; i < desc->entry_count; i++) {
        size_t len = (size_t)ENTRY_LINE(&desc->entries[i]);
        if (used + len > room) {
            if (parts == MINIMAFS_FOLDER_MAX_PARTS) {
                serial_write_str("ERROR: folder.desc too large\n");
                goto done;
            }
            if (parts + 1 == first_room) {
                uint32_t* more = (uint32_t*)alloc_unzeroed(first_room * 2 * sizeof(*more));
                if (!more) goto done;
                memcpy(more, first, first_room * sizeof(*more));
                if (first != few) free_mem(first);
                first = more;
                first_room *= 2;
            }
            first[parts++] = i;
            used = 0;
        }
        used += len;
    }
    first[parts] = desc->entry_count;
    if (!folder_desc_room(desc, 0, parts)) goto done;

    for (uint32_t p = old_parts; p < parts; p++) {
        desc->parts[p] = block_alloc(drive->drive_number);
        if (desc->parts[p] == 0xFFFFFFFF) {
            while (p-- > old_parts) block_free_run(drive->drive_number, desc->parts[p], 1);
            serial_write_str("MinimaFS: No free blocks\n");
            goto done;
        }
    }

    folder_index_t* x = folder_indexed(drive->drive_number, desc->block_offset);
    if (x) folder_index_drop(x);
    ok = true;
    MFS_LOCK(g_folder_block_buffer_lock);
    char* buffer = g_folder_block_buffer;
    for (uint32_t n = 0; n < parts && ok; n++) {
        /* The new ones, then the others from the front. */
        uint32_t fresh = parts > old_parts ? parts - old_parts : 0;
        uint32_t p = n < fresh ? old_parts + n : n - fresh;
        memset(buffer, 0, MINIMAFS_BLOCK_SIZE);
        char* ptr = buffer;
        ptr += sprintf(ptr, "FOLDER:%s\nENTRIES:%u\n", desc->path, (uint32_t)(first[p + 1] - first[p]));
        if (p) ptr += sprintf(ptr, "PART:%u\n", p);
        if (p + 1 < parts) ptr += sprintf(ptr, "NEXT:%u\n", desc->parts[p + 1]);
        for (uint32_t i = first[p]; i < first[p + 1]; i++) {
            int len = ENTRY_LINE(&desc->entries[i]);
            memcpy(ptr, line, (size_t)len);
            ptr += len;
        }
        sprintf(ptr, "@END\n");
        ok = folder_store_text(drive, desc->parts[p], buffer);
    }
#undef ENTRY_LINE
    MFS_UNLOCK(g_folder_block_buffer_lock);

    /* After a failed write the disk may still point at any of them. */
    if (!ok) goto done;
    for (uint32_t p = parts; p < old_parts; p++) {
        folder_forget(drive->drive_number, desc->parts[p]);
        block_free_run(drive->drive_number, desc->parts[p], 1);
    }
    desc->part_count = parts;
    done:
    if (first != few) free_mem(first);
    return ok;
}

/* Takes entry `idx` out of a desc. */
static void folder_drop(minimafs_folder_desc_t* desc, uint32_t idx) {
    desc->entry_count--;
    memmove(&desc->entries[idx], &desc->entries[idx + 1],
            (desc->entry_count - idx) * sizeof(desc->entries[0]));
}

bool minimafs_read_folder_desc(minimafs_drive_t* drive, const char* path,
                               minimafs_folder_desc_t* desc) {
    if (!drive || !desc || !path) return false;
    MFS_LOCK(g_folder_lock);
    bool ok = folder_read(drive, path, desc);
    MFS_UNLOCK(g_folder_lock);
    return ok;
}

bool minimafs_write_folder_desc(minimafs_drive_t* drive, minimafs_folder_desc_t* desc) {
    if (!drive || !desc) return false;
    MFS_LOCK(g_folder_lock);
    bool ok = folder_write(drive, desc);
    MFS_UNLOCK(g_folder_lock);
    return ok;
}

static bool minimafs_lookup(minimafs_drive_t* drive, const char* path, minimafs_dir_entry_t* out) {
    MFS_LOCK(g_folder_lock);
    bool ok = folder_lookup(drive, path, out);
    MFS_UNLOCK(g_folder_lock);
    return ok;
}

/* ================================================================
 * SCAN DIRECTORY  (recursive – must heap-allocate desc)
 * ================================================================ */

static uint32_t minimafs_calc_file_block_count(minimafs_drive_t* drive,
                                               uint32_t block_offset) {
    char* buf = (char*)alloc_unzeroed(MINIMAFS_BLOCK_SIZE + 1);
    if (!buf) return 1;
    if (!minimafs_read_blocks(drive, block_offset, 1, buf)) { free_mem(buf); return 1; }
    buf[MINIMAFS_BLOCK_SIZE] = '\0';

    /* HEAP — this struct is ~2.5KB; this function is called from inside
     * the recursive minimafs_scan_directory(), so a stack copy here
     * would multiply by recursion (directory nesting) depth. */
    minimafs_file_metadata_t* meta = minimafs_acquire_file_metadata();
    if (!meta) { free_mem(buf); return 1; }

    minimafs_parse_file_header(buf, meta);
    free_mem(buf);

    uint32_t file_len = meta->file_length;
    if (file_len == 0) file_len = MINIMAFS_BLOCK_SIZE;
    uint32_t aligned = ((file_len + MINIMAFS_BLOCK_SIZE - 1) / MINIMAFS_BLOCK_SIZE)
    * MINIMAFS_BLOCK_SIZE;
    uint32_t blocks = aligned / MINIMAFS_BLOCK_SIZE;

    minimafs_release_file_metadata(meta);
    return blocks;
                                               }

void minimafs_scan_directory(minimafs_drive_t* drive, uint32_t block) {
    /* Heap-allocate to avoid recursive stack explosion */
    minimafs_folder_desc_t* desc = minimafs_folder_desc_new();
    if (!desc) return;

    MFS_LOCK(g_folder_lock);
    bool ok = folder_read_at(drive, block, desc);
    MFS_UNLOCK(g_folder_lock);
    if (!ok) { minimafs_folder_desc_free(desc); return; }

    for (uint32_t i = 1; i < desc->part_count; i++)
        block_alloc_mark_used(drive->drive_number, desc->parts[i], 1);

    /* Collect subdir blocks before freeing desc (avoids recursive depth
     * being multiplied by the desc size). */
    uint32_t dirs = 0;
    for (uint32_t i = 0; i < desc->entry_count; i++) {
        minimafs_dir_entry_t* e = &desc->entries[i];
        uint32_t blocks_to_mark = e->block_count;
        if (blocks_to_mark == 0) {
            blocks_to_mark = (e->type == MINIMAFS_TYPE_DIR) ? 1
                : minimafs_calc_file_block_count(drive, e->block_offset);
        }
        block_alloc_mark_used(drive->drive_number, e->block_offset, blocks_to_mark);
        if (e->type == MINIMAFS_TYPE_DIR) dirs++;
    }

    uint32_t* subdir_blocks = dirs ? (uint32_t*)alloc_unzeroed(dirs * sizeof(uint32_t)) : NULL;
    if (dirs && !subdir_blocks) {
        serial_write_str("MinimaFS: OOM scanning a folder\n");
        dirs = 0;
    }
    for (uint32_t i = 0, n = 0; n < dirs; i++)
        if (desc->entries[i].type == MINIMAFS_TYPE_DIR) subdir_blocks[n++] = desc->entries[i].block_offset;

    minimafs_folder_desc_free(desc);   /* free before recursing */

    for (uint32_t i = 0; i < dirs; i++)
        minimafs_scan_directory(drive, subdir_blocks[i]);
    if (subdir_blocks) free_mem(subdir_blocks);
}

/* ================================================================
 * PATH HELPERS
 * ================================================================ */

/* `parent` has room for a path, `name` for MINIMAFS_MAX_FILENAME; a longer name
 * is cut, which leaves it longer than any that exists. */
static void minimafs_split_local_path(const char* local_path, char* parent, char* name) {
    const char* last_slash = strrchr(local_path, '/');
    size_t parent_len = last_slash ? (size_t)(last_slash - local_path) : 0;
    memcpy(parent, local_path, parent_len);
    parent[parent_len] = '\0';
    strncpy(name, last_slash ? last_slash + 1 : local_path, MINIMAFS_MAX_FILENAME - 1);
    name[MINIMAFS_MAX_FILENAME - 1] = '\0';
}

static bool minimafs_find_entry_in_folder(minimafs_folder_desc_t* desc,
                                          const char* name, uint32_t* index) {
    if (!desc || !name) return false;
    for (uint32_t i = 0; i < desc->entry_count; i++) {
        if (strcmp(desc->entries[i].name, name) == 0) {
            if (index) *index = i;
            return true;
        }
    }
    return false;
}

/* ================================================================
 * STORING A FILE
 * ================================================================ */

/* A name that a folder entry can hold. */
static bool minimafs_name_ok(const char* name) {
    size_t len = strlen(name);
    if (len == 0 || len >= MINIMAFS_MAX_ENTRY_NAME || strchr(name, '\n')) return false;
    return strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

typedef enum {
    STORE_NEW,          // the name must be free
    STORE_EXISTING,     // the file must (still) be there
    STORE_ANY
} minimafs_store_mode_t;

/*
 * Writes a whole file (metadata + seg1 + seg2) and its folder entry.
 *
 * The new contents go to blocks of their own; only when they are on the disk
 * does the folder entry point at them, and only then are the old blocks free.
 * A crash or a full disk in the middle leaves the old file as it was. When
 * there is no room for both, the old blocks are overwritten in place.
 */
static bool minimafs_store_file(minimafs_drive_t* drive, const char* local_path,
                                minimafs_file_metadata_t* metadata,
                                const void* seg1, uint32_t seg1_len,
                                const void* seg2, uint32_t seg2_len,
                                minimafs_store_mode_t mode) {
    if (!drive || !metadata) return false;

    bool result = false, own_blocks = false;
    static const uint8_t footer[5] = {'@','E','N','D','\n'};
    uint32_t footer_size = sizeof(footer), header_size = 0;
    uint32_t start_block = 0, block_count = 0;
    minimafs_dir_entry_t old = {0};
    char* header = NULL;
    uint8_t* chunk_buf = NULL;
    minimafs_folder_desc_t* pd = NULL;
    char* parent = (char*)alloc_unzeroed(2 * MINIMAFS_MAX_PATH);
    char* filename = parent ? parent + MINIMAFS_MAX_PATH : NULL;
    if (!parent) goto cleanup;

    minimafs_split_local_path(local_path, parent, filename);
    if (!minimafs_name_ok(filename)) goto cleanup;

    if ((uint64_t)seg1_len + seg2_len > 0xFFFF0000u) goto cleanup;
    uint32_t data_size = seg1_len + seg2_len;
    metadata->data_length = data_size;

    /* The header holds the length, which counts the header: three passes
     * until it settles. */
    for (int i = 0; i < 3; i++) {
        if (header) free_mem(header);
        metadata->file_length = header_size + data_size + footer_size;
        header = minimafs_generate_file_header(metadata, &header_size);
        if (!header) goto cleanup;
    }

    uint32_t total_size = header_size + data_size + footer_size;
    block_count = (uint32_t)(((uint64_t)total_size + MINIMAFS_BLOCK_SIZE - 1) / MINIMAFS_BLOCK_SIZE);

    start_block = block_alloc_run(drive->drive_number, block_count);
    if (start_block != 0xFFFFFFFF) {
        own_blocks = true;
    } else {
        if (mode == STORE_NEW || !minimafs_lookup(drive, local_path, &old) ||
            old.type == MINIMAFS_TYPE_DIR || old.block_count < block_count) {
            serial_write_str("MinimaFS: disk full\n");
            goto cleanup;
        }
        start_block = old.block_offset;
    }

    const uint32_t MAX_CHUNK = 16;      /* 64 KB */
    uint32_t chunk_blocks = block_count < MAX_CHUNK ? block_count : MAX_CHUNK;
    chunk_buf = (uint8_t*)alloc_unzeroed(MINIMAFS_BLOCK_SIZE * chunk_blocks);
    if (!chunk_buf) {
        serial_write_str("MinimaFS: OOM writing a file\n");
        goto cleanup;
    }
    for (uint32_t i = 0; i < block_count; ) {
        uint32_t chunk = block_count - i < chunk_blocks ? block_count - i : chunk_blocks;
        uint32_t at = i * MINIMAFS_BLOCK_SIZE, bytes = chunk * MINIMAFS_BLOCK_SIZE;
        if (i + chunk == block_count) memset(chunk_buf, 0, bytes);
        minimafs_copy_segment(chunk_buf, at, bytes, (const uint8_t*)header, header_size, 0);
        minimafs_copy_segment(chunk_buf, at, bytes, (const uint8_t*)seg1, seg1_len, header_size);
        minimafs_copy_segment(chunk_buf, at, bytes, (const uint8_t*)seg2, seg2_len, header_size + seg1_len);
        minimafs_copy_segment(chunk_buf, at, bytes, footer, footer_size, header_size + data_size);
        if (!minimafs_write_blocks(drive, start_block + i, chunk, chunk_buf)) goto cleanup;
        i += chunk;
    }

    pd = minimafs_folder_desc_new();
    if (!pd) goto cleanup;

    old.block_count = 0;
    MFS_LOCK(g_folder_lock);
    if (folder_read(drive, parent, pd)) {
        uint32_t idx = 0;
        bool exists = minimafs_find_entry_in_folder(pd, filename, &idx);
        minimafs_dir_entry_t* added = !exists && mode != STORE_EXISTING ? folder_desc_add(pd) : NULL;
        bool ok = exists ? mode != STORE_NEW && pd->entries[idx].type != MINIMAFS_TYPE_DIR : added != NULL;
        if (ok && exists) {
            old = pd->entries[idx];
        } else if (ok) {
            idx = pd->entry_count - 1;
            strcpy(added->name, filename);
            added->type = MINIMAFS_TYPE_FILE;
        } else if (!exists && mode != STORE_EXISTING) {
            serial_write_str("ERROR: Parent folder full\n");
        }
        if (ok) {
            pd->entries[idx].block_offset = start_block;
            pd->entries[idx].block_count  = block_count;
            pd->entries[idx].hidden       = metadata->hidden;
            result = folder_write(drive, pd);
        }
    }
    MFS_UNLOCK(g_folder_lock);

    if (result) {
        metadata->block_offset = start_block;
        metadata->block_count  = block_count;
        if (old.block_count && old.block_offset != start_block)
            block_free_run(drive->drive_number, old.block_offset, old.block_count);
        else if (old.block_count > block_count)
            block_free_run(drive->drive_number, start_block + block_count, old.block_count - block_count);
        own_blocks = false;
        minimafs_refresh_storage_desc(drive);
    }

    cleanup:
    if (own_blocks) block_free_run(drive->drive_number, start_block, block_count);
    if (pd)         minimafs_folder_desc_free(pd);
    if (chunk_buf)  free_mem(chunk_buf);
    if (header)     free_mem(header);
    if (parent)     free_mem(parent);
    return result;
}

/* ================================================================
 * FILE OPERATIONS  (all folder_desc on heap)
 * ================================================================ */

#define MINIMAFS_STREAMING_THRESHOLD (16 * 1024)
#define MINIMAFS_STREAM_BLOCKS       16      /* read at once: 64 KB */

#define MINIMAFS_PATH_SCRATCH_SLOTS 8
#define MINIMAFS_PATH_SCRATCH_SIZE (MINIMAFS_MAX_PATH + MINIMAFS_MAX_FILENAME + MINIMAFS_MAX_PATH)
static char g_path_scratch[MINIMAFS_PATH_SCRATCH_SLOTS][MINIMAFS_PATH_SCRATCH_SIZE];
static volatile uint32_t g_path_scratch_used;
static volatile int g_path_scratch_lock;
static uint64_t g_path_scratch_lock_irq;

static char* minimafs_acquire_path_scratch(void) {
    for (;;) {
        MFS_LOCK(g_path_scratch_lock);
        for (uint32_t i = 0; i < MINIMAFS_PATH_SCRATCH_SLOTS; i++) {
            uint32_t bit = 1u << i;
            if (!(g_path_scratch_used & bit)) {
                g_path_scratch_used |= bit;
                MFS_UNLOCK(g_path_scratch_lock);
                return g_path_scratch[i];
            }
        }
        MFS_UNLOCK(g_path_scratch_lock);
    }
}

static void minimafs_release_path_scratch(char* storage) {
    for (uint32_t i = 0; i < MINIMAFS_PATH_SCRATCH_SLOTS; i++) {
        if (storage == g_path_scratch[i]) {
            MFS_LOCK(g_path_scratch_lock);
            g_path_scratch_used &= ~(1u << i);
            MFS_UNLOCK(g_path_scratch_lock);
            return;
        }
    }
}

bool minimafs_create_file(const char* path, const char* filetype,
                          const char* fileformat) {
    bool result = false;
    uint8_t drive_num = 0;
    minimafs_drive_t* drive = NULL;
    minimafs_dir_entry_t existing;

    /* Not on the stack: the paths and the metadata are ~5KB together. */
    char* path_storage = (char*)alloc_unzeroed(2 * MINIMAFS_MAX_PATH + MINIMAFS_MAX_FILENAME);
    char* local_path = path_storage;
    char* filename = path_storage ? local_path + MINIMAFS_MAX_PATH : NULL;
    char* parent = filename ? filename + MINIMAFS_MAX_FILENAME : NULL;
    minimafs_file_metadata_t* metadata = minimafs_acquire_file_metadata();
    if (!path_storage || !metadata) goto cleanup;

    if (!minimafs_parse_path(path, &drive_num, local_path)) goto cleanup;
    drive = get_drive(drive_num);
    if (!drive || !drive->mounted) goto cleanup;
    if (minimafs_lookup(drive, local_path, &existing)) goto cleanup;
    minimafs_split_local_path(local_path, parent, filename);

    strncpy(metadata->filename,      filename,   sizeof(metadata->filename)      - 1);
    strncpy(metadata->filetype,      filetype,   sizeof(metadata->filetype)      - 1);
    strncpy(metadata->fileformat,    fileformat, sizeof(metadata->fileformat)    - 1);
    strncpy(metadata->parent_folder, parent,     sizeof(metadata->parent_folder) - 1);
    minimafs_get_datetime(metadata->created_date, sizeof(metadata->created_date));
    minimafs_get_datetime(metadata->last_changed, sizeof(metadata->last_changed));

    result = minimafs_store_file(drive, local_path, metadata, NULL, 0, NULL, 0, STORE_NEW);

    cleanup:
    if (metadata) minimafs_release_file_metadata(metadata);
    if (path_storage) free_mem(path_storage);
    return result;
}

minimafs_file_handle_t* minimafs_open(const char* path, bool read_only) {
    minimafs_file_handle_t* handle = NULL;

    /* HEAP — local_path/parent (1KB each) plus a metadata struct
     * (~2.5KB) used to coexist on the stack in this function and
     * blew the 4KB kernel stack. All moved to heap. */
    char* path_storage = minimafs_acquire_path_scratch();
    char* local_path = path_storage;
    char* filename = path_storage ? local_path + MINIMAFS_MAX_PATH : NULL;
    char* parent = filename ? filename + MINIMAFS_MAX_FILENAME : NULL;
    uint8_t* first_block = NULL;
    bool first_block_locked = false;
    minimafs_file_metadata_t* meta = NULL;

    uint8_t drive_num = 0;
    minimafs_drive_t* drive = NULL;
    minimafs_dir_entry_t entry;
    uint32_t total_size = 0;
    uint32_t data_offset = 0;
    uint32_t data_length = 0;

    if (!local_path || !filename || !parent) {
        serial_write_str("MinimaFS: OOM in minimafs_open (paths)\n");
        goto fail;
    }

    if (!minimafs_parse_path(path, &drive_num, local_path) ) {
        goto fail;
    }

    drive = get_drive(drive_num);
    if (!drive || !drive->mounted) {
        serial_write_str("MinimaFS: Drive not mounted\n");
        goto fail;
    }

    minimafs_split_local_path(local_path, parent, filename);

    /* Nothing is logged for a file that isn't there: programs look for files in
     * several places, and the serial port takes milliseconds for a line. */
    if (!minimafs_lookup(drive, local_path, &entry)) {
        if (read_only || !minimafs_create_file(path, "binary", "bin")) goto fail;
        if (!minimafs_lookup(drive, local_path, &entry)) goto fail;
    }

    if (entry.type == MINIMAFS_TYPE_DIR) {
        goto fail;
    }

    handle = minimafs_acquire_file_handle();
    if (!handle) {
        serial_write_str("MinimaFS: open failed allocating file handle\n");
        goto fail;
    }

    handle->open          = true;
    handle->drive_number  = drive_num;
    strncpy(handle->path, path, sizeof(handle->path) - 1);
    handle->read_only     = read_only;
    handle->position      = 0;
    handle->modified      = false;

    handle->file_block_offset     = entry.block_offset;
    handle->file_block_count      = entry.block_count;
    handle->data_offset_in_blocks = 0;
    handle->stream_cache          = NULL;
    handle->cached_block_index    = 0;
    handle->cached_blocks         = 0;
    handle->use_streaming         = false;

    total_size = entry.block_count * MINIMAFS_BLOCK_SIZE;

    if (total_size == 0) {
        memset(&handle->metadata, 0, sizeof(handle->metadata));
        handle->data      = NULL;
        handle->data_size = 0;
        goto done;
    }

    /* Read first block for header. One byte more than a block, kept 0:
     * the header parser and the @DATA@ search below treat the block as a
     * string, and a block without a NUL (binary data, a damaged header)
     * would send them past the end of the buffer. */
    first_block = (uint8_t*)alloc_unzeroed(MINIMAFS_BLOCK_SIZE + 1);
    if (!first_block) {
        MFS_LOCK(g_folder_block_buffer_lock);
        first_block = (uint8_t*)g_folder_block_buffer;
        first_block_locked = true;
    }
    first_block[MINIMAFS_BLOCK_SIZE] = 0;

    if (!minimafs_read_blocks(drive, entry.block_offset, 1, first_block)) {
        serial_write_str("MinimaFS: open failed reading file header block ");
        serial_write_dec(entry.block_offset);
        serial_write_str("\n");
        if (first_block_locked)
            MFS_UNLOCK(g_folder_block_buffer_lock);
        else
            free_mem(first_block);
        minimafs_release_file_handle(handle); handle = NULL; goto fail;
    }

    meta = minimafs_acquire_file_metadata();
    if (!meta) {
        serial_write_str("MinimaFS: open failed allocating file metadata\n");
        if (first_block_locked)
            MFS_UNLOCK(g_folder_block_buffer_lock);
        else
            free_mem(first_block);
        minimafs_release_file_handle(handle); handle = NULL; goto fail;
    }

    minimafs_parse_file_header((const char*)first_block, meta);
    /* The folder entry is the source of truth for the name and parent: a
     * rename only edits folder.desc and never rewrites the file header, so
     * the header's @FILENAME/@PARENTFOLDER can be stale. The next
     * write-back stores these corrected values. */
    strncpy(meta->filename, filename, sizeof(meta->filename) - 1);
    meta->filename[sizeof(meta->filename) - 1] = '\0';
    strncpy(meta->parent_folder, parent, sizeof(meta->parent_folder) - 1);
    meta->parent_folder[sizeof(meta->parent_folder) - 1] = '\0';
    meta->block_offset = entry.block_offset;
    meta->block_count  = entry.block_count;

    {
        const char* data_marker = strstr((const char*)first_block, "@DATA@\n");
        data_offset = data_marker ?
        (uint32_t)(data_marker - (const char*)first_block) + 7 : 0;
    }
    data_length = meta->data_length;

    if (data_length == 0 && meta->file_length > data_offset + 5)
        data_length = meta->file_length - data_offset - 5;
    if (data_offset + data_length > total_size) {
        data_length = (total_size > data_offset) ? total_size - data_offset : 0;
    }

    handle->metadata              = *meta;
    handle->data_offset_in_blocks = data_offset;
    handle->data_size             = data_length;

    minimafs_release_file_metadata(meta); meta = NULL;
    if (first_block_locked)
        MFS_UNLOCK(g_folder_block_buffer_lock);
    else
        free_mem(first_block);
    first_block = NULL;
    first_block_locked = false;

    /* Only read-only handles stream: a writable one keeps the whole file
     * in memory, because minimafs_write edits handle->data in place and
     * minimafs_close writes it back. */
    if (read_only && data_length > MINIMAFS_STREAMING_THRESHOLD) {
        handle->use_streaming = true;
        handle->data          = NULL;
        handle->stream_cache  = (uint8_t*)alloc_unzeroed(MINIMAFS_STREAM_BLOCKS * MINIMAFS_BLOCK_SIZE);
        if (!handle->stream_cache) {
            handle->use_streaming = false;
            goto full_load;
        }
        goto done;
    }

    full_load:
    handle->use_streaming = false;
    handle->data          = NULL;

    if (data_length > 0) {
        uint8_t* raw = (uint8_t*)alloc_unzeroed(total_size);
        bool raw_locked = false;
        if (!raw && total_size <= MINIMAFS_BLOCK_SIZE) {
            MFS_LOCK(g_folder_block_buffer_lock);
            raw = (uint8_t*)g_folder_block_buffer;
            raw_locked = true;
        }
        if (!raw) {
            handle->use_streaming = true;
            handle->data = NULL;
            handle->stream_cache = (uint8_t*)alloc_unzeroed(MINIMAFS_STREAM_BLOCKS * MINIMAFS_BLOCK_SIZE);
            if (handle->stream_cache)
                goto done;
            handle->use_streaming = false;
            serial_write_str("MinimaFS: open failed allocating file data\n");
            minimafs_release_file_handle(handle);
            handle = NULL;
            goto fail;
        }

        if (!minimafs_read_blocks(drive, entry.block_offset, entry.block_count, raw)) {
            serial_write_str("MinimaFS: open failed reading file data blocks\n");
            if (raw_locked)
                MFS_UNLOCK(g_folder_block_buffer_lock);
            else
                free_mem(raw);
            minimafs_release_file_handle(handle); handle = NULL; goto fail;
        }

        if (data_length <= sizeof(handle->inline_data)) {
            handle->data = handle->inline_data;
            handle->data_capacity = sizeof(handle->inline_data);
            memcpy(handle->data, raw + data_offset, data_length);
            if (raw_locked)
                MFS_UNLOCK(g_folder_block_buffer_lock);
            else
                free_mem(raw);
        } else if (raw_locked) {
            handle->data = (uint8_t*)alloc_unzeroed(data_length);
            if (handle->data) memcpy(handle->data, raw + data_offset, data_length);
            MFS_UNLOCK(g_folder_block_buffer_lock);
            if (!handle->data) {
                minimafs_release_file_handle(handle);
                handle = NULL;
                goto fail;
            }
            handle->data_capacity = data_length;
        } else {
            /* Keep the buffer it was read into. */
            memmove(raw, raw + data_offset, data_length);
            handle->data = raw;
            handle->data_capacity = total_size;
        }
    }

    done:
    fail:
    if (first_block) {
        if (first_block_locked)
            MFS_UNLOCK(g_folder_block_buffer_lock);
        else
            free_mem(first_block);
    }
    if (meta)         minimafs_release_file_metadata(meta);
    if (path_storage) minimafs_release_path_scratch(path_storage);
    return handle;
}

bool minimafs_close(minimafs_file_handle_t* handle) {
    if (!handle) return false;
    bool ok = true;

    if (handle->modified && !handle->read_only) {
        minimafs_drive_t* drive = get_drive(handle->drive_number);
        char* local_path = (char*)alloc_unzeroed(MINIMAFS_MAX_PATH);
        uint8_t dn;
        /* A file that was deleted or renamed meanwhile stays that way. */
        if (!drive || !drive->mounted || !local_path ||
            !minimafs_parse_path(handle->path, &dn, local_path) ||
            !minimafs_store_file(drive, local_path, &handle->metadata,
                                 handle->data, handle->data_size, NULL, 0, STORE_EXISTING)) {
            serial_write_str("MinimaFS: not saved: ");
            serial_write_str(handle->path);
            serial_write_str("\n");
            ok = false;
        }
        if (local_path) free_mem(local_path);
    }

    if (handle->data && handle->data != handle->inline_data)
        free_mem(handle->data);
    handle->data = NULL;
    if (handle->stream_cache) { free_mem(handle->stream_cache); handle->stream_cache = NULL; }
    handle->open = false;
    minimafs_release_file_handle(handle);
    return ok;
}

uint32_t minimafs_read(minimafs_file_handle_t* handle, void* buffer, uint32_t size) {
    if (!handle || !handle->open || !buffer) return 0;
    if (handle->position >= handle->data_size)  return 0;

    uint32_t available = handle->data_size - handle->position;
    uint32_t to_read   = (size < available) ? size : available;

    if (handle->use_streaming) {
        if (!handle->stream_cache) return 0;

        minimafs_drive_t* drive = get_drive(handle->drive_number);
        if (!drive || !drive->mounted) return 0;

        uint32_t bytes_read_total = 0;
        uint32_t remaining        = to_read;

        while (remaining > 0) {
            uint32_t file_offset    = handle->data_offset_in_blocks + handle->position;
            uint32_t block_index    = file_offset / MINIMAFS_BLOCK_SIZE;
            uint32_t offset_in_blk  = file_offset % MINIMAFS_BLOCK_SIZE;

            if (block_index >= handle->file_block_count) break;

            uint32_t cached_end = handle->cached_block_index + handle->cached_blocks;
            if (block_index < handle->cached_block_index || block_index >= cached_end) {
                /* As much as this call needs; ahead of it too when the file is
                 * being read from front to back. */
                uint32_t want = (offset_in_blk + remaining + MINIMAFS_BLOCK_SIZE - 1) / MINIMAFS_BLOCK_SIZE;
                if (want > MINIMAFS_STREAM_BLOCKS || block_index == cached_end) want = MINIMAFS_STREAM_BLOCKS;
                if (want > handle->file_block_count - block_index)
                    want = handle->file_block_count - block_index;
                handle->cached_blocks = 0;
                if (!minimafs_read_blocks(drive, handle->file_block_offset + block_index, want,
                                          handle->stream_cache)) break;
                handle->cached_block_index = block_index;
                handle->cached_blocks      = want;
                cached_end = block_index + want;
            }

            uint32_t avail_blk = (cached_end - block_index) * MINIMAFS_BLOCK_SIZE - offset_in_blk;
            uint32_t left      = handle->data_size - handle->position;
            uint32_t copy      = avail_blk;
            if (copy > remaining) copy = remaining;
            if (copy > left)      copy = left;

            memcpy((uint8_t*)buffer + bytes_read_total,
                   handle->stream_cache +
                   (block_index - handle->cached_block_index) * MINIMAFS_BLOCK_SIZE + offset_in_blk, copy);

            bytes_read_total  += copy;
            handle->position  += copy;
            remaining         -= copy;
        }
        return bytes_read_total;
    }

    /* Standard (in-memory) mode */
    if (!handle->data) return 0;
    memcpy(buffer, handle->data + handle->position, to_read);
    handle->position += to_read;
    return to_read;
}

/* Room for `needed` bytes. Grows by half as much again, so that writing a
 * file in small pieces does not copy it for every piece. */
static bool minimafs_reserve(minimafs_file_handle_t* handle, uint32_t needed) {
    if (!handle->data) {
        handle->data = handle->inline_data;
        handle->data_capacity = sizeof(handle->inline_data);
    }
    if (needed <= handle->data_capacity) return true;

    uint64_t room = (uint64_t)handle->data_capacity + handle->data_capacity / 2;
    if (room < 4096) room = 4096;
    if (room < needed) room = needed;
    if (room > 0xFFFF0000u) room = 0xFFFF0000u;
    uint8_t* bigger = (uint8_t*)alloc_unzeroed(room);
    if (!bigger && room > needed) {
        room = needed;
        bigger = (uint8_t*)alloc_unzeroed(room);
    }
    if (!bigger) {
        serial_write_str("MinimaFS: write data allocation failed\n");
        return false;
    }
    memcpy(bigger, handle->data, handle->data_size);
    if (handle->data != handle->inline_data) free_mem(handle->data);
    handle->data = bigger;
    handle->data_capacity = (uint32_t)room;
    return true;
}

bool minimafs_truncate(minimafs_file_handle_t* handle, uint32_t size) {
    if (!handle || !handle->open || handle->read_only || handle->use_streaming) return false;
    if (size > 0xFFFF0000u) return false;
    if (size == handle->data_size) return true;
    if (size > handle->data_size) {
        if (!minimafs_reserve(handle, size)) return false;
        memset(handle->data + handle->data_size, 0, size - handle->data_size);
    }
    handle->data_size = size;
    if (handle->position > size) handle->position = size;
    handle->modified = true;
    handle->metadata.data_length = size;
    minimafs_get_datetime(handle->metadata.last_changed, sizeof(handle->metadata.last_changed));
    return true;
}

uint32_t minimafs_write(minimafs_file_handle_t* handle, const void* buffer, uint32_t size) {
    if (!handle || !handle->open || handle->read_only || !buffer) {
        serial_write_str("MinimaFS: write rejected (handle=");
        serial_write_hex((uintptr_t)handle);
        serial_write_str(", open=");
        serial_write_dec(handle ? handle->open : 0);
        serial_write_str(", readonly=");
        serial_write_dec(handle ? handle->read_only : 0);
        serial_write_str(", buffer=");
        serial_write_hex((uintptr_t)buffer);
        serial_write_str(")\n");
        return 0;
    }

    /* A streamed handle has no data buffer to edit (open only falls back
     * to streaming a writable file when it cannot allocate the buffer). */
    if (handle->use_streaming) {
        serial_write_str("MinimaFS: write rejected, file too large to load\n");
        return 0;
    }

    if (size > 0xFFFF0000u - handle->position) return 0;
    uint32_t needed = handle->position + size;
    if (needed > handle->data_size) {
        if (!minimafs_reserve(handle, needed)) return 0;
        handle->data_size = needed;
    }

    memcpy(handle->data + handle->position, buffer, size);
    handle->position += size;
    handle->modified  = true;
    minimafs_get_datetime(handle->metadata.last_changed, sizeof(handle->metadata.last_changed));
    handle->metadata.data_length = handle->data_size;
    return size;
}

bool minimafs_seek(minimafs_file_handle_t* handle, uint32_t offset) {
    if (!handle) return false;
    if (offset > handle->data_size) offset = handle->data_size;
    handle->position = offset;
    return true;
}

/* The drive and the two halves of a path, for the calls that change a folder;
 * NULL when there is no such drive or the path is the root. `room` holds two
 * paths (the parent, then the name). */
static minimafs_drive_t* minimafs_split_path(const char* path, char* local_path, char* room) {
    uint8_t drive_num;
    if (!minimafs_parse_path(path, &drive_num, local_path)) return NULL;
    minimafs_drive_t* drive = get_drive(drive_num);
    if (!drive || !drive->mounted) return NULL;
    size_t len = strlen(local_path);
    while (len && local_path[len - 1] == '/') local_path[--len] = '\0';
    if (!len) return NULL;
    minimafs_split_local_path(local_path, room, room + MINIMAFS_MAX_PATH);
    return drive;
}

bool minimafs_delete_file(const char* path) {
    bool ok = false;
    minimafs_dir_entry_t entry = {0};
    char* storage = (char*)alloc_unzeroed(3 * MINIMAFS_MAX_PATH);
    minimafs_folder_desc_t* pd = minimafs_folder_desc_new();
    char* parent = storage ? storage + MINIMAFS_MAX_PATH : NULL;
    minimafs_drive_t* drive = storage && pd ? minimafs_split_path(path, storage, parent) : NULL;

    if (drive) {
        uint32_t idx = 0;
        MFS_LOCK(g_folder_lock);
        if (folder_read(drive, parent, pd) &&
            minimafs_find_entry_in_folder(pd, parent + MINIMAFS_MAX_PATH, &idx) &&
            pd->entries[idx].type != MINIMAFS_TYPE_DIR) {
            entry = pd->entries[idx];
            folder_drop(pd, idx);
            ok = folder_write(drive, pd);
        }
        MFS_UNLOCK(g_folder_lock);
        if (ok) {
            block_free_run(drive->drive_number, entry.block_offset, entry.block_count);
            minimafs_refresh_storage_desc(drive);
        }
    }

    if (pd) minimafs_folder_desc_free(pd);
    if (storage) free_mem(storage);
    return ok;
}

/* ================================================================
 * DIRECTORY OPERATIONS  (all folder_desc on heap)
 * ================================================================ */

bool minimafs_mkdir(const char* path) {
    bool ok = false;
    uint32_t block = 0xFFFFFFFF;
    char* storage = (char*)alloc_unzeroed(3 * MINIMAFS_MAX_PATH);
    minimafs_folder_desc_t* pd = minimafs_folder_desc_new();
    char* parent = storage ? storage + MINIMAFS_MAX_PATH : NULL;
    char* name = storage ? parent + MINIMAFS_MAX_PATH : NULL;
    minimafs_drive_t* drive = NULL;
    minimafs_dir_entry_t e;
    if (!storage || !pd) goto cleanup;

    drive = minimafs_split_path(path, storage, parent);
    if (!drive) {
        /* The root of a drive is there already. */
        ok = minimafs_is_dir(path);
        goto cleanup;
    }

    MFS_LOCK(g_folder_lock);
    if (folder_lookup(drive, storage, &e)) {
        ok = e.type == MINIMAFS_TYPE_DIR;
    } else if (minimafs_name_ok(name) && folder_lookup(drive, parent, &e) &&
               e.type == MINIMAFS_TYPE_DIR) {
        block = block_alloc(drive->drive_number);
        if (block == 0xFFFFFFFF) {
            serial_write_str("MinimaFS: No free blocks\n");
        } else {
            /* The empty folder first, then the entry that leads to it. */
            folder_desc_clear(pd);
            strcpy(pd->path, storage);
            pd->block_offset = block;
            minimafs_dir_entry_t* n = NULL;
            if (folder_write(drive, pd) && folder_read(drive, parent, pd) && (n = folder_desc_add(pd)) != NULL) {
                strcpy(n->name, name);
                n->type         = MINIMAFS_TYPE_DIR;
                n->block_offset = block;
                n->block_count  = 1;
                ok = folder_write(drive, pd);
            }
            if (!ok) {
                folder_forget(drive->drive_number, block);
                block_free_run(drive->drive_number, block, 1);
            }
        }
    }
    MFS_UNLOCK(g_folder_lock);
    if (ok && block != 0xFFFFFFFF) minimafs_refresh_storage_desc(drive);

    cleanup:
    if (pd) minimafs_folder_desc_free(pd);
    if (storage) free_mem(storage);
    return ok;
}

bool minimafs_rmdir(const char* path) {
    bool ok = false;
    char* storage = (char*)alloc_unzeroed(3 * MINIMAFS_MAX_PATH);
    minimafs_folder_desc_t* pd = minimafs_folder_desc_new();
    char* parent = storage ? storage + MINIMAFS_MAX_PATH : NULL;
    minimafs_drive_t* drive = storage && pd ? minimafs_split_path(path, storage, parent) : NULL;

    if (drive) {
        uint32_t idx = 0, block;
        MFS_LOCK(g_folder_lock);
        /* An empty folder is one block: folder_write gave the others back. */
        if (folder_read(drive, storage, pd) && pd->entry_count == 0 && pd->part_count <= 1 &&
            folder_read(drive, parent, pd) &&
            minimafs_find_entry_in_folder(pd, parent + MINIMAFS_MAX_PATH, &idx) &&
            pd->entries[idx].type == MINIMAFS_TYPE_DIR) {
            block = pd->entries[idx].block_offset;
            folder_drop(pd, idx);
            ok = folder_write(drive, pd);
            if (ok) {
                folder_forget(drive->drive_number, block);
                block_free_run(drive->drive_number, block, 1);
            }
        }
        MFS_UNLOCK(g_folder_lock);
        if (ok) minimafs_refresh_storage_desc(drive);
    }

    if (pd) minimafs_folder_desc_free(pd);
    if (storage) free_mem(storage);
    return ok;
}

/* ================================================================
 * STAT / RENAME
 * ================================================================ */

/* Normalize a local path in place: leading '/', no repeated or trailing
 * slashes. The root becomes "/". The buffer must have room for one extra
 * character. */
static void minimafs_normalize_local(char* p) {
    if (p[0] != '/') {
        size_t len = strlen(p);
        memmove(p + 1, p, len + 1);
        p[0] = '/';
    }
    char* w = p;
    const char* r = p;
    while (*r) {
        while (*r == '/') r++;
        if (!*r) break;
        *w++ = '/';
        while (*r && *r != '/') *w++ = *r++;
    }
    if (w == p) *w++ = '/';
    *w = '\0';
}

/* Parse "N:/..." into a mounted drive and a normalized local path.
 * 'local' must hold MINIMAFS_MAX_PATH bytes. Returns NULL on failure. */
static minimafs_drive_t* minimafs_resolve_path(const char* path, uint8_t* drive_num,
                                               char* local) {
    if (!path || !drive_num || !local) return NULL;
    if (strlen(path) >= MINIMAFS_MAX_PATH) return NULL;
    if (!minimafs_parse_path(path, drive_num, local)) return NULL;
    minimafs_drive_t* drive = get_drive(*drive_num);
    if (!drive || !drive->mounted) return NULL;
    minimafs_normalize_local(local);
    return drive;
}

bool minimafs_stat(const char* path, minimafs_stat_t* out) {
    if (!path || !out) return false;
    memset(out, 0, sizeof(*out));

    bool result = false;

    char* storage = (char*)alloc_unzeroed(MINIMAFS_MAX_PATH + 1);
    char* local_path = storage;
    uint8_t* first = NULL;
    bool first_locked = false;
    minimafs_file_metadata_t* meta = NULL;

    uint8_t drive_num = 0;
    minimafs_drive_t* drive = NULL;
    minimafs_dir_entry_t entry;
    bool header_ok = false;
    uint32_t data_offset = 0;
    uint64_t total_bytes = 0;
    uint64_t size = 0;

    if (!storage) {
        serial_write_str("MinimaFS: OOM in minimafs_stat\n");
        goto cleanup;
    }

    drive = minimafs_resolve_path(path, &drive_num, local_path);
    if (!drive) goto cleanup;

    /* Root */
    if (local_path[1] == '\0') {
        out->is_dir = true;
        result = true;
        goto cleanup;
    }

    if (!minimafs_lookup(drive, local_path, &entry)) goto cleanup;

    out->hidden = entry.hidden;

    if (entry.type == MINIMAFS_TYPE_DIR) {
        out->is_dir = true;
        result = true;
        goto cleanup;
    }

    /* The entry exists. A file with no blocks is empty. */
    if (entry.block_count == 0) {
        result = true;
        goto cleanup;
    }
    total_bytes = (uint64_t)entry.block_count * MINIMAFS_BLOCK_SIZE;

    /* A busy pool must not make an existing file look missing: fall back
     * to the heap (minimafs_release_file_metadata() frees either kind). */
    meta = minimafs_acquire_file_metadata();
    if (!meta) meta = (minimafs_file_metadata_t*)alloc(sizeof(*meta));
    if (!meta) goto cleanup;

    /* Read ONLY the first block of the file. */
    first = (uint8_t*)alloc_unzeroed(MINIMAFS_BLOCK_SIZE + 1);
    if (!first) {
        MFS_LOCK(g_folder_block_buffer_lock);
        first = (uint8_t*)g_folder_block_buffer;
        first_locked = true;
    }
    if (!minimafs_read_blocks(drive, entry.block_offset, 1, first)) goto cleanup;
    first[MINIMAFS_BLOCK_SIZE] = '\0';

    if (minimafs_parse_file_header((const char*)first, meta)) {
        const char* marker = strstr((const char*)first, "@DATA@\n");
        if (marker) {
            data_offset = (uint32_t)(marker - (const char*)first) + 7;
            header_ok = true;
        }
    }

    /* Release the block buffer before any fallback: minimafs_get_metadata()
     * goes through minimafs_open(), which may take the same lock. */
    if (first_locked)
        MFS_UNLOCK(g_folder_block_buffer_lock);
    else
        free_mem(first);
    first = NULL;
    first_locked = false;

    if (!header_ok) {
        /* Header does not fit in the first block (or is unreadable): let
         * the regular metadata path deal with it. If that fails too, the
         * entry still exists, so report it as an empty file. */
        data_offset = 0;
        if (!minimafs_get_metadata(path, meta))
            memset(meta, 0, sizeof(*meta));
    }

    size = meta->data_length;
    if (header_ok && size == 0 && meta->file_length > data_offset + 5)
        size = (uint64_t)meta->file_length - data_offset - 5;
    if ((uint64_t)data_offset + size > total_bytes)
        size = (total_bytes > data_offset) ? total_bytes - data_offset : 0;

    out->size     = size;
    out->runnable = meta->runnable;
    out->hidden   = out->hidden || meta->hidden;
    strncpy(out->created_date, meta->created_date, sizeof(out->created_date) - 1);
    strncpy(out->last_changed, meta->last_changed, sizeof(out->last_changed) - 1);
    result = true;

    cleanup:
    if (first) {
        if (first_locked)
            MFS_UNLOCK(g_folder_block_buffer_lock);
        else
            free_mem(first);
    }
    if (meta)    minimafs_release_file_metadata(meta);
    if (storage) free_mem(storage);
    if (!result) memset(out, 0, sizeof(*out));
    return result;
}

/*
 * Rename / move a file or directory entry.
 *
 * Only folder.desc entries are edited; file headers are never rewritten
 * (that would rewrite the whole file). minimafs_open() overrides the
 * header's filename/parent with the real ones from the path, so readers
 * see the new name and the next write-back stores it.
 *
 * File handles that are already open keep the old path in handle->path
 * (and use it for write-back), so renaming a file while it is open for
 * writing makes its close fail to find it. Close files before renaming.
 *
 * A renamed directory gets its own folder.desc FOLDER: line updated.
 * folder.desc files of its descendants keep their old, now stale, FOLDER:
 * paths. That is cosmetic only: lookups walk entries by name from the
 * root and never use the stored path.
 *
 * Moves between parents add the entry to the new parent first and remove
 * it from the old one second, so a failure never loses the entry. A
 * replaced destination file's blocks are freed only after the folder
 * updates reached disk.
 */
bool minimafs_rename(const char* from, const char* to) {
    if (!from || !to) return false;

    bool result = false;

    /* HEAP - six 1KB path buffers. */
    char* storage = (char*)alloc_unzeroed(6 * MINIMAFS_MAX_PATH);
    char* from_local  = storage;
    char* to_local    = storage ? storage + 1 * MINIMAFS_MAX_PATH : NULL;
    char* from_parent = storage ? storage + 2 * MINIMAFS_MAX_PATH : NULL;
    char* to_parent   = storage ? storage + 3 * MINIMAFS_MAX_PATH : NULL;
    char* from_name   = storage ? storage + 4 * MINIMAFS_MAX_PATH : NULL;
    char* to_name     = storage ? storage + 5 * MINIMAFS_MAX_PATH : NULL;
    minimafs_folder_desc_t* sd = NULL;   /* source parent */
    minimafs_folder_desc_t* dd = NULL;   /* destination parent (== sd if same parent) */
    minimafs_folder_desc_t* td = NULL;   /* renamed directory's own desc */

    uint8_t from_drive_num = 0, to_drive_num = 0;
    minimafs_drive_t* drive = NULL;
    minimafs_drive_t* to_drive = NULL;
    uint32_t src_idx = 0, dst_idx = 0;
    minimafs_dir_entry_t src, old_dst;
    bool src_is_dir = false;
    bool has_dst = false;
    bool same_parent = false;
    bool locked = false;
    size_t from_len = 0, name_len = 0;

    if (!storage) {
        serial_write_str("MinimaFS: OOM in minimafs_rename\n");
        goto cleanup;
    }

    drive    = minimafs_resolve_path(from, &from_drive_num, from_local);
    to_drive = minimafs_resolve_path(to,   &to_drive_num,   to_local);
    if (!drive || !to_drive || from_drive_num != to_drive_num) goto cleanup;

    /* The root can be neither moved nor replaced */
    if (from_local[1] == '\0' || to_local[1] == '\0') goto cleanup;

    /* Not into itself or its own subtree */
    from_len = strlen(from_local);
    if (strncmp(to_local, from_local, from_len) == 0 && to_local[from_len] == '/')
        goto cleanup;

    minimafs_split_local_path(from_local, from_parent, from_name);
    minimafs_split_local_path(to_local,   to_parent,   to_name);

    /* New name must be storable in a folder.desc entry line */
    name_len = strlen(to_name);
    if (name_len == 0 || name_len >= MINIMAFS_MAX_ENTRY_NAME ||
        strchr(to_name, '\n'))
        goto cleanup;
    /* "." and ".." are path components, never names (callers that did not
     * normalize the path first would otherwise store them as entries). */
    if (strcmp(to_name, ".") == 0 || strcmp(to_name, "..") == 0) goto cleanup;
    if (strlen(from_name) >= MINIMAFS_MAX_ENTRY_NAME) goto cleanup;

    same_parent = strcmp(from_parent, to_parent) == 0;

    /* HEAP - descs must never live on the stack */
    sd = minimafs_folder_desc_new();
    if (!sd) goto cleanup;
    MFS_LOCK(g_folder_lock);
    locked = true;
    if (!folder_read(drive, from_parent, sd)) goto cleanup;
    if (!minimafs_find_entry_in_folder(sd, from_name, &src_idx)) goto cleanup;
    src = sd->entries[src_idx];
    src_is_dir = (src.type == MINIMAFS_TYPE_DIR);

    if (same_parent) {
        dd = sd;
    } else {
        dd = minimafs_folder_desc_new();
        if (!dd) goto cleanup;
        /* Fails if the destination parent does not exist or is not a
         * directory (folder walks only follow DIR entries). */
        if (!folder_read(drive, to_parent, dd)) goto cleanup;
    }

    has_dst = minimafs_find_entry_in_folder(dd, to_name, &dst_idx);
    if (same_parent && has_dst && dst_idx == src_idx) {
        result = true;              /* same name: nothing to do */
        goto cleanup;
    }
    if (has_dst) {
        old_dst = dd->entries[dst_idx];
        /* Only file over file may replace */
        if (old_dst.type == MINIMAFS_TYPE_DIR || src_is_dir) goto cleanup;
    }

    if (same_parent) {
        if (has_dst) {
            /* Drop the replaced entry; its blocks are freed after the write */
            folder_drop(sd, dst_idx);
            if (dst_idx < src_idx) src_idx--;
        }
        memcpy(sd->entries[src_idx].name, to_name, name_len + 1);
        if (!folder_write(drive, sd)) goto cleanup;
    } else {
        minimafs_dir_entry_t moved = src;
        memcpy(moved.name, to_name, name_len + 1);

        if (has_dst) {
            dd->entries[dst_idx] = moved;        /* replaces: count unchanged */
        } else {
            minimafs_dir_entry_t* n = folder_desc_add(dd);
            if (!n) {
                serial_write_str("MinimaFS: rename failed, destination folder full\n");
                goto cleanup;
            }
            *n = moved;
        }

        /* 1. add to the new parent. If this fails (including "folder.desc
         *    too large") nothing was removed anywhere. */
        if (!folder_write(drive, dd)) goto cleanup;

        /* 2. remove from the old parent */
        folder_drop(sd, src_idx);

        if (!folder_write(drive, sd)) {
            /* Undo step 1 so the entry is not left in both parents */
            if (has_dst) dd->entries[dst_idx] = old_dst;
            else         dd->entry_count--;
            if (!folder_write(drive, dd))
                serial_write_str("MinimaFS: WARNING rename rollback failed, entry present in both folders\n");
            goto cleanup;
        }
    }

    /* The folder updates are on disk; now release the replaced file */
    if (has_dst && old_dst.block_count > 0)
        block_free_run(from_drive_num, old_dst.block_offset, old_dst.block_count);

    /* Renamed directory: update its own folder.desc path (best effort,
     * cosmetic - see comment above). */
    if (src_is_dir) {
        td = minimafs_folder_desc_new();
        if (td && folder_read(drive, to_local, td)) {
            strncpy(td->path, to_local, sizeof(td->path) - 1);
            td->path[sizeof(td->path) - 1] = '\0';
            if (!folder_write(drive, td))
                serial_write_str("MinimaFS: rename: could not update directory path\n");
        }
    }

    MFS_UNLOCK(g_folder_lock);
    locked = false;
    minimafs_refresh_storage_desc(drive);
    result = true;

    cleanup:
    if (locked) MFS_UNLOCK(g_folder_lock);
    if (td) minimafs_folder_desc_free(td);
    if (dd && dd != sd) minimafs_folder_desc_free(dd);
    if (sd) minimafs_folder_desc_free(sd);
    if (storage) free_mem(storage);
    return result;
}

/* The drive of `path`, mounted, and the rest of the path. */
static minimafs_drive_t* minimafs_open_path(const char* path, char* local_path) {
    uint8_t drive_num;
    if (!minimafs_parse_path(path, &drive_num, local_path)) return NULL;
    minimafs_drive_t* drive = get_drive(drive_num);
    return drive && drive->mounted ? drive : NULL;
}

uint32_t minimafs_list_dir(const char* path, minimafs_dir_entry_t* entries,
                           uint32_t max_entries) {
    char local_path[MINIMAFS_MAX_PATH];
    minimafs_drive_t* drive = minimafs_open_path(path, local_path);
    if (!drive) return 0;

    minimafs_folder_desc_t* desc = minimafs_folder_desc_new();
    if (!desc) return 0;

    uint32_t count = 0;
    if (minimafs_read_folder_desc(drive, local_path, desc)) {
        for (uint32_t i = 0; i < desc->entry_count && count < max_entries; i++) {
            if (!desc->entries[i].hidden)
                entries[count++] = desc->entries[i];
        }
    }
    minimafs_folder_desc_free(desc);
    return count;
}

minimafs_dir_entry_t* minimafs_list_dir_all(const char* path, uint32_t* count) {
    char local_path[MINIMAFS_MAX_PATH];
    minimafs_drive_t* drive = minimafs_open_path(path, local_path);
    minimafs_folder_desc_t* desc = minimafs_folder_desc_new();
    minimafs_dir_entry_t* list = NULL;
    *count = 0;
    if (!desc) return NULL;
    if (drive && !minimafs_read_folder_desc(drive, local_path, desc)) desc->entry_count = 0;
    list = (minimafs_dir_entry_t*)alloc_unzeroed((desc->entry_count + 1) * sizeof(*list));
    for (uint32_t i = 0; list && i < desc->entry_count; i++)
        if (!desc->entries[i].hidden) list[(*count)++] = desc->entries[i];
    minimafs_folder_desc_free(desc);
    return list;
}

bool minimafs_exists(const char* path) {
    char local_path[MINIMAFS_MAX_PATH];
    minimafs_dir_entry_t entry;
    minimafs_drive_t* drive = minimafs_open_path(path, local_path);
    return drive && minimafs_lookup(drive, local_path, &entry);
}

bool minimafs_is_dir(const char* path) {
    char local_path[MINIMAFS_MAX_PATH];
    minimafs_dir_entry_t entry;
    minimafs_drive_t* drive = minimafs_open_path(path, local_path);
    return drive && minimafs_lookup(drive, local_path, &entry) && entry.type == MINIMAFS_TYPE_DIR;
}

/* ================================================================
 * SELF TEST
 * ================================================================ */

static bool minimafs_self_test_drive(minimafs_drive_t* drive) {
    if (!drive || !drive->device_handle) return false;
    minimafs_disk_device_t* disk = (minimafs_disk_device_t*)drive->device_handle;
    if (disk->sector_size == 0) return false;
    if (!ensure_dma_bounce(drive->drive_number)) return false;
    if ((MINIMAFS_BLOCK_SIZE % disk->sector_size) != 0) return false;

    uint8_t*  bounce           = (uint8_t*)g_dma_bounce[drive->drive_number];
    uint32_t  sectors_per_block = MINIMAFS_BLOCK_SIZE / disk->sector_size;
    return blockdev_read(disk, 0, sectors_per_block, bounce);
}

/* ================================================================
 * MOUNT / UNMOUNT / FORMAT
 * ================================================================ */

int minimafs_mount(void* device_handle, uint8_t drive_number) {
    if (drive_number >= MINIMAFS_MAX_DRIVES || !device_handle) return 0;

    minimafs_drive_t* drive = get_drive(drive_number);
    if (drive->mounted) { serial_write_str("MinimaFS: Already mounted\n"); return 2; }
    blockdev_t* bdev = (blockdev_t*)device_handle;
    if (bdev->mounted_drive >= 0) {
        serial_write_str("MinimaFS: volume already mounted as another drive\n");
        return 2;
    }

    drive->device_handle = device_handle;
    folder_forget_drive(drive_number);          // what another disk with this number had

#if MINIMAFS_ENABLE_SELF_TEST
    if (!g_self_test_done[drive_number]) {
        serial_write_str("MinimaFS: Self-test...\n");
        if (!minimafs_self_test_drive(drive)) {
            serial_write_str("MinimaFS: Self-test FAILED\n");
            return 0;
        }
        g_self_test_done[drive_number] = true;
        serial_write_str("MinimaFS: Self-test OK\n");
    }
#endif

    /* Read storage.desc – heap allocated */
    serial_write_str("MinimaFS: Reading storage.desc...\n");
    minimafs_storage_desc_t* sd =
        (minimafs_storage_desc_t*)alloc(sizeof(minimafs_storage_desc_t));
    if (!sd) { serial_write_str("MinimaFS: OOM mount\n"); return 0; }
    memset(sd, 0, sizeof(*sd));

    if (!minimafs_read_storage_desc(drive, sd)) {
        serial_write_str("MinimaFS: Failed to parse storage.desc\n");
        free_mem(sd); return 3;
    }

    if (sd->magic != MINIMAFS_MAGIC || sd->root_block == 0 || sd->total_blocks == 0) {
        serial_write_str("MinimaFS: Invalid storage.desc\n");
        free_mem(sd); return 5;
    }

    if (sd->root_block >= sd->total_blocks) {
        serial_write_str("MinimaFS: root_block out of range\n");
        free_mem(sd); return 4;
    }

    if ((uint64_t)sd->total_blocks * MINIMAFS_BLOCK_SIZE > blockdev_size_bytes(bdev)) {
        serial_write_str("MinimaFS: volume is bigger than its device\n");
        free_mem(sd); return 5;
    }

    drive->storage_desc = *sd;
    free_mem(sd);

    drive->drive_number = drive_number;
    strncpy(drive->drive_name, drive->storage_desc.drive_name,
            sizeof(drive->drive_name) - 1);
    drive->drive_name[sizeof(drive->drive_name) - 1] = '\0';
    if (drive->drive_name[0] == '\0')
        sprintf(drive->drive_name, "%u", drive_number);

    block_alloc_init(drive_number, drive->storage_desc.total_blocks);
    block_alloc_mark_used(drive_number, 0, 1);
    block_alloc_mark_used(drive_number, drive->storage_desc.root_block, 1);

    minimafs_scan_directory(drive, drive->storage_desc.root_block);
    minimafs_refresh_storage_desc(drive);
    minimafs_get_datetime(drive->storage_desc.last_mounted,
                          sizeof(drive->storage_desc.last_mounted));

    drive->mounted = true;
    bdev->mounted_drive = drive_number;
    serial_write_str("MinimaFS: Drive ");
    serial_write_dec(drive_number);
    serial_write_str(" mounted OK\n");
    return 1;
}

bool minimafs_unmount(uint8_t drive_number) {
    minimafs_drive_t* drive = get_drive(drive_number);
    if (!drive || !drive->mounted) return false;

    minimafs_refresh_storage_desc(drive);
    minimafs_write_storage_desc(drive);

    if (g_dma_bounce[drive_number]) {
        free_pages(g_dma_bounce[drive_number], MINIMAFS_DMA_BOUNCE_BLOCKS);
        g_dma_bounce[drive_number] = NULL;
    }

    if (drive->device_handle) {
        ((blockdev_t*)drive->device_handle)->mounted_drive = -1;
    }
    drive->mounted        = false;
    drive->device_handle  = NULL;
    return true;
}

bool minimafs_format(void* device_handle, uint64_t size,
                     uint8_t drive_number, const char* drive_name) {
    serial_write_str("MinimaFS: Formatting drive ");
    serial_write_dec(drive_number);
    serial_write_str(" (");
    serial_write_dec((uint32_t)(size / (1024 * 1024)));
    serial_write_str(" MB)\n");

    if (size / MINIMAFS_BLOCK_SIZE > MINIMAFS_MAX_BLOCKS) {
        serial_write_str("MinimaFS: volume larger than 16 TiB, using the first 16 TiB\n");
        size = (uint64_t)MINIMAFS_MAX_BLOCKS * MINIMAFS_BLOCK_SIZE;
    }
    uint32_t total_blocks = (uint32_t)(size / MINIMAFS_BLOCK_SIZE);
    if (total_blocks < 16) {
        serial_write_str("MinimaFS: volume too small\n");
        return false;
    }

    folder_forget_drive(drive_number);
    block_alloc_init(drive_number, total_blocks);

    minimafs_drive_t* drive = get_drive(drive_number);
    if (!drive) return false;
    drive->device_handle = device_handle;
    drive->drive_number  = drive_number;

    /* Heap-allocate storage_desc */
    minimafs_storage_desc_t* storage_desc =
        (minimafs_storage_desc_t*)alloc(sizeof(minimafs_storage_desc_t));
    if (!storage_desc) { serial_write_str("MinimaFS: OOM format\n"); return false; }
    memset(storage_desc, 0, sizeof(*storage_desc));

    storage_desc->magic        = MINIMAFS_MAGIC;
    storage_desc->drive_number = drive_number;

    if (drive_name) {
        strncpy(storage_desc->drive_name, drive_name,
                sizeof(storage_desc->drive_name) - 1);
        storage_desc->drive_name[sizeof(storage_desc->drive_name) - 1] = '\0';
    } else {
        snprintf(storage_desc->drive_name, sizeof(storage_desc->drive_name),
                 "%u", drive_number);
    }

    storage_desc->total_size = size;
    storage_desc->total_blocks = total_blocks;

    uint32_t root_block = block_alloc_run(drive_number, 1);
    if (root_block == 0 || root_block == 0xFFFFFFFF) {
        serial_write_str("MinimaFS: Failed to alloc root block\n");
        free_mem(storage_desc); return false;
    }

    storage_desc->root_block   = root_block;
    block_alloc_mark_used(drive_number, 0, 1);
    block_alloc_mark_used(drive_number, root_block, 1);
    storage_desc->used_blocks  = 2;
    storage_desc->free_blocks  = total_blocks - 2;
    storage_desc->used_size    = (uint64_t)storage_desc->used_blocks * MINIMAFS_BLOCK_SIZE;
    storage_desc->free_size    = size - storage_desc->used_size;

    minimafs_get_datetime(storage_desc->created_date, sizeof(storage_desc->created_date));
    minimafs_get_datetime(storage_desc->last_mounted, sizeof(storage_desc->last_mounted));

    drive->storage_desc = *storage_desc;
    free_mem(storage_desc);

    if (!minimafs_write_storage_desc(drive)) {
        serial_write_str("MinimaFS: Failed to write storage.desc\n");
        return false;
    }

    /* Write root folder.desc */
    char* folder_buf = (char*)alloc_unzeroed(MINIMAFS_BLOCK_SIZE);
    if (!folder_buf) { serial_write_str("MinimaFS: OOM root folder\n"); return false; }
    memset(folder_buf, 0, MINIMAFS_BLOCK_SIZE);
    char* fptr = folder_buf;
    fptr += sprintf(fptr, "FOLDER:/\n");
    fptr += sprintf(fptr, "ENTRIES:0\n");
    fptr += sprintf(fptr, "@END\n");

    bool ok = minimafs_write_blocks(drive, root_block, 1, folder_buf);
    free_mem(folder_buf);

    if (!ok) { serial_write_str("MinimaFS: Failed to write root folder.desc\n"); return false; }

    serial_write_str("MinimaFS: Format complete\n");
    return true;
}

/* ================================================================
 * METADATA
 * ================================================================ */

bool minimafs_get_metadata(const char* path, minimafs_file_metadata_t* metadata) {
    if (!metadata) return false;
    minimafs_file_handle_t* h = minimafs_open(path, true);
    if (!h) return false;
    *metadata = h->metadata;
    minimafs_close(h);
    return true;
}

bool minimafs_set_metadata(const char* path, const minimafs_file_metadata_t* metadata) {
    if (!metadata) return false;
    minimafs_file_handle_t* h = minimafs_open(path, false);
    if (!h) return false;

    bool ok = false;

    /* HEAP — 'updated' (~2.5KB) plus local_path/filename/parent
     * (~2.3KB) used to coexist on the stack, overflowing the 4KB
     * kernel stack. */
    minimafs_file_metadata_t* updated = minimafs_acquire_file_metadata();
    char* local_path = (char*)alloc_unzeroed(MINIMAFS_MAX_PATH);

    if (!updated || !local_path) {
        serial_write_str("MinimaFS: OOM in minimafs_set_metadata\n");
        goto cleanup;
    }

    *updated = h->metadata;
    strncpy(updated->filetype,   metadata->filetype,   sizeof(updated->filetype)   - 1);
    strncpy(updated->fileformat, metadata->fileformat, sizeof(updated->fileformat) - 1);
    updated->runnable   = metadata->runnable;
    updated->entrypoint = metadata->entrypoint;
    strncpy(updated->run_with, metadata->run_with, sizeof(updated->run_with) - 1);
    updated->hidden = metadata->hidden;
    minimafs_get_datetime(updated->last_changed, sizeof(updated->last_changed));

    {
        minimafs_drive_t* drive = get_drive(h->drive_number);
        if (drive && drive->mounted) {
            uint8_t dn;
            if (minimafs_parse_path(h->path, &dn, local_path)) {
                ok = minimafs_store_file(drive, local_path, updated,
                                         h->data, h->data_size, NULL, 0, STORE_EXISTING);
            }
        }
    }

    cleanup:
    if (updated)    minimafs_release_file_metadata(updated);
    if (local_path) free_mem(local_path);
    minimafs_close(h);
    return ok;
}

bool minimafs_get_storage_desc(uint8_t drive_number, minimafs_storage_desc_t* desc) {
    minimafs_drive_t* drive = get_drive(drive_number);
    if (!drive || !drive->mounted) return false;
    *desc = drive->storage_desc;
    return true;
}

/* ================================================================
 * WRITE FILE SEGMENTS (public API for audio/large files)
 * ================================================================ */

bool minimafs_write_file_segments(const char* path,
                                  const void* seg1, uint32_t seg1_len,
                                  const void* seg2, uint32_t seg2_len,
                                  const char* filetype, const char* fileformat) {
    bool result = false;

    /* HEAP — local_path/parent are 1KB each and metadata is ~2.5KB.
     * Combined they overflow the 4KB kernel stack on their own, before
     * counting the caller's or callee's frame. Must never be on-stack. */
    char* path_storage = minimafs_acquire_path_scratch();
    char* local_path = path_storage;
    char* filename = path_storage ? local_path + MINIMAFS_MAX_PATH : NULL;
    char* parent = filename ? filename + MINIMAFS_MAX_FILENAME : NULL;
    minimafs_file_metadata_t* metadata = minimafs_acquire_file_metadata();

    uint8_t drive_num = 0;
    minimafs_drive_t* drive = NULL;

    if (!local_path || !filename || !parent || !metadata) {
        serial_write_str("MinimaFS: OOM in write_file_segments\n");
        goto cleanup;
    }

    if (!minimafs_parse_path(path, &drive_num, local_path)) goto cleanup;

    drive = get_drive(drive_num);
    if (!drive || !drive->mounted) goto cleanup;

    minimafs_split_local_path(local_path, parent, filename);

    memset(metadata, 0, sizeof(*metadata));
    strncpy(metadata->filename,      filename, sizeof(metadata->filename)      - 1);
    strncpy(metadata->filetype,      filetype ? filetype : "binary",
            sizeof(metadata->filetype)      - 1);
    strncpy(metadata->fileformat,    fileformat ? fileformat : "bin",
            sizeof(metadata->fileformat)    - 1);
    strncpy(metadata->parent_folder, parent,   sizeof(metadata->parent_folder) - 1);
    minimafs_get_datetime(metadata->created_date, sizeof(metadata->created_date));
    minimafs_get_datetime(metadata->last_changed, sizeof(metadata->last_changed));

    {
        minimafs_dir_entry_t existing;
        if (minimafs_lookup(drive, local_path, &existing)) metadata->hidden = existing.hidden;
    }
    result = minimafs_store_file(drive, local_path, metadata,
                                 seg1, seg1_len, seg2, seg2_len, STORE_ANY);

    cleanup:
    if (metadata)     minimafs_release_file_metadata(metadata);
    if (path_storage) minimafs_release_path_scratch(path_storage);
    return result;
}

/* ================================================================
 * UTILITY
 * ================================================================ */

uint32_t minimafs_tell(minimafs_file_handle_t* h) { return h ? h->position   : 0; }
uint32_t minimafs_size(minimafs_file_handle_t* h) { return h ? h->data_size  : 0; }
bool     minimafs_eof (minimafs_file_handle_t* h) { return !h || h->position >= h->data_size; }

bool minimafs_read_line(minimafs_file_handle_t* handle, char* buffer,
                        size_t buffer_size) {
    if (!handle || !buffer || buffer_size == 0) return false;
    size_t pos = 0;
    while (pos < buffer_size - 1 && !minimafs_eof(handle)) {
        char ch;
        if (minimafs_read(handle, &ch, 1) != 1) break;
        if (ch == '\n') break;
        if (ch != '\r') buffer[pos++] = ch;
    }
    buffer[pos] = '\0';
    return pos > 0;
}

bool getvalfromsplit(const char* str, const char* delimiter, int index,
                     char* output, size_t output_size) {
    if (!str || !delimiter || !output || index < 1 || output_size == 0) return false;

    size_t str_len = strlen(str);
    char*  temp    = (char*)alloc(str_len + 1);
    if (!temp) return false;
    strcpy(temp, str);

    char*  token    = temp;
    char*  next     = NULL;
    int    current  = 1;
    size_t dlen     = strlen(delimiter);
    bool   found    = false;

    while (token) {
        next = strstr(token, delimiter);
        if (next) { *next = '\0'; next += dlen; }

        if (current == index) {
            strncpy(output, token, output_size - 1);
            output[output_size - 1] = '\0';
            found = true;
            break;
        }
        current++;
        token = next;
    }

    free_mem(temp);
    return found;
}

int32_t minimafs_parse_int(const char* str) {
    if (!str) return 0;
    int32_t r = 0; bool neg = false;
    while (*str == ' ' || *str == '\t') str++;
    if (*str == '-') { neg = true; str++; }
    else if (*str == '+') str++;
    while (*str >= '0' && *str <= '9') r = r * 10 + (*str++ - '0');
    return neg ? -r : r;
}

bool minimafs_get_config_value(const char* key, const char* path,
                               char* output, size_t output_size) {
    if (!key || !path || !output) return false;
    int32_t offset = findinfile(key, path);
    if (offset < 0) return false;

    minimafs_file_handle_t* f = minimafs_open(path, true);
    if (!f) return false;
    minimafs_seek(f, (uint32_t)offset);

    char line[256];
    bool ok = minimafs_read_line(f, line, sizeof(line));
    minimafs_close(f);
    if (!ok) return false;

    return getvalfromsplit(line, "=", 2, output, output_size);
}

int32_t findinfile(const char* needle, const char* path) {
    if (!needle || !path) return -1;

    minimafs_file_handle_t* f = minimafs_open(path, true);
    if (!f) return -1;

    uint32_t needle_len = strlen(needle);
    uint32_t file_size  = minimafs_size(f);

    if (needle_len == 0 || needle_len > file_size) { minimafs_close(f); return -1; }

    const uint32_t CHUNK = 4096;
    uint8_t* buf = (uint8_t*)alloc(CHUNK + needle_len);
    if (!buf) { minimafs_close(f); return -1; }

    uint32_t offset = 0;
    int32_t  result = -1;

    while (offset < file_size) {
        uint32_t to_read = file_size - offset;
        if (to_read > CHUNK) to_read = CHUNK;

        minimafs_seek(f, offset);
        uint32_t got = minimafs_read(f, buf, to_read);
        if (got == 0) break;

        for (uint32_t i = 0; i + needle_len <= got; i++) {
            bool match = true;
            for (uint32_t j = 0; j < needle_len; j++) {
                if (buf[i + j] != (uint8_t)needle[j]) { match = false; break; }
            }
            if (match) { result = (int32_t)(offset + i); goto done; }
        }

        /* Overlap by needle_len to catch cross-chunk matches */
        if (needle_len > 1 && got >= needle_len - 1)
            offset += got - (needle_len - 1);
        else
            offset += got;
    }

done:
    free_mem(buf);
    minimafs_close(f);
    return result;
}

/* ================================================================
 * APPEND FILE
 * ================================================================ */

bool minimafs_append_file(const char* path, const void* data, uint32_t data_len) {
    if (!path || !data || data_len == 0 || !minimafs_exists(path)) return false;
    minimafs_file_handle_t* h = minimafs_open(path, false);
    if (!h) return false;
    minimafs_seek(h, minimafs_size(h));
    bool written = minimafs_write(h, data, data_len) == data_len;
    return minimafs_close(h) && written;
}
