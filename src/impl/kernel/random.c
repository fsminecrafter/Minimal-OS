#include "x86_64/random.h"
#include "minimaSSL/drbg.h"
#include "x86_64/rtc.h"
#include "x86_64/spinlock.h"
#include "time.h"
#include "string.h"
#include "serial.h"

static spinlock_t g_random_lock = SPINLOCK_INIT;
static mssl_drbg g_drbg;        // see minimaSSL/drbg.h
static bool g_has_rdrand = false;
static bool g_has_rdseed = false;
static bool g_initialized = false;

static inline uint64_t read_tsc(void) {
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static bool cpu_has_rdrand(void) {
    uint32_t eax, ebx, ecx, edx;
    asm volatile("cpuid"
                 : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                 : "a"(1), "c"(0));
    return (ecx & (1u << 30)) != 0;   // CPUID.01H:ECX.RDRAND[bit 30]
}

static bool cpu_has_rdseed(void) {
    uint32_t eax, ebx, ecx, edx;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (eax < 7) return false;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    return (ebx & (1u << 18)) != 0;   // CPUID.07H.0:EBX.RDSEED[bit 18]
}

// RDRAND can legitimately fail (entropy pool drained); the ISA
// recommends retrying a bounded number of times and then falling back.
static bool rdrand64(uint64_t* out) {
    for (int attempt = 0; attempt < 10; attempt++) {
        uint64_t value;
        uint8_t ok;
        asm volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(ok));
        if (ok) { *out = value; return true; }
    }
    return false;
}

static bool rdseed64(uint64_t* out) {
    for (int attempt = 0; attempt < 100; attempt++) {
        uint64_t value;
        uint8_t ok;
        asm volatile("rdseed %0; setc %1" : "=r"(value), "=qm"(ok));
        if (ok) { *out = value; return true; }
        asm volatile("pause");
    }
    return false;
}

// Mixes 256 bits from the CPU into the state, when it can give them.
// Caller holds the lock.
static bool mix_hardware(bool reseed) {
    uint64_t hw[4];
    bool any = false;
    for (int i = 0; i < 4; i++) {
        hw[i] = read_tsc();
        if (reseed && g_has_rdseed && rdseed64(&hw[i])) any = true;
        else if (g_has_rdrand && rdrand64(&hw[i])) any = true;
    }
    mssl_drbg_add(&g_drbg, hw, sizeof(hw));
    memset(hw, 0, sizeof(hw));
    return any;
}

void random_init(void) {
    uint64_t flags = spinlock_acquire(&g_random_lock);

    g_has_rdrand = cpu_has_rdrand();
    g_has_rdseed = cpu_has_rdseed();

    datetime_t dt;
    memset(&dt, 0, sizeof(dt));
    rtc_get_datetime(&dt);
    mssl_drbg_add(&g_drbg, &dt, sizeof(dt));
    uint64_t now = time_get_uptime_ms();
    mssl_drbg_add(&g_drbg, &now, sizeof(now));

    // How long the same small piece of work takes varies a little from run
    // to run on real hardware (caches, refresh, interrupts on other cores).
    // Without RDRAND this is most of what there is, so take a lot of it.
    uint64_t jitter[16] = {0};
    for (int round = 0; round < 256; round++) {
        for (int i = 0; i < 16; i++) {
            (void)*(volatile uint32_t*)&jitter[(i * 7 + round) & 15];
            jitter[i] = read_tsc();
        }
        mssl_drbg_add(&g_drbg, jitter, sizeof(jitter));
    }

    bool hardware = mix_hardware(true);
    g_has_rdrand = hardware && g_has_rdrand;
    g_initialized = true;
    spinlock_release(&g_random_lock, flags);

    serial_write_str(hardware
        ? "[random] seeded from the CPU's random number generator\n"
        : "[random] WARNING: this CPU has no working random number generator. "
          "Keys rest on timing alone and may be guessable early after boot\n");
}

bool random_has_hardware(void) {
    return g_has_rdrand;
}

void random_add_entropy(uint64_t value) {
    uint64_t in[2] = { value, read_tsc() };
    uint64_t flags = spinlock_acquire(&g_random_lock);
    mssl_drbg_add(&g_drbg, in, sizeof(in));
    spinlock_release(&g_random_lock, flags);
}

void random_bytes(void* buf, size_t len) {
    if (!g_initialized) random_init();
    uint8_t* p = (uint8_t*)buf;
    do {
        // In pieces, so a big request does not keep interrupts off for long.
        size_t n = len < 4096 ? len : 4096;
        uint64_t flags = spinlock_acquire(&g_random_lock);
        mix_hardware(false);
        mssl_drbg_generate(&g_drbg, p, n);
        spinlock_release(&g_random_lock, flags);
        p += n;
        len -= n;
    } while (len);
}

uint64_t random_u64(void) {
    uint64_t value;
    random_bytes(&value, sizeof(value));
    return value;
}
