#include "x86_64/nv_disp.h"
#include "x86_64/nv_gpu.h"
#include "x86_64/pmm.h"
#include "x86_64/scheduler.h"
#include "graphics.h"
#include "serial.h"
#include "string.h"
#include "time.h"
#include <stdarg.h>

/*
 * The display engine of NVIDIA's Turing cards: modes, refresh rates and several screens, through GSP-RM.
 * The formats are in nv_disp_fmt.c. Order of things, as nouveau does them (r535.c, dispnv50/disp.c):
 *
 *   nv_disp_start: only asks GSP-RM: which outputs there are, what is plugged in, the EDIDs, what a DisplayPort
 *     screen can take. The firmware's picture stays.
 *   open_engine (the first mode): instance memory in VRAM with the context DMAs the channels name memory by, the
 *     display object, the core channel and one window channel per head. The core channel starts with no head on,
 *     so its first update ends the firmware's picture on every screen.
 *   nv_set_mode: head off, a SOR (output driver) for the output, HDMI or DisplayPort set up by GSP-RM, the head's
 *     timings, then the window with the picture and the core channel together. The core channel writes a
 *     notifier when the card has done it.
 *
 * Head n shows output n of g.out and uses window 2n.
 *
 * Not done: HDMI above 340 MHz (scrambling is set up over I2C), several streams on one DisplayPort cable,
 * compression (DSC), more than 8 bits a colour, plugging a screen in later.
 */

#define H_DISP_COMMON 0x00730000u
#define H_DISP        ((uint32_t)NV_CLASS_DISP_TU << 16)

#define CORE_USER      0x680000u
#define WINDOW_USER(w) (0x690000u + (w) * 0x1000u)
#define USER_PUT       0u
#define USER_GET       4u
#define PUSH_WORDS     (0x1000u / 4u)
#define DONE_MS        2000u

// In the instance memory, behind the handle table.
#define INST_SYNC 0x1000u
#define INST_VRAM 0x1020u
// In the 16 KiB page run after it.
#define MEM_SYNC  0x0000u
#define MEM_OLUT  0x1000u
#define MEM_ILUT  0x4000u
#define MEM_SIZE  0x8000u

typedef struct {
    uint32_t user;                          // its registers
    uint32_t* push;                         // one page of system memory
    uint32_t put;                           // words
} channel_t;

typedef struct {
    uint32_t id;                            // one bit
    nv_disp_link_t link;
    bool on;
    uint32_t sor;
    uint64_t picture, old_picture;          // VRAM; 0 = none
    edid_mode_t mode;                       // of `picture`
} output_t;

static struct {
    gpu_adapter_t* a;
    void (*print)(const char* text);
    bool common, open, broken, owners_set;
    output_t out[GPU_MAX_HEADS];
    uint32_t count;
    uint32_t sors_used;
    uint64_t inst, mem;
    channel_t core, window[GPU_MAX_HEADS];
} g;

static void say(const char* fmt, ...) {
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (g.print) { g.print(line); serial_write_str(line); }
    else nv_rm_say(line);
}

static volatile uint32_t* vram(uint64_t off) { return (volatile uint32_t*)(g.a->aperture + off); }
static void flush(void) { __asm__ volatile("sfence" ::: "memory"); }

static void* ask(uint32_t cmd, const void* params, uint32_t size, const char* what) {
    return nv_rm_ask(H_DISP_COMMON, cmd, params, size, what);
}

/* ------------------------------------------------------------ DisplayPort's side channel */

static bool aux(uint32_t id, uint32_t cmd, uint32_t addr, uint8_t* data, uint32_t bytes) {
    nv_ctrl_dp_aux_t p;
    memset(&p, 0, sizeof(p));
    p.id = id;
    p.cmd = cmd;
    p.addr = addr;
    p.addr_only = bytes == 0;
    p.size = bytes ? bytes - 1u : 0;
    const bool read = (cmd & 3u) == 1u;
    if (!read) memcpy(p.data, data, bytes);
    for (uint32_t tries = 0; tries < 8u; tries++) {
        uint32_t error;
        const nv_ctrl_dp_aux_t* r = nv_rm_ask_status(H_DISP_COMMON, NV_CTRL_DP_AUX, &p, sizeof(p), "DisplayPort AUX", &error);
        if (!r) return false;
        if (!error && r->reply == 0) {
            if (read) memcpy(data, r->data, bytes);
            return true;
        }
        if (error && !r->retry_ms) return false;
        sleep(error && r->retry_ms < 1000u ? r->retry_ms : 2u);     // the screen said "not now"
    }
    return false;
}

