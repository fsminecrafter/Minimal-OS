/*
 * AC97 Audio Driver (Intel ICH)
 */

#include <stdint.h>
#include <stdbool.h>
#include "audio.h"
#include "x86_64/audio_manager.h"
#include "x86_64/ac97_driver.h"
#include "x86_64/pci.h"
#include "x86_64/mmio.h"
#include "x86_64/port.h"
#include "x86_64/allocator.h"
#include "serial.h"

bool ADEBUG = false;

#define AC97_VENDOR_INTEL  0x8086
#define AC97_DEVICE_ICH    0x2415

#define PCI_CLASS_MULTIMEDIA 0x04
#define PCI_SUBCLASS_AUDIO   0x01

/* NABM register offsets */
#define AC97_NABM_POBDBAR  0x10
#define AC97_NABM_CIV      0x14
#define AC97_NABM_POLVI    0x15
#define AC97_NABM_POSR     0x16
#define AC97_NABM_PICB     0x18
#define AC97_NABM_POCR     0x1B

/* NAM (mixer) register offsets */
#define AC97_NAM_RESET              0x00
#define AC97_NAM_MASTER             0x02
#define AC97_NAM_PCM_OUT            0x18
#define AC97_NAM_EXT_AUDIO_ID       0x28
#define AC97_NAM_EXT_AUDIO_CTRL     0x2A
#define AC97_NAM_PCM_FRONT_DAC_RATE 0x2C
#define AC97_NAM_VENDOR_ID1         0x7C
#define AC97_NAM_VENDOR_ID2         0x7E

/* POCR bits */
#define AC97_POCR_RPBM  (1 << 0)   /* Run/Pause Bus Master */
#define AC97_POCR_RR    (1 << 1)   /* Reset Registers */
#define AC97_POCR_LVBIE (1 << 2)   /* Last Valid Buffer Interrupt Enable */
#define AC97_POCR_FEIE  (1 << 3)   /* FIFO Error Interrupt Enable */
#define AC97_POCR_IOCE  (1 << 4)   /* Interrupt On Completion Enable */

/* Buffer Descriptor */
typedef struct {
    uint32_t buffer_addr;
    uint16_t length;   /* samples, NOT bytes */
    uint16_t flags;
} __attribute__((packed)) ac97_bd_t;

#define AC97_BD_IOC  (1 << 15)
#define AC97_BD_BUP  (1 << 14)

#define AC97_BD_COUNT        32
#define AC97_FRAMES_PER_BUFFER AUDIO_BUFFER_SIZE
#define AC97_CHANNELS        AUDIO_CHANNELS
#define AC97_BYTES_PER_FRAME (AC97_CHANNELS * sizeof(int16_t))
#define AC97_BUFFER_BYTES    (AC97_FRAMES_PER_BUFFER * AC97_BYTES_PER_FRAME)

static uintptr_t g_nabm_base = 0;
static uintptr_t g_nam_base  = 0;
static ac97_bd_t* g_bd_list  = NULL;
static int16_t*   g_audio_buffer_base = NULL;
static int16_t*   g_audio_buffers[AC97_BD_COUNT] = {0};
static bool  g_ac97_initialized = false;
static uint8_t g_last_valid  = 0;
static bool  g_vra_supported = false;

/* Kept equal to AUDIO_RING_SIZE (audio.h) on purpose: the fill-ahead
 * target here and the player's decode-ahead ring depth are two halves
 * of the same contract. Letting them drift apart is exactly what
 * caused the chronic underrun/helicopter bug - see the long comment
 * in ac97_update() and the one above AUDIO_RING_SIZE in audio.h. */
static uint8_t g_target_ahead = AUDIO_RING_SIZE;

static inline uint16_t ac97_mixer_read(uint16_t reg) {
    return port_inw((uint16_t)(g_nam_base + reg));
}
static inline void ac97_mixer_write(uint16_t reg, uint16_t val) {
    port_outw((uint16_t)(g_nam_base + reg), val);
}

