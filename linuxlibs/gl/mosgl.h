// What libglfw.so uses of libGL.so.1 to make contexts for mosWM windows.
#ifndef MOSGL_H
#define MOSGL_H
#include <stdint.h>

#pragma GCC visibility push(default)
typedef struct context mosgl_context_t;

// window: a mosWM window of this process, 0 = none (offscreen). share: NULL or a context.
mosgl_context_t* mosgl_create(uint32_t window, int width, int height, mosgl_context_t* share);
void mosgl_destroy(mosgl_context_t* c);
void mosgl_make_current(mosgl_context_t* c);        // for the calling thread; NULL = none
mosgl_context_t* mosgl_current(void);
void mosgl_resize(mosgl_context_t* c, int width, int height);
void mosgl_show_size(mosgl_context_t* c, int width, int height);   // the window's size when the image is to be enlarged to it, 0 = the image's own
void mosgl_swap(mosgl_context_t* c);                // the image goes to the window
void mosgl_swap_interval(mosgl_context_t* c, int interval);
void* mosgl_proc(const char* name);                 // a gl function, NULL = unknown

#pragma GCC visibility pop
#endif
