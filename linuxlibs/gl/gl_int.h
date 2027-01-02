// Inside libGL: objects, context, and what the files share.
#ifndef MOS_GL_INT_H
#define MOS_GL_INT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "gl_api.h"
#include "fgpu_abi.h"
#include "glsl.h"

#define ATTRIBS 16
#define UNITS 16
#define FF_UNITS 8              // texture units of the fixed pipeline
#define LIGHTS 8
#define MAX_SIZE 4096

typedef struct {
    GLuint name;
    uint8_t* data;              // the program's view; the GPU copy is made when a draw needs it
    size_t size;
    GLenum usage;
    uint32_t version;           // counts changes
    uint32_t gpu;               // FarcadeGL buffer, 0 = none
    size_t gpu_size;
    bool clean;                 // gpu == data
    int quiet;                  // draws since the last change
    uint64_t gpu_serial;        // last command buffer that used gpu
    bool mapped;
    size_t map_offset, map_length;
    GLbitfield map_access;
} buffer_t;

// Textures and renderbuffers.
#define GL_LEVELS 13            // 4096 to 1
typedef struct {
    GLuint name;
    GLenum target;
    bool renderbuffer;
    uint32_t surface;
    bool depth, stencil, alpha, mips;
    int w, h;
    GLenum format;              // internal format as given
    int levels;                 // highest level given + 1
    bool auto_mips;
    uint64_t serial;            // last command buffer that used it
    // gl_store.c: the image is kept packed, and `surface` is only there while draws use it.
    bool lazy, generated;       // generated: the smaller levels are made from level 0
    bool target_use;            // has been attached to a framebuffer
    int uploads;
    uint8_t* packed[GL_LEVELS];
    GLint min_filter, mag_filter, wrap_s, wrap_t, wrap_r, base_level, max_level, compare_mode, compare_func;
    GLfloat min_lod, max_lod, lod_bias, aniso, priority, border[4];
} texture_t;

typedef struct {
    GLuint name;
    GLint min_filter, mag_filter, wrap_s, wrap_t, wrap_r, compare_mode, compare_func;
    GLfloat min_lod, max_lod, lod_bias, aniso, border[4];
} sampler_t;

typedef struct { texture_t* t; GLint level; GLenum textarget; } attach_t;
typedef struct {
    GLuint name;
    attach_t color[8], depth, stencil;
    GLenum draw[8];
    GLenum read;
} framebuffer_t;

typedef struct {
    bool on, normalized, integer;
    GLint size;                 // GL_BGRA: 4 with bgra set
    bool bgra;
    GLenum type;
    GLsizei stride;             // as given
    const uint8_t* ptr;         // offset in `buffer`, or the program's memory
    buffer_t* buffer;
    GLuint divisor;
} array_t;

typedef struct { GLuint name; array_t a[ATTRIBS]; buffer_t* elements; } vao_t;

typedef struct {
    GLuint name;
    GLenum type;
    char* source;
    glsl_unit_t* unit;          // NULL: not compiled, or with errors
    char* log;
    int refs;                   // programs it is attached to
    bool deleted;
} shader_t;

typedef struct { int uniform, element; } location_t;

typedef struct program {
    GLuint name;
    shader_t* shaders[16];
    int nshaders;
    bool linked, deleted, validated;
    char* log;
    glsl_program_t p;
    uint32_t gpu;
    location_t* locations;
    int nlocations;
    int* first_location;        // of every uniform, -1: none (built in, block member)
    float (*regs)[4];
    int dirty_lo, dirty_hi;     // registers changed since the last SET_CONSTANTS
    int units[FGPU_TEXTURE_UNITS];      // sampler slot -> texture unit
    int kinds[FGPU_TEXTURE_UNITS];
    glsl_binding_t* bindings;
    int nbindings;
    int* builtin;               // what a gl_ uniform is (gl_fixed.c), 0 = none
    bool any_builtin;
    int block_binding[32];
    struct { buffer_t* b; uint32_t version; size_t offset; } block_seen[32];
} program_t;

typedef struct { void** v; GLuint cap, next; } table_t;       // objects by name

