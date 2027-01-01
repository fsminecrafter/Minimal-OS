// src/impl/lx/lx_mem.c - mmap and its family for Linux programs (see lx.h)
#include "lx_int.h"

#define PAGE UVM_PAGE_SIZE
#define ROUND(v) (((v) + PAGE - 1) & ~(PAGE - 1))

#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_POPULATE 0x8000
#define MAP_FIXED_NOREPLACE 0x100000
#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED 2
#define MADV_DONTNEED 4

static uint32_t prot_of(uint64_t linux_prot) {
    uint32_t p = (uint32_t)(linux_prot & 7);
    return p ? p | UVM_PROT_READ : UVM_PROT_NONE;
}

static int64_t error_of(uint64_t r) {
    if ((int64_t)r >= 0) return (int64_t)r;
    return r == SYS_ERR_NOMEM ? -LX_ENOMEM : -LX_EINVAL;
}

// A shared mapping of a file is a private copy like any other: what is
// written to it does not reach the file (docs/linux-programs.md).
int64_t lx_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int fd, uint64_t off) {
    if (!len) return -LX_EINVAL;
    if (!(flags & (MAP_SHARED | MAP_PRIVATE)) || (off & (PAGE - 1))) return -LX_EINVAL;
    if (len > UVM_MAX - UVM_MIN) return -LX_ENOMEM;
    len = ROUND(len);

    lx_file_t* file = NULL;
    lx_node_t* node = NULL;
    if (!(flags & MAP_ANONYMOUS)) {
        file = lx_fd_get(fd);
        if (!file) return -LX_EBADF;
        if (file->node->kind == LX_FILE || file->node->kind == LX_MEM) node = file->node;
        else if (file->node->kind != LX_ZERO) { lx_file_put(file); return -LX_ENODEV; }
    }

    uint32_t how = 0;
    int64_t result;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        // The first 512 GiB belong to the kernel in every address space.
        if ((addr & (PAGE - 1)) || addr < UVM_MIN || addr >= UVM_MAX || len > UVM_MAX - addr) {
            result = (addr & (PAGE - 1)) ? -LX_EINVAL : -LX_ENOMEM;
            goto out;
        }
        how = UVM_MAP_FIXED | (flags & MAP_FIXED_NOREPLACE ? 0 : UVM_MAP_REPLACE);
    }
    uint64_t r = uvm_map_file(current_process, addr & ~(PAGE - 1), len, prot_of(prot), how, node, off);
    result = error_of(r);
    if (result < 0 && (flags & MAP_FIXED_NOREPLACE)) result = -LX_EEXIST;
out:
    if (file) lx_file_put(file);
    return result;
}

int64_t lx_munmap(uint64_t addr, uint64_t len) {
    if ((addr & (PAGE - 1)) || !len) return -LX_EINVAL;
    if (addr < UVM_MIN || addr >= UVM_MAX || len > UVM_MAX - addr) return -LX_EINVAL;
    return uvm_unmap(current_process, addr, len) == SYS_SUCCESS ? 0 : -LX_EINVAL;
}

int64_t lx_mprotect(uint64_t addr, uint64_t len, uint64_t prot) {
    if (addr & (PAGE - 1)) return -LX_EINVAL;
    if (!len) return 0;
    if (addr < UVM_MIN || addr >= UVM_MAX || len > UVM_MAX - addr) return -LX_ENOMEM;
    return uvm_protect(current_process, addr, len, prot_of(prot)) == SYS_SUCCESS ? 0 : -LX_ENOMEM;
}

int64_t lx_madvise(uint64_t addr, uint64_t len, int advice) {
    if (addr & (PAGE - 1)) return -LX_EINVAL;
    if (advice > 21) return -LX_EINVAL;
    if (advice != MADV_DONTNEED || !len) return 0;      // the rest are only hints
    if (addr < UVM_MIN || addr >= UVM_MAX || len > UVM_MAX - addr) return -LX_ENOMEM;
    uint64_t end = addr + ROUND(len);
    int64_t result = 0;
    while (addr < end) {
        uvm_area_info_t a;
        if (!uvm_area_info(current_process, addr, &a)) return -LX_ENOMEM;
        if (a.file) lx_node_put(a.file);
        if (a.start > addr) { result = -LX_ENOMEM; addr = a.start; continue; }
        uint64_t stop = a.end < end ? a.end : end;
        uvm_decommit(current_process, addr, stop - addr);
        addr = stop;
    }
    return result;
}

