#ifndef FGPU_ABI_H
#define FGPU_ABI_H

#include <stdint.h>
#include <stddef.h>

/*
 * FGPU: the Farcade GPU interface (SYS_GPU).
 *
 * This header is shared word for word by the kernel
 * (src/intf/x86_64/fgpu_abi.h) and the SDK (include/fgpu_abi.h).
 * Programs normally use FarcadeGL (farcadegl.h) instead of this directly.
 *
 * Model
 *   surface  an image the GPU draws into: color (XRGB8888) or depth
 *            (32-bit float). Placed in VRAM when the adapter has room.
 *   buffer   raw memory for vertices / indices.
 *   command buffer
 *            a list of commands (bind target, clear, set state, set
 *            uniforms, draw...) submitted in one SYS_GPU_SUBMIT call and
 *            executed in order.
 *   program  what runs per vertex and per pixel: one of the built-in
 *            programs (flat color, Gouraud and per-pixel Phong lighting),
 *            or a shader program (ABI version 2): FGPU bytecode for a
 *            vertex and a fragment stage, made by the SDK's FGSL compiler
 *            (fglsl.h) from GLSL-style source. See "Shader programs" below.
 *   texture  any color surface, bound to one of FGPU_TEXTURE_UNITS
 *            units and sampled by shaders. A surface made with
 *            FGPU_SURFACE_MIPMAPS carries a mip chain (see "Mipmaps").
 *
 * Command encoding: 32-bit words. Each command starts with a header word
 * (opcode << 16) | total length in words (header included), followed by
 * its payload.
 */

#define SYS_GPU 40
// Version 2 adds shader programs, vertex layouts, textures and blending.
// Version 3 adds asynchronous submits with fences (FGPU_SUBMIT_ASYNC,
// SYS_GPU_WAIT). Version 4 adds scissor (FGPU_OP_SCISSOR), mipmapped
// textures with trilinear filtering (FGPU_SURFACE_MIPMAPS, FGPU_OP_GENERATE_MIPMAPS,
// FGPU_TEXTURE_MIP_*), 16 texture units and a limits block in
// syscall_gpu_info_t. Version 5 adds what an OpenGL implementation needs (see
// "OpenGL state"): blend functions, stencil, depth functions, surfaces with
// alpha, vertex streams, points and lines, and version-2 shader programs with
// larger limits. The kernel still accepts requests of versions 1 to 4.
#define SYS_GPU_ABI_VERSION 5u
#define SYS_GPU_ABI_VERSION_MIN 1u

enum {
    SYS_GPU_INFO = 1,           // out = syscall_gpu_info_t*
    SYS_GPU_CREATE_SURFACE,     // width, height, format, flags -> handle
    SYS_GPU_DESTROY_SURFACE,    // handle
    SYS_GPU_CREATE_BUFFER,      // bytes, flags -> handle
    SYS_GPU_UPLOAD_BUFFER,      // handle, offset, bytes, data
    SYS_GPU_DESTROY_BUFFER,     // handle
    SYS_GPU_SUBMIT,             // data = command words, bytes = size in bytes
    SYS_GPU_READBACK,           // handle -> out (pitch bytes per row)
    SYS_GPU_PRESENT,            // handle -> screen (window_id 0) or window
    SYS_GPU_RELEASE_DISPLAY,    // undo a page-flipped present
    // ABI version 2
    SYS_GPU_CREATE_PROGRAM,     // data = shader blob, bytes = its size -> handle
    SYS_GPU_DESTROY_PROGRAM,    // handle
    SYS_GPU_WRITE_SURFACE,      // handle, data = pixels, pitch = bytes per row
    // ABI version 3
    SYS_GPU_WAIT = 14,          // handle = fence (0 = all queued), bytes = timeout in ns
                                // (0 = just check, ~0 = forever) -> SYS_SUCCESS, or
                                // SYS_ERR_TIMEDOUT; handle out = triangles drawn by
                                // async submits since the last WAIT; SYS_ERR_INVAL
                                // when one of them was rejected since the last WAIT
    // 15 is reserved
    SYS_GPU_SET_PACE = 16,      // bytes = frame interval in ns (0 = 60 Hz)
    // ABI version 5: a rectangle of a surface (x, y, width, height; offset = mip level; pitch =
    // bytes per row). format 0: its pixels (colors or depths, 4 bytes each); FGPU_FORMAT_STENCIL8:
    // the stencil bits of a depth surface, 1 byte each.
    SYS_GPU_WRITE_RECT = 17,    // handle, data
    SYS_GPU_READ_RECT = 18,     // handle -> out
};