bool ac97_init(void) {
    serial_write_str("AC97: Searching for audio controller...\n");

    if (pci_get_device_count() == 0) {
        pci_enumerate_all();
    }

    pci_device_t* dev = pci_find_device(AC97_VENDOR_INTEL, AC97_DEVICE_ICH);
    if (!dev) {
        dev = pci_find_class(PCI_CLASS_MULTIMEDIA, PCI_SUBCLASS_AUDIO);
    }
    if (!dev) {
        serial_write_str("AC97: No compatible device found\n");
        return false;
    }

    pci_enable_io_busmaster(dev);

    g_nabm_base = dev->bar[1];
    g_nam_base  = dev->bar[0];

    if (!g_nabm_base || !g_nam_base) {
        serial_write_str("AC97: Invalid BARs\n");
        return false;
    }

    /* Cold reset mixer */
    ac97_mixer_write(AC97_NAM_RESET, 0x0000);
    /* Unmute master and PCM at max volume */
    ac97_mixer_write(AC97_NAM_MASTER, 0x0000);
    ac97_mixer_write(AC97_NAM_PCM_OUT, 0x0000);

    /* Allocate descriptor list and sample buffers */
    g_bd_list = (ac97_bd_t*)kmalloc_aligned(
        AC97_BD_COUNT * sizeof(ac97_bd_t), 256);
    g_audio_buffer_base = (int16_t*)kmalloc_aligned(
        AC97_BD_COUNT * AC97_BUFFER_BYTES, 4096);

    if (!g_bd_list || !g_audio_buffer_base) {
        serial_write_str("AC97: alloc failed\n");
        return false;
    }

    /* samples_per_buffer = frames × channels (interleaved L/R) */
    uint32_t samples_per_buffer = AC97_FRAMES_PER_BUFFER * AC97_CHANNELS;

    for (int i = 0; i < AC97_BD_COUNT; i++) {
        g_audio_buffers[i] =
        (int16_t*)((uint8_t*)g_audio_buffer_base + i * AC97_BUFFER_BYTES);

        /* Zero-fill so silence plays before any real audio is queued */
        for (uint32_t s = 0; s < samples_per_buffer; s++) {
            g_audio_buffers[i][s] = 0;
        }

        g_bd_list[i].buffer_addr = (uint32_t)(uintptr_t)g_audio_buffers[i];
        g_bd_list[i].length      = (uint16_t)samples_per_buffer;
        /* BUP: repeat last sample on underrun (no IOC — polling only) */
        g_bd_list[i].flags       = AC97_BD_BUP;
    }

    /* Program descriptor base */
    port_outl(g_nabm_base + AC97_NABM_POBDBAR,
              (uint32_t)(uintptr_t)g_bd_list);

    /* Clear status, stop DMA */
    port_outb(g_nabm_base + AC97_NABM_POSR, 0x1C);
    port_outb(g_nabm_base + AC97_NABM_POCR, 0x00);

    /* Start at buffer 0; last valid = 0 (just one silent buffer visible) */
    g_last_valid = 0;
    port_outb(g_nabm_base + AC97_NABM_POLVI, g_last_valid);

    /* Check VRA support */
    uint16_t ext_id = ac97_mixer_read(AC97_NAM_EXT_AUDIO_ID);
    if (ext_id & 0x1) {
        g_vra_supported = true;
        ac97_mixer_write(AC97_NAM_EXT_AUDIO_CTRL, 0x1);
        ac97_mixer_write(AC97_NAM_PCM_FRONT_DAC_RATE, 48000);
        serial_write_str("AC97: VRA supported, default rate 48000 Hz\n");
    } else {
        serial_write_str("AC97: No VRA, fixed 48000 Hz\n");
    }

    g_ac97_initialized = true;
    serial_write_str("AC97: Initialized (DMA not yet started — call ac97_start)\n");
    return true;
}

