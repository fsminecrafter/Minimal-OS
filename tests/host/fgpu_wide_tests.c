// The AVX2 code of FarcadeGL against the plain code: the results have to be the same bit for bit.
//   sampling: fgpu_texture_sample_avx2() and fgpu_texture_op_avx2() against the *_batch() functions
//   drawing:  fragments in blocks of eight against one after another (the SSE4.1 programs), with
//             random depth, stencil, alpha test and blending
// Usage: fgpu_wide_tests [rounds] [seed]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "x86_64/fgpu_raster.h"
#include "x86_64/fgpu_shader.h"
#include "x86_64/fgpu_jit_x64.h"
#include "fglsl.h"

static uint64_t rng = 1;
static uint32_t rnd(void) { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(rng >> 33); }
static uint32_t below(uint32_t n) { return rnd() % n; }
static float between(float a, float b) { return a + (b - a) * (float)(rnd() & 0xFFFFFF) / 16777216.0f; }
static bool chance(uint32_t one_in) { return below(one_in) == 0; }
static int failures;

static bool same(const float* a, const float* b, int n) {       // any NaN equals any NaN
    for (int i = 0; i < n; i++) if (memcmp(&a[i], &b[i], 4) && !(a[i] != a[i] && b[i] != b[i])) return false;
    return true;
}

static float odd_number(void) {
    static const float v[] = { 0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 65535.9f, 65536.0f, -65536.0f, 1e9f, -1e9f, 1e38f, 3e38f, 1e-40f };
    uint32_t i = below(sizeof(v) / sizeof(v[0]) + 3);
    if (i < sizeof(v) / sizeof(v[0])) return v[i];
    return i & 1 ? __builtin_nanf("") : rnd() & 1 ? __builtin_inff() : -__builtin_inff();
}

static fgpu_texture_t random_texture(void) {
    fgpu_texture_t t;
    memset(&t, 0, sizeof(t));
    t.width = chance(2) ? 1u << below(8) : 1 + below(150);
    t.height = chance(2) ? 1u << below(8) : 1 + below(150);
    t.pitch = t.width + (chance(3) ? below(9) : 0);
    uint64_t total;
    uint32_t levels = fgpu_mip_layout(t.width, t.height, t.pitch, t.mip_offset, &total);
    uint32_t* px = malloc((size_t)total * 4);
    t.depth = chance(6);
    for (uint64_t i = 0; i < total; i++) {
        float f = between(0.0f, 1.0f);
        if (t.depth) memcpy(&px[i], &f, 4);
        else px[i] = rnd() ^ rnd() << 16;
    }
    t.pixels = px;
    t.mip_count = chance(3) ? below(2) : 1 + below(levels);
    t.flags = rnd() & FGPU_TEXTURE_FLAGS_KNOWN;
    if (chance(3)) t.lod_bias = between(-3.0f, 3.0f);
    if (chance(3)) t.min_lod = between(-2.0f, 4.0f);
    if (chance(3)) t.max_lod = between(-1.0f, 8.0f);
    return t;
}

static void test_sampling(int rounds) {
    static const uint32_t ops[] = { FGPU_SOP_TEX, FGPU_SOP_TEXL, FGPU_SOP_TEXB, FGPU_SOP_TEXF };
    int bad = 0;
    for (int r = 0; r < rounds; r++) {
        fgpu_texture_t t = random_texture();
        for (int k = 0; k < 60; k++) {
            uint32_t op = ops[below(4)];
            bool quads = rnd() & 1, whole = op == FGPU_SOP_TEXF;
            float u[8], v[8], w[8], a[32], b[32];
            float u0 = between(-3, 3), v0 = between(-3, 3), d = between(0, 1) * (chance(2) ? 1.0f : 0.02f);
            for (int l = 0; l < 8; l++) {
                u[l] = whole ? between(-3, (float)t.width + 3) : u0 + between(-d, d);
                v[l] = whole ? between(-3, (float)t.height + 3) : v0 + between(-d, d);
                w[l] = between(-3, 9);
                if (chance(20)) u[l] = odd_number();
                if (chance(20)) v[l] = odd_number();
                if (chance(20)) w[l] = odd_number();
            }
            bool done;
            if (op == FGPU_SOP_TEX) {
                fgpu_texture_sample_batch(&t, u, v, 8, quads, a);
                done = fgpu_texture_sample_avx2(&t, u, v, quads, b);
            } else {
                fgpu_texture_op_batch(&t, op, u, v, w, 8, quads, a);
                done = fgpu_texture_op_avx2(&t, op, u, v, w, quads, b);
            }
            if (done && same(a, b, 32)) continue;
            if (bad++ < 5) {
                printf("FAIL sampling: op %u quads %d %ux%u levels %u flags %03x depth %u%s\n", op, quads, t.width, t.height,
                       t.mip_count, t.flags, t.depth, done ? "" : " not done");
                for (int i = 0; i < 32; i++) if (!same(&a[i], &b[i], 1))
                    printf("  lane %d channel %d: %.9g, plain %.9g (u %g v %g w %g)\n", i % 8, i / 8, b[i], a[i], u[i % 8], v[i % 8], w[i % 8]);
            }
        }
        free((void*)t.pixels);
    }
    failures += bad;
    printf("sampling: %d textures, %d differences\n", rounds, bad);
}