// SUBMIT flags (ABI version 3)
// The command buffer is copied and queued; SUBMIT returns at once with a
// fence in `handle` (increasing, never 0). Queued buffers of a program run
// in order, before any later call of that program other than SUBMIT with
// this flag and WAIT (a READBACK, PRESENT, upload or plain SUBMIT sees
// their results). At most 4 are queued per program; a fifth SUBMIT waits.
#define FGPU_SUBMIT_ASYNC  (1u << 0)

// Surface formats
#define FGPU_FORMAT_XRGB8888  1u
#define FGPU_FORMAT_DEPTH32F  2u
#define FGPU_FORMAT_STENCIL8  3u     // SYS_GPU_WRITE_RECT / READ_RECT only

// Surface flags
#define FGPU_SURFACE_SYSTEM_MEMORY (1u << 0)   // never place in VRAM
#define FGPU_SURFACE_SCANOUT       (1u << 1)   // screen-sized, can be flipped to
#define FGPU_SURFACE_MIPMAPS       (1u << 2)   // color only (ABI 4): allocate a full mip chain
#define FGPU_SURFACE_ALPHA         (1u << 3)   // color only (ABI 5): drawing keeps alpha (ARGB8888)
#define FGPU_SURFACE_STENCIL       (1u << 4)   // depth only (ABI 5): with 8 stencil bits per pixel

// CREATE_BUFFER flags (ABI 5)
#define FGPU_BUFFER_SYSTEM_MEMORY  (1u << 0)   // never place in VRAM
                                               // (see "Mipmaps"); lives in system memory

// Present flags
#define FGPU_PRESENT_FLIP   (1u << 0)  // page flip if possible (screen only)
#define FGPU_PRESENT_SCALE2 (1u << 1)  // screen only: upscale 2x, nearest
#define FGPU_PRESENT_SCALE3 (1u << 2)  // screen only: upscale 3x, nearest
#define FGPU_PRESENT_PACED  (1u << 3)  // wait for the next frame boundary first
#define FGPU_PRESENT_KNOWN  0x0Fu      // all bits above; others are rejected
// SCALE2 and SCALE3 exclude each other and FLIP. The scaled image is placed
// at (x, y) and clipped to the screen. With PACED (screen or window), a
// nonzero `out` points to a uint64_t that receives the present time in
// nanoseconds on the monotonic clock (see SYS_GPU_SET_PACE).
#define FGPU_PACE_MIN_NS  1000000ull      // 1 ms
#define FGPU_PACE_MAX_NS  1000000000ull   // 1 s

#define FGPU_MAX_SURFACE_SIZE 4096u
#define FGPU_MAX_BUFFER_BYTES (16u * 1024u * 1024u)
#define FGPU_MAX_COMMAND_BYTES (1024u * 1024u)
#define FGPU_MAX_PROGRAM_BYTES (64u * 1024u)

typedef struct {
    uint32_t size;              // sizeof(syscall_gpu_request_t)
    uint32_t version;           // SYS_GPU_ABI_VERSION
    uint32_t op;
    uint32_t handle;            // surface/buffer (in), created handle (out)
    uint32_t width, height;
    uint32_t format;
    uint32_t flags;
    uint64_t bytes;
    uint64_t offset;
    const void* data;
    void* out;
    uint32_t pitch;             // READBACK: bytes per row of out
    uint32_t window_id;         // PRESENT: 0 = screen
    int32_t x, y;               // PRESENT: position on screen
} syscall_gpu_request_t;

#define FGPU_CAP_SCANOUT        (1u << 0)
#define FGPU_CAP_VRAM_HEAP      (1u << 1)
#define FGPU_CAP_PAGE_FLIP      (1u << 2)
#define FGPU_CAP_MODESET        (1u << 3)
#define FGPU_CAP_VRAM_FAST_READ (1u << 4)
#define FGPU_CAP_HW_3D          (1u << 5)
#define FGPU_CAP_SHADERS        (1u << 6)   // shader programs (ABI 2)
#define FGPU_CAP_ASYNC          (1u << 7)   // FGPU_SUBMIT_ASYNC and SYS_GPU_WAIT (ABI 3)
#define FGPU_CAP_SCALED_PRESENT (1u << 8)   // PRESENT SCALE2/SCALE3 flags
#define FGPU_CAP_PACED_PRESENT  (1u << 9)   // PRESENT_PACED, SYS_GPU_SET_PACE
#define FGPU_CAP_SCISSOR        (1u << 10)  // FGPU_OP_SCISSOR (ABI 4)
#define FGPU_CAP_MIPMAPS        (1u << 11)  // FGPU_SURFACE_MIPMAPS, FGPU_TEXTURE_MIP_*, FGPU_OP_GENERATE_MIPMAPS
#define FGPU_CAP_GL_STATE       (1u << 13)  // everything of ABI 5 ("OpenGL state")
#define FGPU_CAP_TEXTURE_UNITS16 (1u << 12) // FGPU_TEXTURE_UNITS (16) texture units usable

