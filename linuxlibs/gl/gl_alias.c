// libGL: the same functions under their older names.
#include "gl_int.h"
#define ALIAS(ret, name, params, real, args) ret name params { return real args; }
GL_ALIASES(ALIAS)