/* Stops the card and takes it back to buffer 0. */
static void ac97_stop(void) {
    /* The position (CIV) goes back to 0 with a register reset only. Without it the card went
     * on from the old one, through buffers that it had already played. */
    port_outb(g_nabm_base + AC97_NABM_POCR, 0x00);
    port_outb(g_nabm_base + AC97_NABM_POCR, AC97_POCR_RR);
    for (int i = 0; i < 10000 && (port_inb((uint16_t)(g_nabm_base + AC97_NABM_POCR)) & AC97_POCR_RR); i++) { }
    port_outl(g_nabm_base + AC97_NABM_POBDBAR, (uint32_t)(uintptr_t)g_bd_list);
    port_outb(g_nabm_base + AC97_NABM_POSR, 0x1C);
}

/*
 * ac97_start — prime buffers with real audio and start DMA.
 * Call this AFTER the player is set up and ready to provide samples,
 * so the first buffers presented to the hardware contain real audio.
 */
void ac97_start(void) {
    if (!g_ac97_initialized) return;

    serial_write_str("AC97: Starting DMA...\n");

    ac97_stop();

    /* Reset last valid index */
    g_last_valid = 0;

    /* Matches player's full-ring prefill in audio_player_play() - the
     * player now prefills all AUDIO_RING_SIZE slots up front, so we
     * can prime all AUDIO_RING_SIZE hardware buffers here too instead
     * of stopping at 2. This is what actually gives playback its
     * initial lead time; priming fewer buffers than the player has
     * ready just throws away headroom for no reason. */
    const uint8_t initial_buffers = AUDIO_RING_SIZE;

    for (int i = 0; i < initial_buffers; i++) {
        audio_manager_pull_samples(g_audio_buffers[i], AC97_FRAMES_PER_BUFFER);
        g_last_valid = (uint8_t)i;
    }
    port_outb(g_nabm_base + AC97_NABM_POLVI, g_last_valid);

    /* Start DMA: RPBM bit */
    port_outb(g_nabm_base + AC97_NABM_POCR, AC97_POCR_RPBM);

    serial_write_str("AC97: DMA started\n");
}

/*
 * Returns true if the *next* call to audio_mix_streams() would produce
 * real decoded audio rather than silence.
 *
 * Mirrors the exact ring-exhaustion check audio_mix_streams() performs
 * internally (current slot ready+not-exhausted, else check the next
 * slot) so ac97_update()'s fill-ahead loop can decide NOT to queue a
 * buffer at all, instead of queuing a silent one and marking it valid.
 */
static inline bool ac97_player_has_data(void) {
    return audio_manager_has_data();
}