typedef struct shared {         // between contexts made with `share`
    int refs;
    table_t buffers, textures, renderbuffers, programs, samplers;   // programs: shaders too
    uint8_t* is_shader;
    GLuint is_shader_cap;
    size_t lazy_bytes;          // in surfaces of lazy textures
    uint8_t* scratch;
    size_t scratch_size;
} shared_t;

typedef struct { float ambient[4], diffuse[4], specular[4], position[4], direction[3], exponent, cutoff, constant, linear, quadratic; } light_t;
typedef struct { float ambient[4], diffuse[4], specular[4], emission[4], shininess; } material_t;
typedef struct { GLint mode, combine_rgb, combine_a, src_rgb[3], src_a[3], op_rgb[3], op_a[3]; float color[4], scale_rgb, scale_a; bool texgen[4]; GLenum gen_mode[4]; float gen_object[4][4], gen_eye[4][4]; bool coord_replace; } texenv_t;

typedef struct { float m[32][16]; int top; } stack_t_;

typedef struct {
    bool blend, depth_test, cull, scissor, stencil, alpha_test, fog, lighting, color_material, normalize, rescale, offset_fill,
         offset_line, offset_point, point_sprite, program_point_size, texture_2d[UNITS], light[LIGHTS], dither, multisample,
         color_sum, restart, line_smooth, line_stipple, polygon_smooth, polygon_stipple, point_smooth, srgb, debug,
         clip[8], rasterizer_discard, depth_clamp, alpha_to_coverage, sample_coverage, logic_op;
} enables_t;

typedef struct context {
    shared_t* shared;
    bool dead;
    uint32_t window;            // mosWM window, 0 = none
    int width, height;          // default framebuffer
    texture_t back, back_depth;
    texture_t front;            // the enlarged image, when the window has another size than `back`
    int show_w, show_h;         // that size, 0 = the size of `back`
    int swap_interval;
    GLenum error;
    bool debug;
    GLDEBUGPROC debug_proc;
    const void* debug_user;

    enables_t on;
    // objects
    buffer_t* array_buffer;
    buffer_t *pack_buffer, *unpack_buffer, *copy_read, *copy_write, *uniform_buffer, *other_buffer;
    struct { buffer_t* b; size_t offset, size; } uniform_bind[36];
    table_t framebuffers, vaos, queries;
    vao_t vao0, *vao;
    framebuffer_t fb0, *draw_fb, *read_fb;
    texture_t* renderbuffer;
    texture_t* tex[UNITS];
    sampler_t* sampler[UNITS];
    texture_t tex0;             // the texture named 0
    int active, client_active;
    program_t* program;
    // raster state
    int vp[4], sc[4];
    float depth_range[2], clear_color[4], clear_depth;
    int clear_stencil;
    GLboolean color_mask[4], depth_mask;
    GLenum depth_func, blend_src, blend_dst, blend_src_a, blend_dst_a, blend_eq, blend_eq_a, cull_face, front_face, polygon_mode, alpha_func,
           shade_model, logic_op, provoking;
    float blend_color[4], alpha_ref, offset_factor, offset_units, line_width, point_size, point_att[3], point_min, point_max, point_fade;
    struct { GLenum func; GLint ref; GLuint mask, write; GLenum sfail, zfail, zpass; } st[2];
    GLuint restart_index;
    GLint hints[8];
    struct { GLint align, row_length, skip_rows, skip_pixels, image_height, skip_images, swap, lsb; } pack, unpack;
    // fixed pipeline
    GLenum matrix_mode;
    stack_t_ modelview, projection, texture[FF_UNITS];
    float attrib[ATTRIBS][4];   // current values
    light_t lights[LIGHTS];
    material_t material[2];
    GLenum color_material_face, color_material_mode;
    float light_ambient[4];
    bool local_viewer, two_side, separate_specular;
    float fog_color[4], fog_density, fog_start, fog_end;
    GLenum fog_mode, fog_coord;
    texenv_t env[FF_UNITS];
    float clip_plane[8][4];
    struct ff_program* ff;
    void* attrib_stack[16];
    int attrib_top;
    void* client_stack[16];
    int client_top;
    // glBegin
    GLenum begin;               // mode + 1, 0 = outside
    float* im;
    int im_count, im_cap;       // vertices of ATTRIBS vec4
    // queries
    GLuint query_active;

    // the command buffer
    uint32_t* cmd;
    uint32_t words;
    uint64_t serial;
    struct {                    // streamed vertices and indices
        uint32_t gpu;
        uint8_t* data;
        size_t size, head, sent;
    } stream;
    struct { uint32_t* v; int n, cap; } trash;      // buffers to free after the next submit
    struct {                    // what the command buffer has set; `valid` is cleared by a submit
        bool valid, raster, streams;
        uint32_t color, depth, state;
        int vp[4], sc[5];
        fgpu_raster_state_t rs;
        program_t* program;
        struct { uint32_t surface, flags; float lod[3]; } tex[FGPU_TEXTURE_UNITS];
        uint32_t stream_count;
        fgpu_stream_t st[ATTRIBS];
    } sent;
    program_t* blit;
} context_t;

