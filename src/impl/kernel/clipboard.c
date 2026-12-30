#include "x86_64/clipboard.h"
#include "x86_64/allocator.h"
#include "x86_64/user_ptr.h"
#include "x86_64/spinlock.h"
#include "x86_64/syscall.h"
#include "string.h"

static char* g_text;
static size_t g_length;
static uint64_t g_changes;
static spinlock_t g_lock = SPINLOCK_INIT;

// Program memory is only touched without the lock: it may have to be paged in.
static uint64_t clipboard_set(const void* from, uint64_t length) {
    if (length > SYS_CLIPBOARD_MAX) return SYS_ERR_INVAL;
    char* text = NULL;
    if (length) {
        text = (char*)alloc(length);
        if (!text) return SYS_ERR_NOMEM;
        if (!syscall_user_copy_in(text, from, length)) {
            free_mem(text);
            return SYS_ERR_INVAL;
        }
    }
    uint64_t flags = spinlock_acquire(&g_lock);
    char* old = g_text;
    g_text = text;
    g_length = length;
    g_changes++;
    spinlock_release(&g_lock, flags);
    free_mem(old);
    return SYS_SUCCESS;
}

static uint64_t clipboard_get(void* to, uint64_t room) {
    if (room > SYS_CLIPBOARD_MAX) room = SYS_CLIPBOARD_MAX;
    char* copy = room ? (char*)alloc(room) : NULL;
    if (room && !copy) return SYS_ERR_NOMEM;
    uint64_t flags = spinlock_acquire(&g_lock);
    const size_t length = g_length, some = length < room ? length : room;
    if (some) memcpy(copy, g_text, some);
    spinlock_release(&g_lock, flags);
    const bool ok = !some || syscall_user_copy_out(to, copy, some);
    free_mem(copy);
    return ok ? length : SYS_ERR_INVAL;
}

uint64_t clipboard_syscall(uint64_t op, uint64_t address, uint64_t length) {
    switch (op) {
        case SYS_CLIPBOARD_SET: return clipboard_set((const void*)address, length);
        case SYS_CLIPBOARD_GET: return clipboard_get((void*)address, length);
        case SYS_CLIPBOARD_CHANGES: {
            uint64_t flags = spinlock_acquire(&g_lock);
            const uint64_t changes = g_changes;
            spinlock_release(&g_lock, flags);
            return changes;
        }
        default: return SYS_ERR_INVAL;
    }
}
