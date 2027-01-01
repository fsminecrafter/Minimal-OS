// libGL: functions nobody wrote yet (weak, so a real one wins), and functions with a second name.
#include "gl_int.h"
#pragma GCC diagnostic ignored "-Wunused-parameter"

static void missing(const char* name) { gl_note("%s is not supported", name); }
#define STUB(ret, name, params) __attribute__((weak)) ret name params { missing(#name); return (ret)0; }
GL_FUNCTIONS(STUB)