enum { W = 97, H = 71 };
typedef struct { uint32_t color[W * H]; float depth[W * H]; uint8_t stencil[W * H]; } picture_t;

static const char* k_vs =
    "layout(location = 0) in vec4 a; layout(location = 1) in vec4 b; varying vec4 c; varying vec2 t;\n"
    "void main() { gl_Position = a; c = b; t = b.xy * 3.0; }\n";
static const char* k_fs[] = {
    "varying vec4 c; varying vec2 t; void main() { gl_FragColor = c * 1.3 - 0.1; }\n",
    "varying vec4 c; varying vec2 t; uniform sampler2D s; void main() { gl_FragColor = texture2D(s, t) * c; }\n",
    "varying vec4 c; varying vec2 t; uniform sampler2D s; void main() { vec4 p = texture2D(s, t); if (p.r < 0.4) discard; gl_FragColor = p + c; }\n",
};
enum { PROGRAMS = sizeof(k_fs) / sizeof(k_fs[0]) };
static fgpu_program_t programs[PROGRAMS][2];        // SSE4.1, AVX2

static void random_state(fgpu_raster_state_t* rs) {
    memset(rs, 0, sizeof(*rs));
    rs->flags = (chance(2) ? FGPU_RASTER_STENCIL : 0) | (chance(3) ? FGPU_RASTER_ALPHA_TEST : 0) |
                (chance(2) ? FGPU_RASTER_ROW0_BOTTOM : 0) | (chance(2) ? FGPU_RASTER_FRONT_CW : 0);
    rs->blend_rgb = FGPU_BLEND_FUNC(below(FGPU_BLEND_FACTORS), below(FGPU_BLEND_FACTORS), below(FGPU_BLEND_EQUATIONS));
    rs->blend_alpha = FGPU_BLEND_FUNC(below(FGPU_BLEND_FACTORS), below(FGPU_BLEND_FACTORS), below(FGPU_BLEND_EQUATIONS));
    for (int i = 0; i < 4; i++) rs->blend_color[i] = between(0, 1);
    rs->color_mask = chance(3) ? below(16) : 15;
    rs->depth_func = FGPU_COMPARE_NEVER + below(8);
    rs->depth_far = 1.0f;
    rs->alpha_func = FGPU_COMPARE_NEVER + below(8);
    rs->alpha_ref = between(0, 1);
    rs->line_width = rs->point_size = 1.0f;
    for (int i = 0; i < 2; i++)
        rs->stencil[i] = (fgpu_stencil_t){ FGPU_COMPARE_NEVER + below(8), below(256), chance(2) ? 255 : below(256), chance(2) ? 255 : below(256),
                                           below(FGPU_STENCIL_OPS), below(FGPU_STENCIL_OPS), below(FGPU_STENCIL_OPS) };
}