typedef struct {
    uint32_t size;              // sizeof(syscall_gpu_info_t), set by caller
    uint32_t version;
    char name[64];
    char family[40];
    char driver[16];
    char backend[32];           // what executes commands ("cpu ...")
    uint64_t vram_size;
    uint64_t vram_heap_size;
    uint64_t vram_heap_used;
    uint32_t caps;
    uint32_t screen_width;
    uint32_t screen_height;
    uint32_t reserved;
    // Limits block (ABI 4). SYS_GPU_INFO also accepts the shorter size
    // SYS_GPU_INFO_SIZE_BASE (everything above this block) and then leaves
    // the block out, so programs built before ABI 4 keep working.
    uint32_t max_texture_units;     // FGPU_TEXTURE_UNITS the CPU backend offers
    uint32_t max_mip_levels;        // FGPU_MAX_MIP_LEVELS (0 = no mipmaps)
    uint32_t max_varyings;
    uint32_t max_uniform_vec4;
    uint32_t max_storage_buffers;
    uint32_t max_surface_size;
    uint32_t max_buffer_bytes;
    uint32_t limits_reserved;
} syscall_gpu_info_t;
#define SYS_GPU_INFO_SIZE_BASE offsetof(syscall_gpu_info_t, max_texture_units)

/* ------------------------------------------------------------ commands */

#define FGPU_CMD(op, words) ((uint32_t)(((uint32_t)(op) << 16) | (uint32_t)(words)))

enum {
    FGPU_OP_BIND_TARGET = 1,    // color surface, depth surface (0 = none)
    FGPU_OP_VIEWPORT,           // x, y, width, height (int32)
    FGPU_OP_CLEAR,              // flags, color (0xRRGGBB), depth (float bits)
    FGPU_OP_SET_STATE,          // FGPU_STATE_* flags
    FGPU_OP_SET_PROGRAM,        // FGPU_PROGRAM_*
    FGPU_OP_SET_UNIFORMS,       // fgpu_uniforms_t, as words
    FGPU_OP_DRAW,               // fgpu_draw_t, as words
    // ABI version 2
    FGPU_OP_SET_SHADER,         // program handle (0 = back to built-in programs)
    FGPU_OP_SET_CONSTANTS,      // first register, count, then count * 4 floats
    FGPU_OP_SET_VERTEX_LAYOUT,  // stride in floats, count, then count words:
                                //   FGPU_ATTRIB(offset in floats, components)
    FGPU_OP_BIND_TEXTURE,       // unit < FGPU_TEXTURE_UNITS, color surface (0 = none), FGPU_TEXTURE_* flags,
                                //   optional (ABI 4): lod bias (float), min lod (float), max lod (float)
    FGPU_OP_BIND_STORAGE_BUFFER,// unit, buffer handle (0 = none)
    // ABI version 4
    FGPU_OP_SCISSOR,            // enable (0/1), x, y, width, height (int32): see "Scissor"
    FGPU_OP_GENERATE_MIPMAPS,   // color surface made with FGPU_SURFACE_MIPMAPS
    // ABI version 5: see "OpenGL state"
    FGPU_OP_SET_RASTER_STATE,   // fgpu_raster_state_t, as words
    FGPU_OP_SET_STREAMS,        // count, then count fgpu_stream_t
    FGPU_OP_DRAW_PRIMITIVES,    // fgpu_primitives_t, as words
    FGPU_OP_CLEAR_MASKED,       // fgpu_clear_t, as words
    FGPU_OP_COPY_RECT,          // fgpu_copy_t, as words: between surfaces of the same format
};

/*
 * Scissor (ABI 4)
 *
 * FGPU_OP_SCISSOR turns the scissor test on or off and sets its rectangle.
 * While it is on, draws and clears (FGPU_OP_CLEAR, both color and depth)
 * only touch pixels inside the rectangle, further clipped to the bound
 * target. The origin is the TOP-LEFT pixel of the target with y pointing
 * down, the same as FGPU_OP_VIEWPORT (so a viewport and a scissor of the
 * same numbers cover the same pixels). A rectangle with width or height 0
 * (or entirely outside the target) draws nothing; negative sizes are
 * SYS_ERR_INVAL. x and y may be negative (the rectangle is clipped). The
 * state belongs to the command buffer: every SUBMIT starts with the
 * scissor off and a rectangle that covers any target; BIND_TARGET does not
 * change it. The test costs nothing per pixel: the rectangle only shrinks
 * the area the rasterizer visits. Hardware backends that do not implement
 * it are not offered scissored work (the CPU backend draws it).
 */