static bool edid_over_aux(uint32_t id, uint8_t* out, uint32_t* bytes) {
    *bytes = 0;
    for (uint32_t block = 0; block < 4u && (block == 0 || block <= out[126]); block++) {
        uint8_t at = (uint8_t)((block & 1u) * EDID_BLOCK), segment = (uint8_t)(block / 2u);
        if (segment && !aux(id, NV_AUX_I2C_WRITE | NV_AUX_I2C_MOT, 0x30, &segment, 1)) break;
        if (!aux(id, NV_AUX_I2C_WRITE | NV_AUX_I2C_MOT, 0x50, &at, 1)) break;
        bool ok = true;
        for (uint32_t i = 0; i < EDID_BLOCK && ok; i += 16u)
            ok = aux(id, NV_AUX_I2C_READ | (i + 16u < EDID_BLOCK ? NV_AUX_I2C_MOT : 0), 0x50,
                     out + *bytes + i, 16u);
        if (!ok) break;
        *bytes += EDID_BLOCK;
    }
    return *bytes != 0;
}

static bool dp_caps(output_t* o) {
    uint8_t d[16], more[16];
    if (!aux(o->id, NV_AUX_NATIVE_READ, 0x000, d, 16)) return false;
    if ((d[14] & 0x80u) && aux(o->id, NV_AUX_NATIVE_READ, 0x2200, more, 16) && more[0] >= d[0] && more[1])
        memcpy(d, more, 14);                // since 1.3: the real capabilities are there
    nv_ctrl_dp_caps_t p;
    memset(&p, 0, sizeof(p));
    p.sor = 0xFFFFFFFFu;
    const nv_ctrl_dp_caps_t* r = ask(NV_CTRL_DP_CAPS, &p, sizeof(p), "DisplayPort capabilities");
    if (!r) return false;
    static const uint8_t rates[8] = { 0, 0x06, 0x0A, 0x14, 0x1E };
    const uint32_t card = rates[r->max_rate & 7u], lanes = d[2] & 0x1Fu;
    o->link.increased_watermark = r->increased_watermark != 0;
    o->link.enhanced = (d[2] & 0x80u) != 0;
    o->link.dp.bw = d[1] < card ? d[1] : card;
    o->link.dp.lanes = lanes >= 4u ? 4u : lanes;
    return o->link.dp.bw >= 6u && lanes;
}

/* ------------------------------------------------------------ what is there */

static bool look_at(uint32_t id, output_t* o, edid_t* edid) {
    static uint8_t data[2048];
    uint32_t bytes = 0;
    memset(o, 0, sizeof(*o));
    memset(edid, 0, sizeof(*edid));
    nv_ctrl_disp_or_t q = { .id = id };
    const nv_ctrl_disp_or_t* info = ask(NV_CTRL_DISP_OR_INFO, &q, sizeof(q), "output");
    if (!info || info->type != NV_OR_TYPE_SOR) return false;
    o->id = id;
    o->link.protocol = info->protocol;
    const bool dp = nv_disp_is_dp(&o->link);
    if (!dp && info->protocol != NV_OR_TMDS_A && info->protocol != NV_OR_TMDS_B &&
        info->protocol != NV_OR_TMDS_DUAL) return false;

    nv_ctrl_disp_connected_t c = { .mask = id };
    const nv_ctrl_disp_connected_t* there = ask(NV_CTRL_DISP_CONNECTED, &c, sizeof(c), "screen");
    if (!there || !(there->mask & id)) return false;

    if (dp) {
        if (!dp_caps(o)) { say("  output 0x%x: the DisplayPort screen does not answer\n", id); return false; }
        edid_over_aux(id, data, &bytes);
    }
    if (!bytes) {
        nv_ctrl_disp_edid_t e;
        memset(&e, 0, sizeof(e));
        e.id = id;
        const nv_ctrl_disp_edid_t* r = ask(NV_CTRL_DISP_EDID, &e, sizeof(e), "EDID");
        if (r && r->size <= sizeof(data)) { bytes = r->size; memcpy(data, r->data, bytes); }
    }
    if (!bytes || !edid_parse(data, bytes, edid)) {
        say("  output 0x%x: the screen does not say what it can show\n", id);
        return false;
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < edid->mode_count; i++)
        if (nv_disp_mode_ok(&o->link, edid, &edid->modes[i]) &&
            (uint64_t)edid->modes[i].width * edid->modes[i].height * 4u <= g.a->aperture_size / 4u)
            edid->modes[kept++] = edid->modes[i];
    edid->mode_count = kept;
    return kept != 0;
}

