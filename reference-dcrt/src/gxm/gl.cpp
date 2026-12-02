// SPDX-License-Identifier: GPL-3.0-or-later
#include "gl.h"

#include <cstdio>

namespace dcgl {
#define DC_GL_DEF(type, name) type name;
DC_GL_FUNCS(DC_GL_DEF)
#undef DC_GL_DEF

bool load(void *(*get_proc)(const char *)) {
    bool ok = true;
#define DC_GL_LOAD(type, name)                                              \
    name = reinterpret_cast<type>(get_proc(#name));                         \
    if (!name) {                                                            \
        std::fprintf(stderr, "[dcrt] gxm: GL lacks %s\n", #name);           \
        ok = false;                                                         \
    }
    DC_GL_FUNCS(DC_GL_LOAD)
#undef DC_GL_LOAD
    return ok;
}
} // namespace dcgl