extern __thread context_t* gl_current;
#define CTX context_t* c = gl_current; if (!c) return
#define CTX0 context_t* c = gl_current; if (!c) return 0

// gl_context.c
void gl_fail(context_t* c, GLenum error, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
void gl_note(const char* fmt, ...) __attribute__((format(printf, 1, 2)));      // MOS_GL_DEBUG=1
uint64_t gl_gpu(syscall_gpu_request_t* r);
void* table_get(const table_t* t, GLuint name);
void table_set(table_t* t, GLuint name, void* v);
GLuint table_new(table_t* t);           // a free name

// gl_draw.c
uint32_t* gl_emit(context_t* c, uint32_t op, uint32_t words);   // room for the arguments
void gl_submit(context_t* c);
void gl_draw(context_t* c, GLenum mode, GLint first, GLsizei count, GLenum itype, const void* indices, GLint base, GLsizei instances, GLuint base_instance);
void gl_sync_target(context_t* c, framebuffer_t* fb);
void gl_trash(context_t* c, uint32_t gpu_buffer);

// gl_objects.c
void gl_surface_make(context_t* c, texture_t* t, int w, int h, bool mips);
texture_t* gl_enlarged_back(context_t* c, int w, int h);
void gl_surface_drop(context_t* c, texture_t* t);
bool gl_fb_targets(context_t* c, framebuffer_t* fb, texture_t** color, texture_t** depth);
GLenum gl_fb_status(context_t* c, framebuffer_t* fb);
void gl_texture_defaults(texture_t* t, GLuint name, GLenum target);
void gl_texture_touch(context_t* c, texture_t* t);      // about to read or write it outside of the command buffer
bool gl_surface_try(context_t* c, texture_t* t, int w, int h, bool mips);
void gl_surface_write(texture_t* t, int level, int w, int h, const uint32_t* px);
buffer_t** gl_buffer_binding(context_t* c, GLenum target);
int gl_type_bytes(GLenum type);

// gl_store.c
static inline bool gl_has_image(const texture_t* t) { return t->surface || t->lazy; }
void gl_texture_clear(context_t* c, texture_t* t);
bool gl_lazy_begin(context_t* c, texture_t* t, int w, int h);
bool gl_lazy_store(context_t* c, texture_t* t, int level, const uint32_t* px);
void gl_lazy_mipmaps(context_t* c, texture_t* t);
void gl_resident(context_t* c, texture_t* t);
void gl_texture_own(context_t* c, texture_t* t);

// gl_program.c
bool gl_link(context_t* c, program_t* p);
program_t* gl_internal_program(context_t* c, const char* vs, const char* fs);
void gl_program_free(context_t* c, program_t* p);
void gl_shader_free(context_t* c, void* shader);
void gl_program_blocks(context_t* c, program_t* p);
bool gl_program_get(context_t* c, GLenum what, GLint* out);

// gl_fixed.c
void gl_fixed_init(context_t* c);
int gl_builtin_code(const char* name);
void gl_builtins(context_t* c, program_t* p);
program_t* gl_fixed_program(context_t* c, bool points);
void gl_fixed_free(context_t* c);
char* gl_fixed_source(context_t* c, int stage);
bool gl_fixed_get(context_t* c, GLenum what, float* out, int* n);
void gl_reg_set(program_t* p, int reg, const float* v, int comps);

#endif