/*
 * Mipmaps (ABI 4)
 *
 * A color surface created with FGPU_SURFACE_MIPMAPS holds a chain of
 * levels: level 0 is the surface itself (width x height), level k is
 * max(1, width >> k) x max(1, height >> k), down to 1 x 1 (at most
 * FGPU_MAX_MIP_LEVELS). Levels > 0 are tightly packed. Render targets
 * and readbacks only see level 0.
 *
 * Fill levels with SYS_GPU_WRITE_SURFACE (the request's `offset` is the
 * level; 0 before ABI 4; data/pitch are that level's pixels) or let
 * FGPU_OP_GENERATE_MIPMAPS rebuild levels 1.. from level 0 with a 2x2 box
 * filter (in command order, so it can follow drawing into level 0).
 *
 * Sampling picks a level from the screen-space derivatives of the texture
 * coordinate: lod = log2(longest side of the pixel footprint in texels).
 * The fragment stage is run on 2x2 pixel quads for this (fine
 * differences inside the quad); sampling in the vertex stage uses level 0.
 * The filter comes from the flags of FGPU_OP_BIND_TEXTURE:
 *   neither MIP flag     level 0 only (NEAREST or LINEAR, as before)
 *   MIP_NEAREST          the nearest level (+ LINEAR: bilinear inside it)
 *   MIP_LINEAR           blend the two nearest levels (+ LINEAR: trilinear)
 * With lod <= 0 (magnification) level 0 is used with the LINEAR flag.
 * A texture without a chain ignores the MIP flags.
 */

#define FGPU_CLEAR_COLOR (1u << 0)
#define FGPU_CLEAR_DEPTH (1u << 1)
#define FGPU_CLEAR_STENCIL (1u << 2)        // FGPU_OP_CLEAR_MASKED only

#define FGPU_STATE_DEPTH_TEST  (1u << 0)
#define FGPU_STATE_DEPTH_WRITE (1u << 1)
#define FGPU_STATE_CULL_BACK   (1u << 2)
#define FGPU_STATE_CULL_FRONT  (1u << 3)
#define FGPU_STATE_WIREFRAME   (1u << 4)
#define FGPU_STATE_BLEND       (1u << 5)    // color = src * a + dst * (1 - a)

#define FGPU_PROGRAM_COLOR   1u     // vertex colors, no lighting
#define FGPU_PROGRAM_GOURAUD 2u     // lighting per vertex
#define FGPU_PROGRAM_PHONG   3u     // lighting per pixel

// Vertex layout: position xyz, normal xyz, color rgba (floats, 40 bytes).
#define FGPU_VERTEX_P3N3C4 1u
// The layout set with FGPU_OP_SET_VERTEX_LAYOUT (ABI 2). Attribute 0 is the
// position, 1 the normal and 2 the color for the built-in programs.
#define FGPU_VERTEX_LAYOUT 2u

#define FGPU_MAX_ATTRIBS 8u
#define FGPU_MAX_VERTEX_STRIDE 64u          // floats
#define FGPU_ATTRIB(offset, components) ((uint32_t)(offset) | ((uint32_t)(components) << 16))

// Texture flags
#define FGPU_TEXTURE_LINEAR (1u << 0)       // bilinear filtering (else nearest)
#define FGPU_TEXTURE_CLAMP  (1u << 1)       // clamp to the edge (else repeat)
#define FGPU_TEXTURE_MIP_NEAREST (1u << 2)  // ABI 4: pick the nearest mip level
#define FGPU_TEXTURE_MIP_LINEAR  (1u << 3)  // ABI 4: blend the two nearest mip levels
#define FGPU_TEXTURE_CLAMP_U     (1u << 4)  // ABI 5: clamp one direction only
#define FGPU_TEXTURE_CLAMP_V     (1u << 5)
#define FGPU_TEXTURE_MIRROR_U    (1u << 6)  // ABI 5: every other repeat is mirrored
#define FGPU_TEXTURE_MIRROR_V    (1u << 7)
#define FGPU_TEXTURE_MAG_NEAREST (1u << 8)  // ABI 5: with LINEAR: nearest when magnified
#define FGPU_TEXTURE_MAG_LINEAR  (1u << 9)  // ABI 5: without LINEAR: bilinear when magnified
#define FGPU_TEXTURE_FLAGS_KNOWN 0x3FFu
#define FGPU_MAX_MIP_LEVELS 13u             // 4096 x 4096 down to 1 x 1
// Texture units programs may bind (ABI 4). Older programs and the hardware
// backends only know FGPU_MAX_TEXTURE_UNITS.
#define FGPU_TEXTURE_UNITS 16u
// The units the NVIDIA backend can sample: all 16 (a handle per unit in its
// constant buffer at NV_SASS_CB_TEX_OFFSET, a header and sampler pool entry per
// bound texture). It was 4: a lit shader with shadow, AO, light atlas and GI
// maps plus a material texture needed 5, and every such draw ran on the CPU.
#define FGPU_MAX_TEXTURE_UNITS FGPU_TEXTURE_UNITS
#define FGPU_MAX_STORAGE_BUFFERS 4u