static bool ask_outputs(void) {
    if (!g.common) {
        if (nv_rm_new(0, H_DISP_COMMON, NV_CLASS_DISP_COMMON, NULL, 0, "display")) return false;
        g.common = true;
    }
    nv_ctrl_disp_static_t s;
    memset(&s, 0, sizeof(s));
    const nv_ctrl_disp_static_t* info = nv_rm_ask_internal(NV_CTRL_DISP_STATIC_INFO, &s, sizeof(s), "display info");
    if (!info) return false;
    const uint32_t windows = info->window_mask;
    nv_ctrl_dp_manual_t manual = { 0 };
    ask(NV_CTRL_DP_MANUAL, &manual, sizeof(manual), "manual DisplayPort");
    nv_ctrl_disp_heads_t n = { 0 };
    const nv_ctrl_disp_heads_t* nr = ask(NV_CTRL_DISP_NUM_HEADS, &n, sizeof(n), "heads");
    if (!nr) return false;
    const uint32_t total = nr->heads;
    nv_ctrl_disp_head_mask_t m = { 0 };
    const nv_ctrl_disp_head_mask_t* mr = ask(NV_CTRL_DISP_HEAD_MASK, &m, sizeof(m), "head mask");
    if (!mr) return false;
    uint32_t heads = 0;                     // from 0 on, each with its window
    while (heads < GPU_MAX_HEADS && heads < total && (mr->mask >> heads & 1u) && (windows >> (heads * 2u) & 1u)) heads++;
    nv_ctrl_disp_supported_t all = { 0 };
    const nv_ctrl_disp_supported_t* ar = ask(NV_CTRL_DISP_SUPPORTED, &all, sizeof(all), "outputs");
    if (!ar || !heads) return false;
    const uint32_t outputs = ar->mask;

    uint32_t lit = 0, first_lit = 0;        // the outputs that show the firmware's picture
    for (uint32_t h = 0; h < total && h < 8u; h++) {
        nv_ctrl_disp_active_t q = { .head = h };
        const nv_ctrl_disp_active_t* r = ask(NV_CTRL_DISP_ACTIVE, &q, sizeof(q), "active output");
        if (!r || !r->id) continue;
        lit |= r->id;
        if (!first_lit) first_lit = r->id;
    }
    say("  %u heads, outputs 0x%x, the firmware uses 0x%x\n", total, outputs, lit);

    // The lit ones first: number 0 becomes the main screen.
    g.count = 0;
    for (uint32_t pass = 0; pass < 3u; pass++)
        for (uint32_t bit = 0; bit < 32u && g.count < heads; bit++) {
            const uint32_t id = 1u << bit;
            const uint32_t when = id == first_lit ? 0u : (lit & id) ? 1u : 2u;
            if (!(outputs & id) || when != pass) continue;
            gpu_head_t* head = &g.a->heads[g.count];
            if (!look_at(id, &g.out[g.count], &head->edid)) continue;
            head->connected = true;
            const output_t* o = &g.out[g.count++];
            const edid_mode_t* own = edid_preferred(&head->edid);
            say("  screen %u: %s on output 0x%x (%s), %u modes, its own %ux%u at %u Hz\n", g.count,
                head->edid.name[0] ? head->edid.name : "no name", id,
                nv_disp_is_dp(&o->link) ? "DisplayPort" : head->edid.hdmi ? "HDMI" : "DVI", head->edid.mode_count,
                own->width, own->height, (own->refresh_mhz + 500u) / 1000u);
        }
    if (g.count && lit && g.out[0].id != first_lit)
        say("  the screen the PC started on does not say enough about itself; it will go dark\n");
    return g.count != 0;
}

/* ------------------------------------------------------------ channels */