void ac97_update(void) {
    if (!g_ac97_initialized) return;

    uint8_t civ = port_inb((uint16_t)(g_nabm_base + AC97_NABM_CIV));

    static uint8_t last_civ = 0xFF;
    static uint32_t stall   = 0;

    if (civ == last_civ) {
        stall++;
    } else {
        stall = 0;
        last_civ = civ;
    }

    /* Only a halted engine needs a kick. CIV can legitimately sit still
     * for longer than one 21 ms buffer (QEMU advances it in bursts), and
     * kicking a running engine refilled all 32 buffers - mostly with
     * silence - which was heard as long gaps. A halt at LVI means that
     * nothing was left to play: it resumes once LVI moves (below). */
    if (stall > 250 && civ != g_last_valid && (port_inb((uint16_t)(g_nabm_base + AC97_NABM_POSR)) & 0x01)) {
        ac97_kick();
        stall = 0;
        return;
    }

    /*
     * current_lead = how many already-queued buffers remain ahead of
     * what hardware is currently playing (civ). We want to keep at
     * least g_target_ahead buffers of headroom queued at all times.
     *
     * PREVIOUS BUG (already fixed before this change): the old check
     * computed `dist` backwards and broke out of the loop when the
     * queue was nearly empty instead of nearly full.
     *
     * SECOND BUG (also already fixed): this loop used to call
     * audio_mix_streams() and then unconditionally advance g_last_valid
     * even when the player had nothing real to give, marking silent
     * buffers "valid" and racing far ahead of the decoder.
     *
     * THIRD BUG (fixed by this change, in audio.h/audio.c): even after
     * both of the above fixes, the player itself only ever kept 2
     * buffers of decoded lookahead (front+back double-buffer) against
     * a g_target_ahead of 4. That is a structural, not transient,
     * shortfall - there was no scheduling delay or disk hiccup so small
     * that it wouldn't outrun a 2-buffer cushion sooner or later, which
     * is why the underrun log kept firing continuously rather than
     * occasionally. The player now keeps AUDIO_RING_SIZE (4) buffers
     * of lookahead, matching g_target_ahead exactly, and
     * audio_player_update() can refill more than one slot per call to
     * catch back up quickly after any delay - see the comments in
     * audio.h (AUDIO_RING_SIZE) and audio.c (audio_player_update()).
     */
    for (;;) {
        uint8_t current_lead = (uint8_t)((g_last_valid + AC97_BD_COUNT - civ) % AC97_BD_COUNT);
        if (current_lead >= g_target_ahead) break;   // already have enough headroom

        uint8_t next = (g_last_valid + 1) % AC97_BD_COUNT;

        /* Never let LVI catch up to / lap CIV - keep at least one
         * buffer of physical separation so we're never writing into
         * the descriptor the hardware is actively reading right now. */
        uint8_t next_lead = (uint8_t)((next + AC97_BD_COUNT - civ) % AC97_BD_COUNT);
        if (next_lead == 0) break;

        // Don't queue a buffer we already know will just be silence -
        // wait for the decoder instead of racing ahead of it.
        if (!ac97_player_has_data()) break;

        audio_manager_pull_samples(g_audio_buffers[next], AC97_FRAMES_PER_BUFFER);
        g_last_valid = next;
        port_outb(g_nabm_base + AC97_NABM_POLVI, g_last_valid);
    }
}

void ac97_kick(void) {
    if (!g_ac97_initialized) return;
    if (ADEBUG) serial_write_str("AC97: kick\n");

    ac97_stop();

    /* Restart like ac97_start(): a few buffers ahead, not all 32. */
    g_last_valid = 0;
    for (int i = 0; i < AUDIO_RING_SIZE; i++) {
        audio_manager_pull_samples(g_audio_buffers[i], AC97_FRAMES_PER_BUFFER);
        g_last_valid = (uint8_t)i;
    }

    port_outb(g_nabm_base + AC97_NABM_POLVI, g_last_valid);
    port_outb(g_nabm_base + AC97_NABM_POCR, AC97_POCR_RPBM);
}

void ac97_set_sample_rate(uint32_t rate_hz) {
    if (!g_ac97_initialized) return;
    if (!g_vra_supported) {
        serial_write_str("AC97: VRA not supported, ignoring rate change\n");
        return;
    }
    if (rate_hz < 8000)  rate_hz = 8000;
    if (rate_hz > 48000) rate_hz = 48000;
    ac97_mixer_write(AC97_NAM_PCM_FRONT_DAC_RATE, (uint16_t)rate_hz);
    serial_write_str("AC97: DAC rate=");
    serial_write_dec(rate_hz);
    serial_write_str(" Hz\n");
}

/* ============================================================
 * audio_hw_driver_t registration
 *
 * This is the ONLY place ac97_driver.c exposes itself to the rest of
 * the kernel as "an audio device". audio.c never calls ac97_init()
 * etc. by name - it registers this struct with audio_manager and the
 * manager calls through the function pointers instead. Adding a
 * second sound chip means writing another one of these, not editing
 * audio.c.
 * ============================================================ */

static const audio_hw_driver_t ac97_driver = {
    .name            = "AC97",
    .init            = ac97_init,
    .start           = ac97_start,
    .update          = ac97_update,
    .set_sample_rate = ac97_set_sample_rate,
    .shutdown        = NULL,   /* no controlled power-down path yet */
};

const audio_hw_driver_t* ac97_get_driver(void) {
    return &ac97_driver;
}