// Matrices are column-major (OpenGL style): m[col * 4 + row].
typedef struct {
    float mvp[16];              // clip = mvp * position
    float model[16];            // world position
    float normal[16];           // world normal (upper 3x3 used)
    float light_dir[4];         // direction the light travels (world)
    float light_color[4];
    float ambient[4];
    float camera_pos[4];        // world
    float material[4];          // x: specular strength, y: shininess (1-128)
} fgpu_uniforms_t;

typedef struct {
    uint32_t vertex_buffer;
    uint32_t vertex_format;     // FGPU_VERTEX_*
    uint32_t first_vertex;
    uint32_t vertex_count;      // triangles: multiple of 3 (without indices)
    uint32_t index_buffer;      // 0 = none; uint32 indices
    uint32_t first_index;
    uint32_t index_count;
} fgpu_draw_t;

/*
 * OpenGL state (ABI 5)
 *
 * FGPU_OP_DRAW_PRIMITIVES draws with a version-2 shader program, vertices
 * from FGPU_OP_SET_STREAMS and the state of FGPU_OP_SET_RASTER_STATE. The
 * bits of FGPU_OP_SET_STATE still switch depth test, depth write, culling
 * and blending; the raster state says how they work. These draws run on
 * the CPU backend. Unlike FGPU_OP_DRAW they follow OpenGL's conventions:
 *   - FGPU_RASTER_ROW0_BOTTOM: y = -1 is row 0 of the target (a texture
 *     drawn into). Without it y = +1 is row 0 (an image for the screen).
 *     Front faces are the same either way, and the fragment coordinate
 *     counts from the bottom of the image. Viewport and scissor are in
 *     rows of the target.
 *   - Geometry is clipped at the far plane too.
 * A color target made with FGPU_SURFACE_ALPHA keeps alpha; others read
 * as alpha 1. Depth surfaces can be bound as textures: red, green and blue
 * are the depth.
 */
enum {
    FGPU_COMPARE_NEVER = 0, FGPU_COMPARE_LESS, FGPU_COMPARE_EQUAL, FGPU_COMPARE_LEQUAL,
    FGPU_COMPARE_GREATER, FGPU_COMPARE_NOTEQUAL, FGPU_COMPARE_GEQUAL, FGPU_COMPARE_ALWAYS
};
enum {
    FGPU_BLEND_ZERO = 0, FGPU_BLEND_ONE,
    FGPU_BLEND_SRC_COLOR, FGPU_BLEND_ONE_MINUS_SRC_COLOR,
    FGPU_BLEND_DST_COLOR, FGPU_BLEND_ONE_MINUS_DST_COLOR,
    FGPU_BLEND_SRC_ALPHA, FGPU_BLEND_ONE_MINUS_SRC_ALPHA,
    FGPU_BLEND_DST_ALPHA, FGPU_BLEND_ONE_MINUS_DST_ALPHA,
    FGPU_BLEND_CONST_COLOR, FGPU_BLEND_ONE_MINUS_CONST_COLOR,
    FGPU_BLEND_CONST_ALPHA, FGPU_BLEND_ONE_MINUS_CONST_ALPHA,
    FGPU_BLEND_SRC_ALPHA_SATURATE, FGPU_BLEND_FACTORS
};
enum {
    FGPU_BLEND_ADD = 0, FGPU_BLEND_SUBTRACT, FGPU_BLEND_REVERSE_SUBTRACT,
    FGPU_BLEND_MIN, FGPU_BLEND_MAX, FGPU_BLEND_EQUATIONS
};
enum {
    FGPU_STENCIL_KEEP = 0, FGPU_STENCIL_ZERO, FGPU_STENCIL_REPLACE, FGPU_STENCIL_INCR,
    FGPU_STENCIL_DECR, FGPU_STENCIL_INVERT, FGPU_STENCIL_INCR_WRAP, FGPU_STENCIL_DECR_WRAP,
    FGPU_STENCIL_OPS
};

#define FGPU_RASTER_ROW0_BOTTOM (1u << 0)
#define FGPU_RASTER_FRONT_CW    (1u << 1)   // clockwise triangles are front faces
#define FGPU_RASTER_STENCIL     (1u << 2)   // stencil test on
#define FGPU_RASTER_ALPHA_TEST  (1u << 3)   // drop fragments that fail alpha_func
#define FGPU_RASTER_LINES       (1u << 4)   // draw the edges of triangles
#define FGPU_RASTER_OFFSET      (1u << 5)   // add offset_factor / offset_units to depth

// Factors and equations packed: source | destination << 8 | equation << 16.
#define FGPU_BLEND_FUNC(src, dst, eq) ((uint32_t)(src) | ((uint32_t)(dst) << 8) | ((uint32_t)(eq) << 16))