static bool wait_get(const channel_t* ch, uint32_t least, uint32_t most) {
    const uint64_t end = time_get_uptime_ms() + DONE_MS;
    for (;;) {
        const uint32_t get = (nv_rd32(g.a, ch->user + USER_GET) & 0xFFCu) >> 2;
        if (get >= least && get <= most) return true;
        if (time_get_uptime_ms() >= end) return false;
        sleep(1);
    }
}

static void put(channel_t* ch) {
    flush();
    nv_wr32(g.a, ch->user + USER_PUT, ch->put << 2);
}

// Every call waits until the channel is empty, so there is always room up to the end of the page.
static bool send(channel_t* ch, const nv_dpush_t* p) {
    if (p->overflow || p->count + 8u > PUSH_WORDS) return false;
    if (!wait_get(ch, ch->put, ch->put)) { say("  a display channel is stuck\n"); return false; }
    if (ch->put + p->count + 8u > PUSH_WORDS) {
        ch->push[ch->put] = NV_DPUSH_JUMP;  // back to the start
        ch->put = 0;
        put(ch);
        if (!wait_get(ch, 0, 0)) { say("  a display channel does not start again\n"); return false; }
    }
    memcpy(ch->push + ch->put, p->words, p->count * 4u);
    ch->put += p->count;
    put(ch);
    return true;
}

static bool open_channel(channel_t* ch, uint32_t cls, uint32_t instance, uint32_t user, const char* what) {
    if (!ch->push) ch->push = (uint32_t*)pmm_try_alloc_pages_zeroed(1);
    if (!ch->push) return false;
    ch->user = user;
    ch->put = 0;
    nv_ctrl_disp_push_t b;
    memset(&b, 0, sizeof(b));
    b.space = NV_ADDR_SYSMEM;
    b.addr = (uint64_t)(uintptr_t)ch->push;
    b.limit = 0xFFFu;
    b.snoop = 1;
    b.hclass = cls;
    b.instance = instance;
    b.valid = 1;
    if (!nv_rm_ask_internal(NV_CTRL_DISP_PUSHBUFFER, &b, sizeof(b), what)) return false;
    nv_disp_chan_alloc_t p;
    memset(&p, 0, sizeof(p));
    p.instance = instance;
    return nv_rm_new(H_DISP, cls << 16 | instance, cls, &p, sizeof(p), what) == 0;
}

static bool core_done(uint32_t windows) {
    uint32_t words[32];
    nv_dpush_t p = { words, 0, 32, false };
    volatile uint32_t* note = vram(g.mem + MEM_SYNC);
    for (uint32_t i = 0; i < 4u; i++) note[i] = 0;
    flush();
    nv_disp_core_update(&p, windows);
    if (!send(&g.core, &p)) return false;
    const uint64_t end = time_get_uptime_ms() + DONE_MS;
    while ((note[0] >> 30) != 2u) {
        if (time_get_uptime_ms() >= end) {
            say("  the display engine did not finish an update (notifier 0x%x)\n", note[0]);
            return false;
        }
        sleep(1);
    }
    return true;
}