static void test_drawing(int rounds) {
    static picture_t pic[2];
    static picture_t before;
    uint64_t triangles = 0, changed = 0;
    int bad = 0;
    for (int r = 0; r < rounds; r++) {
        fgpu_texture_t tex = random_texture();
        for (int i = 0; i < W * H; i++) {
            pic[0].color[i] = rnd() ^ rnd() << 16;
            pic[0].depth[i] = (float)below(9) / 8.0f;
            pic[0].stencil[i] = (uint8_t)below(4);
        }
        before = pic[1] = pic[0];
        bool depth = !chance(5), stencil = !chance(5), alpha = rnd() & 1, color = !chance(8);
        fgpu_pass_t* pass[2] = { fgpu_pass_create(), fgpu_pass_create() };
        for (int d = 0; d < 6; d++) {
            float v[24][8];
            for (int i = 0; i < 24; i++) {
                float w = chance(2) ? 1.0f : between(0.5f, 3.0f);
                v[i][0] = between(-1.3f, 1.3f) * w;
                v[i][1] = between(-1.3f, 1.3f) * w;
                v[i][2] = (i % 3 && chance(2) ? v[i - 1][2] / v[i - 1][3] : (float)below(9) / 4.0f - 1.0f) * w;     // some equal
                v[i][3] = w;
                for (int k = 4; k < 8; k++) v[i][k] = between(-0.2f, 1.2f);
            }
            fgpu_sources_t src;
            memset(&src, 0, sizeof(src));
            for (int a = 0; a < 2; a++)
                src.a[a] = (fgpu_attrib_source_t){ (const uint8_t*)v, sizeof(v), (uint64_t)a * 16, 32, FGPU_STREAM_FORMAT(FGPU_TYPE_FLOAT, 4), 0, { 0 } };
            fgpu_primitives_t prim = { .primitive = FGPU_PRIM_TRIANGLES, .count = 24, .instances = 1 };
            fgpu_pipeline_t p;
            static float constants[FGPU_SHADER_MAX_UNIFORMS][4];
            memset(&p, 0, sizeof(p));
            p.vp_w = W; p.vp_h = H;
            p.state = (chance(4) ? 0 : FGPU_STATE_DEPTH_TEST) | (chance(3) ? 0 : FGPU_STATE_DEPTH_WRITE) | (chance(2) ? FGPU_STATE_BLEND : 0);
            p.constants = (const float (*)[4])constants;
            p.textures[0] = tex;
            random_state(&p.rs);
            uint32_t n = below(PROGRAMS);
            for (int i = 0; i < 2; i++) {
                fgpu_target_t t = { color ? pic[i].color : NULL, W, depth ? pic[i].depth : NULL, W, W, H, alpha, stencil ? pic[i].stencil : NULL, W };
                p.shader = &programs[n][i];
                fgpu_jit_set_mode(i ? FGPU_JIT_AVX2 : FGPU_JIT_SSE41);
                fgpu_pass_draw_primitives(pass[i], &t, &p, &src, &prim, NULL, 0);
            }
        }
        for (int i = 0; i < 2; i++) {
            fgpu_jit_set_mode(i ? FGPU_JIT_AVX2 : FGPU_JIT_SSE41);
            uint32_t n = fgpu_pass_flush(pass[i]);
            if (i) triangles += n;
            fgpu_pass_destroy(pass[i]);
        }
        if (memcmp(&pic[0], &pic[1], sizeof(pic[0]))) {
            if (bad++ < 5) printf("FAIL drawing: round %d: color %s, depth %s, stencil %s\n", r, memcmp(pic[0].color, pic[1].color, sizeof(pic[0].color)) ? "differs" : "same",
                                  memcmp(pic[0].depth, pic[1].depth, sizeof(pic[0].depth)) ? "differs" : "same", memcmp(pic[0].stencil, pic[1].stencil, sizeof(pic[0].stencil)) ? "differs" : "same");
        }
        for (int i = 0; i < W * H; i++)
            changed += pic[1].color[i] != before.color[i] || pic[1].depth[i] != before.depth[i] || pic[1].stencil[i] != before.stencil[i];
        free((void*)tex.pixels);
    }
    bool drew = changed > (uint64_t)rounds * W * H / 4;       // or there was nothing to compare
    failures += bad + !drew;
    printf("drawing: %d pictures, %llu triangles, %llu%% of the pixels changed, %d differences\n", rounds, (unsigned long long)triangles,
           (unsigned long long)(changed * 100 / ((uint64_t)rounds * W * H)), bad);
}

int main(int argc, char** argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 3000;
    if (argc > 2) rng = strtoull(argv[2], NULL, 0);
    if (!(fgpu_jit_cpu_support() & FGPU_JIT_CPU_AVX2)) { printf("fgpu_wide_tests: skipped, no AVX2 here\n"); return 0; }
    for (int n = 0; n < PROGRAMS; n++) {
        static fglsl_program_t c[PROGRAMS];
        const char* why;
        if (fglsl_compile(&c[n], k_vs, k_fs[n]) != 0) { printf("shader: %s\n", c[n].error); return 1; }
        for (int i = 0; i < 2; i++) {
            if (!fgpu_program_check(c[n].words, c[n].size, &programs[n][i], &why)) { printf("check: %s\n", why); return 1; }
            fgpu_jit_set_mode(i ? FGPU_JIT_AVX2 : FGPU_JIT_SSE41);
            if (!fgpu_program_jit(&programs[n][i])) { printf("program %d does not compile\n", n); return 1; }
        }
    }
    test_sampling(rounds);
    test_drawing(rounds);
    printf("fgpu_wide_tests: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