typedef struct {
    uint32_t func, ref, read_mask, write_mask;
    uint32_t sfail, zfail, zpass;       // FGPU_STENCIL_*
} fgpu_stencil_t;

typedef struct {
    uint32_t flags;                     // FGPU_RASTER_*
    uint32_t blend_rgb, blend_alpha;    // FGPU_BLEND_FUNC()
    float blend_color[4];               // rgba
    uint32_t color_mask;                // bit 0 red, 1 green, 2 blue, 3 alpha
    uint32_t depth_func;                // FGPU_COMPARE_*
    float depth_near, depth_far;        // depth of z = -1 and z = +1 (0 and 1)
    float offset_factor, offset_units;
    uint32_t alpha_func;
    float alpha_ref;
    float line_width, point_size;
    fgpu_stencil_t stencil[2];          // front, back faces
} fgpu_raster_state_t;

// Vertex data types
enum {
    FGPU_TYPE_CONSTANT = 0,     // no buffer: every vertex gets `value`
    FGPU_TYPE_FLOAT, FGPU_TYPE_U8, FGPU_TYPE_I8, FGPU_TYPE_U16, FGPU_TYPE_I16,
    FGPU_TYPE_U32, FGPU_TYPE_I32, FGPU_TYPE_HALF, FGPU_TYPE_DOUBLE,
    FGPU_TYPE_I2_10_10_10, FGPU_TYPE_U2_10_10_10, FGPU_TYPE_COUNT
};
#define FGPU_STREAM_NORMALIZED (1u << 16)   // integers become 0..1 / -1..1
#define FGPU_STREAM_BGRA       (1u << 17)   // four components stored blue first
#define FGPU_STREAM_FORMAT(type, components) ((uint32_t)(type) | ((uint32_t)(components) << 8))

typedef struct {
    uint32_t location;          // attribute < FGPU_GL_MAX_ATTRIBS
    uint32_t format;            // FGPU_STREAM_FORMAT() and flags
    uint32_t buffer;            // all offsets in bytes
    uint32_t offset;
    uint32_t stride;
    uint32_t divisor;           // 0: per vertex; n: next element every n instances
    float value[4];             // FGPU_TYPE_CONSTANT
} fgpu_stream_t;

enum {
    FGPU_PRIM_POINTS = 0, FGPU_PRIM_LINES, FGPU_PRIM_LINE_LOOP, FGPU_PRIM_LINE_STRIP,
    FGPU_PRIM_TRIANGLES, FGPU_PRIM_TRIANGLE_STRIP, FGPU_PRIM_TRIANGLE_FAN,
    FGPU_PRIM_QUADS, FGPU_PRIM_QUAD_STRIP, FGPU_PRIM_COUNT
};

typedef struct {
    uint32_t primitive;         // FGPU_PRIM_*
    uint32_t first;             // first vertex (without indices)
    uint32_t count;             // vertices or indices
    uint32_t index_buffer;      // 0 = none
    uint32_t index_offset;      // bytes, a multiple of index_bytes
    uint32_t index_bytes;       // 1, 2 or 4
    int32_t base_vertex;        // added to every index
    uint32_t instances;         // >= 1
    uint32_t base_instance;
} fgpu_primitives_t;

typedef struct {
    uint32_t flags;             // FGPU_CLEAR_*
    uint32_t color;             // 0xAARRGGBB
    float depth;
    uint32_t stencil;
    uint32_t color_mask;        // as in fgpu_raster_state_t
    uint32_t stencil_mask;
} fgpu_clear_t;

typedef struct {
    uint32_t src, src_level;
    int32_t sx, sy;
    uint32_t width, height;     // both rectangles must be inside their surface
    uint32_t dst, dst_level;
    int32_t dx, dy;
    uint32_t flags;             // FGPU_COPY_FLIP: the rows in reverse order
} fgpu_copy_t;
#define FGPU_COPY_FLIP (1u << 0)

// Limits of version-2 programs and of FGPU_OP_DRAW_PRIMITIVES.
#define FGPU_GL_MAX_INSTRUCTIONS 8192u
#define FGPU_GL_MAX_TEMPS     96u
#define FGPU_GL_MAX_VARYINGS  16u
#define FGPU_GL_MAX_UNIFORMS  1024u         // vec4 registers
#define FGPU_GL_MAX_CONSTANTS 1024u
#define FGPU_GL_MAX_ATTRIBS   16u
#define FGPU_GL_MAX_PROGRAM_BYTES (512u * 1024u)
#define FGPU_GL_MAX_BUFFER_BYTES  (256u * 1024u * 1024u)
#define FGPU_GL_MAX_LOOPS     65536u        // jumps back in one run of a stage

/* ------------------------------------------------------ shader programs */