static bool open_engine(void) {
    static uint32_t table[NV_DISP_RAMHT_SIZE / 4u], lut[NV_DISP_LUT_WORDS];
    if (!g.inst) {
        const uint64_t at = gpu_vram_alloc(g.a, NV_DISP_INST_SIZE, NV_DISP_INST_SIZE, 0);
        if (at == GPU_VRAM_INVALID) return false;
        g.inst = at;
    }
    if (!g.mem) {
        const uint64_t at = gpu_vram_alloc(g.a, MEM_SIZE, 4096, 0);
        if (at == GPU_VRAM_INVALID) return false;
        g.mem = at;
    }
    // Handles the channels use for memory: the notifier page and all of the VRAM. Channel 0 is the core,
    // 1 + w window w.
    uint32_t dma[6];
    memset(table, 0, sizeof(table));
    for (uint32_t ch = 0; ch <= g.count; ch++) {
        const uint32_t chid = ch ? 1u + (ch - 1u) * 2u : 0u;
        nv_disp_ramht_insert(table, chid, nv_rm_client(), NV_DISP_H_SYNC, INST_SYNC);
        nv_disp_ramht_insert(table, chid, nv_rm_client(), NV_DISP_H_VRAM, INST_VRAM);
    }
    for (uint32_t i = 0; i < NV_DISP_INST_SIZE / 4u; i++) vram(g.inst)[i] = i < NV_DISP_RAMHT_SIZE / 4u ? table[i] : 0;
    nv_disp_ctxdma(dma, g.mem + MEM_SYNC, g.mem + MEM_SYNC + 0xFFFu);
    for (uint32_t i = 0; i < 6u; i++) vram(g.inst + INST_SYNC)[i] = dma[i];
    nv_disp_ctxdma(dma, 0, (g.a->vram_size ? g.a->vram_size : g.a->aperture_size) - 1u);
    for (uint32_t i = 0; i < 6u; i++) vram(g.inst + INST_VRAM)[i] = dma[i];
    nv_disp_lut(lut, false);
    for (uint32_t i = 0; i < NV_DISP_LUT_WORDS; i++) vram(g.mem + MEM_OLUT)[i] = lut[i];
    nv_disp_lut(lut, true);
    for (uint32_t i = 0; i < NV_DISP_LUT_WORDS; i++) vram(g.mem + MEM_ILUT)[i] = lut[i];
    flush();
    if (vram(g.inst + INST_SYNC)[0] != 0x45u) { say("  the display's memory does not read back\n"); return false; }

    nv_ctrl_disp_inst_t w = { g.inst, NV_DISP_INST_SIZE, NV_ADDR_FBMEM, NV_MEMORY_WRITECOMBINED };
    if (!nv_rm_ask_internal(NV_CTRL_DISP_WRITE_INST_MEM, &w, sizeof(w), "display memory")) return false;
    if (nv_rm_new(0, H_DISP, NV_CLASS_DISP_TU, NULL, 0, "display engine")) return false;
    if (!open_channel(&g.core, NV_CLASS_DISP_CORE_TU, 0, CORE_USER, "core channel")) return false;
    for (uint32_t h = 0; h < g.count; h++)
        if (!open_channel(&g.window[h], NV_CLASS_DISP_WNDW_TU, h * 2u, WINDOW_USER(h * 2u), "window channel")) return false;

    uint32_t words[96];
    nv_dpush_t p = { words, 0, 96, false };
    nv_disp_core_init(&p);
    if (!send(&g.core, &p)) return false;
    say("  display engine: core channel and %u windows\n", g.count);
    return true;
}

/* ------------------------------------------------------------ modes */

static void infoframe(uint32_t head, const edid_mode_t* m) {
    const uint32_t base = 0x6F0000u + head * 0x400u;
    uint32_t f[5];
    nv_wr32(g.a, base + 0x100u, nv_rd32(g.a, base + 0x100u) & ~1u);     // the vendor's
    nv_wr32(g.a, base, nv_rd32(g.a, base) & ~1u);
    if (!m) return;
    nv_hdmi_avi(m, f);
    for (uint32_t i = 0; i < 5u; i++) nv_wr32(g.a, base + 8u + i * 4u, f[i]);
    nv_wr32(g.a, base, nv_rd32(g.a, base) | 1u);
}

static bool off(uint32_t head) {
    output_t* o = &g.out[head];
    if (!o->on) return true;
    uint32_t words[32], more[32];
    nv_dpush_t core = { words, 0, 32, false }, win = { more, 0, 32, false };
    if (!nv_disp_is_dp(&o->link) && g.a->heads[head].edid.hdmi) infoframe(head, NULL);
    nv_disp_core_head_off(&core, head, o->sor);
    nv_disp_window_off(&win);
    nv_disp_window_update(&win, head * 2u);
    const bool ok = send(&g.core, &core) && send(&g.window[head], &win) && core_done(1u << (head * 2u));
    g.sors_used &= ~(1u << o->sor);
    o->on = false;
    return ok;
}

static bool take_sor(output_t* o) {
    nv_ctrl_disp_sor_t p;
    memset(&p, 0, sizeof(p));
    p.id = o->id;
    p.exclude = (uint8_t)g.sors_used;
    const nv_ctrl_disp_sor_t* r = ask(NV_CTRL_DISP_ASSIGN_SOR, &p, sizeof(p), "output driver");
    if (!r) return false;
    for (uint32_t i = 0; i < 4u; i++)
        if (r->tagged[i].mask & o->id) {
            o->sor = i;
            g.sors_used |= 1u << i;
            return true;
        }
    say("  no output driver is free\n");
    return false;
}