int64_t lx_mremap(uint64_t old, uint64_t old_len, uint64_t new_len, uint64_t flags, uint64_t addr) {
    if ((old & (PAGE - 1)) || !new_len || !old_len) return -LX_EINVAL;
    if ((flags & MREMAP_FIXED) && (!(flags & MREMAP_MAYMOVE) || (addr & (PAGE - 1)))) return -LX_EINVAL;
    old_len = ROUND(old_len);
    new_len = ROUND(new_len);
    uvm_area_info_t a;
    if (!uvm_area_info(current_process, old, &a)) return -LX_EFAULT;
    lx_node_t* file = a.file;
    uint64_t off = a.file_off + (old - a.start);
    int64_t result = -LX_EFAULT;
    if (a.start > old) goto out;

    if (!(flags & MREMAP_FIXED)) {
        if (new_len <= old_len) {
            if (new_len < old_len) uvm_unmap(current_process, old + new_len, old_len - new_len);
            result = (int64_t)old;
            goto out;
        }
        // Larger, in place, when what follows is free.
        uint64_t more = uvm_map_file(current_process, old + old_len, new_len - old_len, a.prot,
                                     UVM_MAP_FIXED, file, off + old_len);
        if ((int64_t)more > 0) { result = (int64_t)old; goto out; }
        if (!(flags & MREMAP_MAYMOVE)) { result = -LX_ENOMEM; goto out; }
    }

    uint64_t to = uvm_map_file(current_process, flags & MREMAP_FIXED ? addr : 0, new_len,
                               UVM_PROT_READ | UVM_PROT_WRITE,
                               flags & MREMAP_FIXED ? UVM_MAP_FIXED | UVM_MAP_REPLACE : 0, file, off);
    if ((int64_t)to < 0) { result = -LX_ENOMEM; goto out; }
    uint64_t move = old_len < new_len ? old_len : new_len;
    uint8_t* page = (uint8_t*)alloc_unzeroed(PAGE);
    bool ok = page != NULL;
    for (uint64_t at = 0; ok && at < move; at += PAGE) {
        ok = uvm_copy_out(current_process, old + at, page, PAGE);
        if (!ok) break;
        // Untouched memory stays untouched.
        bool zero = !file;
        for (uint32_t i = 0; zero && i < PAGE / 8; i++) zero = ((uint64_t*)page)[i] == 0;
        if (!zero) ok = uvm_copy_in(current_process, to + at, page, PAGE);
    }
    if (page) free_mem(page);
    if (!ok) { uvm_unmap(current_process, to, new_len); result = -LX_ENOMEM; goto out; }
    uvm_protect(current_process, to, new_len, a.prot);
    uvm_unmap(current_process, old, old_len);
    result = (int64_t)to;
out:
    if (file) lx_node_put(file);
    return result;
}

int64_t lx_mincore(uint64_t addr, uint64_t len, uint64_t vec) {
    if (addr & (PAGE - 1)) return -LX_EINVAL;
    uint64_t end = addr + ROUND(len);
    uint8_t one = 1;
    for (uint64_t at = addr; at < end; at += PAGE) {
        uvm_area_info_t a;
        if (!uvm_area_info(current_process, at, &a)) return -LX_ENOMEM;
        if (a.file) lx_node_put(a.file);
        if (a.start > at) return -LX_ENOMEM;
        if (!lx_put(vec + (at - addr) / PAGE, &one, 1)) return -LX_EFAULT;
    }
    return 0;
}

int64_t lx_brk(uint64_t addr) {
    lx_proc_t* p = lx_prog();
    uint64_t flags = spinlock_acquire(&p->lock);
    uint64_t start = p->brk_start, end = p->brk_end;
    spinlock_release(&p->lock, flags);
    if (addr < start || addr > start + (256ull << 30)) return (int64_t)end;
    uint64_t have = ROUND(end), want = ROUND(addr);
    if (want > have &&
        uvm_map(current_process, have, want - have, UVM_PROT_READ | UVM_PROT_WRITE, UVM_MAP_FIXED) != have)
        return (int64_t)end;
    if (want < have) uvm_unmap(current_process, want, have - want);
    flags = spinlock_acquire(&p->lock);
    p->brk_end = addr;
    spinlock_release(&p->lock, flags);
    return (int64_t)addr;
}