/*
 * A shader program is a blob: fgpu_shader_header_t, then the vertex
 * stage's instructions, the fragment stage's instructions and the
 * constant pool (vec4s). Offsets are in 32-bit words from the start.
 *
 * The machine works on vec4 registers in these files:
 *
 *   TEMP     scratch registers, FGPU_SHADER_MAX_TEMPS of them
 *   INPUT    vertex stage: attributes 0..7 (missing components read as
 *            0, 0, 0, 1); fragment stage: varyings 0..varying_count-1
 *   OUTPUT   vertex stage: 0 = clip position, 1.. = varyings;
 *            fragment stage: 0 = color (rgba, 0..1)
 *   UNIFORM  constants set with FGPU_OP_SET_CONSTANTS
 *   CONST    the program's constant pool
 *   SPECIAL  fragment stage: 0 = fragment coordinate (x, y, depth, 1/w),
 *            1 = front facing (1 or 0 in every component)
 *
 * An instruction is five words: opcode, destination, sources a, b, c.
 * Sources pick a register, a swizzle and optional abs / negate
 * (applied in that order). The destination has a write mask. All sources
 * are read before the destination is written. Jumps may only go forward,
 * so every program ends after at most its instruction count; the kernel
 * checks every instruction when the program is created.
 */

#define FGPU_SHADER_MAGIC   0x4C534746u     // "FGSL"
#define FGPU_SHADER_VERSION 1u
// Version 2 (ABI 5): the FGPU_GL_MAX_* limits, the instructions after
// BUFFER_LOAD, register numbers above 255 (FGPU_SRC_EX), a third SPECIAL register
// (fragment stage: 2 = point coordinate; vertex stage: 0 = vertex number and
// instance number), fragment output 1 = depth (FGPU_SHADER_FLAG_DEPTH) and the
// vertex output after the last varying = point size (FGPU_SHADER_FLAG_POINT_SIZE).
#define FGPU_SHADER_VERSION_GL 2u

#define FGPU_SHADER_MAX_INSTRUCTIONS 2048u  // per stage
#define FGPU_SHADER_MAX_TEMPS     32u
#define FGPU_SHADER_MAX_VARYINGS  8u
#define FGPU_SHADER_MAX_UNIFORMS  64u       // vec4 registers (a mat4 takes 4)
#define FGPU_SHADER_MAX_CONSTANTS 256u

enum {
    FGPU_FILE_NONE = 0,
    FGPU_FILE_TEMP,
    FGPU_FILE_INPUT,
    FGPU_FILE_OUTPUT,
    FGPU_FILE_UNIFORM,
    FGPU_FILE_CONST,
    FGPU_FILE_SPECIAL,
};

// Source operand: file | index | swizzle (2 bits per lane, x=0..w=3) | modifiers
#define FGPU_SRC(file, index, swizzle) \
    ((uint32_t)(file) | ((uint32_t)(index) << 4) | ((uint32_t)(swizzle) << 12))
#define FGPU_SRC_NEGATE (1u << 20)
#define FGPU_SRC_ABS    (1u << 21)
#define FGPU_SWIZZLE(x, y, z, w) ((x) | ((y) << 2) | ((z) << 4) | ((w) << 6))
#define FGPU_SWIZZLE_XYZW FGPU_SWIZZLE(0, 1, 2, 3)
// Destination operand: file | index | write mask (bit 0 = x ... bit 3 = w)
#define FGPU_DST(file, index, mask) \
    ((uint32_t)(file) | ((uint32_t)(index) << 4) | ((uint32_t)(mask) << 12))

// Version 2: bits 22-25 are bits 8-11 of the register number.
#define FGPU_SRC_EX(file, index, swizzle) \
    (FGPU_SRC(file, (index) & 0xFFu, swizzle) | ((uint32_t)((index) >> 8) << 22))
#define FGPU_OPERAND_INDEX_EX(w) (FGPU_OPERAND_INDEX(w) | ((((w) >> 22) & 0xFu) << 8))

#define FGPU_OPERAND_FILE(w)    ((w) & 0xFu)
#define FGPU_OPERAND_INDEX(w)   (((w) >> 4) & 0xFFu)
#define FGPU_OPERAND_SWIZZLE(w) (((w) >> 12) & 0xFFu)
#define FGPU_DST_MASK(w)        (((w) >> 12) & 0xFu)