static bool train(uint32_t id, const nv_dp_link_t* l, bool enhanced) {
    nv_ctrl_dp_train_t p;
    memset(&p, 0, sizeof(p));
    p.id = id;
    p.cmd = 1u << 0 | 1u << 1 | 1u << 13;               // lanes, rate, repeaters on the way
    if (enhanced) p.cmd |= 1u << 7;                     // enhanced framing
    p.data = l->lanes | l->bw << 8;
    for (uint32_t tries = 0; tries < 3u; tries++) {
        uint32_t error;
        const nv_ctrl_dp_train_t* r = nv_rm_ask_status(H_DISP_COMMON, NV_CTRL_DP_TRAIN, &p, sizeof(p), "DisplayPort link", &error);
        if (!r) return false;
        if (!error) return !r->err;
        if (!r->retry_ms || r->retry_ms > 2000u) return false;
        sleep(r->retry_ms);                 // the screen is not ready yet
    }
    return false;
}

static bool dp_on(uint32_t head, output_t* o, const edid_mode_t* m) {
    uint8_t power = 1;
    aux(o->id, NV_AUX_NATIVE_WRITE, 0x600, &power, 1);
    sleep(2);
    nv_dp_link_t links[12];
    const uint32_t n = nv_dp_links(&o->link.dp, m, links);
    for (uint32_t i = 0; i < n; i++) {
        nv_dp_stream_t s;
        if (!nv_dp_stream(&links[i], m, o->link.enhanced, o->link.increased_watermark, &s)) continue;
        if (!train(o->id, &links[i], o->link.enhanced)) continue;
        nv_ctrl_dp_stream_t p;
        memset(&p, 0, sizeof(p));
        p.head = head;
        p.sor = o->sor;
        p.link = o->link.protocol == NV_OR_DP_B;
        p.override = 1;
        p.hblank = s.hblank;
        p.vblank = s.vblank;
        p.sst.enhanced = o->link.enhanced;
        p.sst.tu = 64;
        p.sst.watermark = s.watermark;
        if (!ask(NV_CTRL_DP_STREAM, &p, sizeof(p), "DisplayPort stream")) return false;
        say("  DisplayPort: %u lanes at %u.%02u Gbit/s\n", links[i].lanes, links[i].bw * 27u / 100u,
            links[i].bw * 27u % 100u);
        return true;
    }
    say("  the DisplayPort link does not come up\n");
    return false;
}

static bool hdmi_on(uint32_t head, output_t* o, const edid_t* e, const edid_mode_t* m) {
    nv_ctrl_disp_hdmi_t p = { .id = o->id, .enable = 1 };
    if (!ask(NV_CTRL_DISP_HDMI_ENABLE, &p, sizeof(p), "HDMI")) return false;
    nv_ctrl_disp_hdmi_caps_t caps = { .id = o->id, .caps = e->scdc ? NV_HDMI_CAPS_SCDC : 0 };
    ask(NV_CTRL_DISP_HDMI_CAPS, &caps, sizeof(caps), "HDMI capabilities");
    infoframe(head, m);
    return true;
}

static bool on(uint32_t head, const edid_mode_t* m, uint64_t picture, uint32_t pitch) {
    output_t* o = &g.out[head];
    const edid_t* e = &g.a->heads[head].edid;
    nv_disp_raster_t r;
    if (!nv_disp_raster(m, &r) || !take_sor(o)) return false;
    uint32_t protocol = o->link.protocol;
    if (nv_disp_is_dp(&o->link)) {
        if (!dp_on(head, o, m)) goto failed;
    } else {
        if (e->hdmi && !hdmi_on(head, o, e, m)) goto failed;
        if (protocol == NV_OR_TMDS_DUAL && (e->hdmi || m->pixel_khz < NV_DVI_MAX_KHZ)) protocol = NV_OR_TMDS_A;
    }
    uint32_t words[96], more[64];
    nv_dpush_t core = { words, 0, 96, false }, win = { more, 0, 64, false };
    nv_disp_core_head_on(&core, head, o->sor, protocol, o->id, &r);
    if (!g.owners_set) {
        // On their own, not together with a window: the card refuses it otherwise.
        nv_disp_core_owners(&core);
        if (!send(&g.core, &core) || !core_done(0)) goto failed;
        g.owners_set = true;
        core.count = 0;
    }
    nv_disp_core_lut(&core, head, g.mem + MEM_OLUT);
    nv_disp_window_on(&win, m->width, m->height, pitch, picture, g.mem + MEM_ILUT);
    nv_disp_window_update(&win, head * 2u);
    if (!send(&g.core, &core) || !send(&g.window[head], &win)) goto failed;
    o->on = true;                           // from here on off() has something to undo
    return core_done(1u << (head * 2u));
failed:
    g.sors_used &= ~(1u << o->sor);
    return false;
}