enum {
    FGPU_SOP_NOP = 0,
    FGPU_SOP_MOV,       // d = a
    FGPU_SOP_ADD,       // d = a + b
    FGPU_SOP_SUB,       // d = a - b
    FGPU_SOP_MUL,       // d = a * b
    FGPU_SOP_DIV,       // d = a / b (x / 0 = 0)
    FGPU_SOP_MAD,       // d = a * b + c
    FGPU_SOP_MIN,
    FGPU_SOP_MAX,
    FGPU_SOP_DP2,       // every lane = dot(a.xy, b.xy)
    FGPU_SOP_DP3,
    FGPU_SOP_DP4,
    FGPU_SOP_CROSS,     // d.xyz = cross(a.xyz, b.xyz), d.w = 0
    FGPU_SOP_FLOOR,
    FGPU_SOP_FRACT,     // a - floor(a)
    FGPU_SOP_SQRT,
    FGPU_SOP_RSQ,       // 1 / sqrt(a) (0 for a <= 0)
    FGPU_SOP_EXP2,
    FGPU_SOP_LOG2,
    FGPU_SOP_POW,       // a ^ b (0 for a <= 0)
    FGPU_SOP_SIN,
    FGPU_SOP_COS,
    FGPU_SOP_MIX,       // a + (b - a) * c
    FGPU_SOP_CLAMP,     // min(max(a, b), c)
    FGPU_SOP_STEP,      // a < b ? 0 : 1  (GLSL step(edge = a, x = b))
    FGPU_SOP_SSTEP,     // smoothstep(edge0 = a, edge1 = b, x = c)
    FGPU_SOP_SLT,       // a <  b ? 1 : 0
    FGPU_SOP_SLE,       // a <= b ? 1 : 0
    FGPU_SOP_SEQ,       // a == b ? 1 : 0
    FGPU_SOP_SNE,       // a != b ? 1 : 0
    FGPU_SOP_SEL,       // a != 0 ? b : c
    FGPU_SOP_MOD,       // a - b * floor(a / b)
    FGPU_SOP_SIGN,
    FGPU_SOP_ATAN2,     // atan(a, b) = angle of (b, a)
    FGPU_SOP_TEX,       // d = sample texture unit b (raw word) at a.xy
    FGPU_SOP_KILL,      // fragment stage: discard if a.x != 0
    FGPU_SOP_JMP,       // jump to instruction (destination word)
    FGPU_SOP_JZ,        // jump to instruction (destination word) if a.x == 0
    FGPU_SOP_BUFFER_LOAD, // d = vec4(buffer[b], uint(a.x)); out-of-range reads return zero
    // Version 2
    FGPU_SOP_DDX,       // fragment stage: difference to the pixel on the right
    FGPU_SOP_DDY,       //   and to the next row, inside a 2x2 quad
    FGPU_SOP_TEXL,      // TEX at level of detail c.x
    FGPU_SOP_TEXB,      // TEX with c.x added to the level of detail
    FGPU_SOP_TEXF,      // texel (a.x, a.y) of level c.x, no filter
    FGPU_SOP_TEXS,      // d.xy = size in texels of level c.x of unit b
    FGPU_SOP_UNIFORM_LOAD, // d = uniform[first + uint(a.x)]; b (raw) = first | count << 16;
                        //   an index outside 0..count-1 reads zero
    FGPU_SOP_TRUNC,     // towards zero
    FGPU_SOP_AND,       // on the values as 32-bit integers
    FGPU_SOP_OR,
    FGPU_SOP_XOR,
    FGPU_SOP_SHL,
    FGPU_SOP_SHR,
    FGPU_SOP_LOOP,      // jump back to instruction (destination word)
    FGPU_SOP_COUNT
};
#define FGPU_SOP_COUNT_V1 (FGPU_SOP_BUFFER_LOAD + 1)

#define FGPU_SHADER_FLAG_DISCARD (1u << 0)  // fragment stage may discard
// Version 2
#define FGPU_SHADER_FLAG_DEPTH      (1u << 1)   // fragment output 1.x is the depth
#define FGPU_SHADER_FLAG_POINT_SIZE (1u << 2)   // vertex output 1 + varying_count .x
#define FGPU_SHADER_FLAG_QUADS      (1u << 3)   // uses DDX / DDY
// Bits 16-31: varyings that are not interpolated (the last vertex's value).
#define FGPU_SHADER_FLAT(varying)   (1u << (16 + (varying)))

typedef struct {
    uint32_t magic;             // FGPU_SHADER_MAGIC
    uint32_t version;           // FGPU_SHADER_VERSION
    uint32_t size;              // whole blob, bytes
    uint32_t flags;             // FGPU_SHADER_FLAG_*
    uint32_t vs_offset, vs_count;       // words, instructions
    uint32_t fs_offset, fs_count;
    uint32_t const_offset, const_count; // words, vec4s
    uint32_t attrib_mask;       // attributes the vertex stage reads
    uint32_t varying_count;     // vec4 varyings from vertex to fragment stage
    uint32_t uniform_count;     // vec4 uniform registers used
    uint32_t texture_mask;      // texture units the shaders sample
    uint32_t temp_count;        // TEMP registers used (<= FGPU_SHADER_MAX_TEMPS)
    uint32_t storage_buffer_mask;
} fgpu_shader_header_t;

#define FGPU_SHADER_INSTRUCTION_WORDS 5u

#endif // FGPU_ABI_H