static void free_picture(uint64_t* at) {
    if (*at) gpu_vram_free(g.a, *at);
    *at = 0;
}

static bool nv_set_mode(gpu_adapter_t* a, uint32_t head, const edid_mode_t* mode, uint64_t* offset, uint32_t* pitch) {
    if (g.a != a || g.broken || head >= g.count) return false;
    output_t* o = &g.out[head];
    // The picture before the last one of each screen: nobody draws there any more.
    for (uint32_t h = 0; h < g.count; h++) free_picture(&g.out[h].old_picture);
    const uint32_t row = (mode->width * 4u + 255u) & ~255u;
    const uint64_t bytes = (uint64_t)row * mode->height;
    const uint64_t at = gpu_vram_alloc(a, bytes, 65536, 0);
    if (at == GPU_VRAM_INVALID) { say("  no video memory for %ux%u\n", mode->width, mode->height); return false; }
    for (uint64_t i = 0; i < bytes / 8u; i++) ((volatile uint64_t*)vram(at))[i] = 0;
    flush();
    if (!nv_rm_take(a, 3000)) { gpu_vram_free(a, at); return false; }
    bool ok = true;
    if (!g.open) {
        // A half-made engine is not tried again.
        ok = g.open = open_engine();
        g.broken = !ok;
        a->firmware_picture = false;
    }
    if (ok) ok = off(head) && on(head, mode, at, row);
    if (!ok && o->picture && !g.broken) {   // back to the mode before
        const uint32_t before = (o->mode.width * 4u + 255u) & ~255u;
        if (!off(head) || !on(head, &o->mode, o->picture, before)) say("  the mode before does not come back\n");
    }
    nv_bar1_keep_physical(a);
    nv_rm_give();
    if (!ok) {
        say("  %ux%u at %u Hz did not work\n", mode->width, mode->height, (mode->refresh_mhz + 500u) / 1000u);
        gpu_vram_free(a, at);
        return false;
    }
    o->old_picture = o->picture;
    o->picture = at;
    o->mode = *mode;
    *offset = at;
    *pitch = row;
    return true;
}

static void nv_head_off(gpu_adapter_t* a, uint32_t head) {
    if (g.a != a || head >= g.count || !g.open || !nv_rm_take(a, 3000)) return;
    off(head);
    nv_bar1_keep_physical(a);
    nv_rm_give();
    free_picture(&g.out[head].old_picture);
    g.out[head].old_picture = g.out[head].picture;
    g.out[head].picture = 0;
}

bool nv_disp_ready(gpu_adapter_t* a) { return a && g.a == a && (a->caps & GPU_CAP_MODESET); }

bool nv_disp_start(gpu_adapter_t* a, void (*print)(const char* text)) {
    if (nv_disp_ready(a)) return true;
    if (g.a && g.a != a) return false;
    const uint32_t chipset = (nv_rd32(a, NV_PMC_BOOT_0) >> 20) & 0x1FFu;
    g.a = a;
    g.print = print;
    say("\nDisplay driver: the card's outputs\n");
    bool ok = false;
    if (chipset < 0x162u || chipset > 0x168u) say("  only for Turing cards (RTX 20, GTX 16)\n");
    else if (!a->scanout_in_vram) say("  the screen is not on this card\n");
    else if (!nv_rm_take(a, 3000)) say("  GSP-RM is not running, or busy\n");
    else {
        ok = ask_outputs();
        nv_bar1_keep_physical(a);
        nv_rm_give();
        if (!ok) say("  no screen the driver can use\n");
    }
    g.print = NULL;
    if (!ok) { g.a = NULL; return false; }
    a->set_mode = nv_set_mode;
    a->head_off = nv_head_off;
    a->head_count = g.count;
    a->main_head = 0;
    a->edid_modes_only = true;
    a->firmware_picture = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    a->caps |= GPU_CAP_MODESET;
    return true;
}
