// SPDX-License-Identifier: GPL-3.0-or-later
// OpenGL ES 3.1 entry points for the GXM renderer, loaded at run time
// through the video module (SDL_GL_GetProcAddress), so dcrt needs no GL
// library at link time.
#pragma once

#define GL_GLES_PROTOTYPES 0
#include <GLES3/gl31.h>

#define DC_GL_FUNCS(X)                                                     \
    X(PFNGLGETERRORPROC, glGetError)                                       \
    X(PFNGLGETSTRINGPROC, glGetString)                                     \
    X(PFNGLGETINTEGERVPROC, glGetIntegerv)                                 \
    X(PFNGLFINISHPROC, glFinish)                                           \
    X(PFNGLGENBUFFERSPROC, glGenBuffers)                                   \
    X(PFNGLBINDBUFFERPROC, glBindBuffer)                                   \
    X(PFNGLBUFFERDATAPROC, glBufferData)                                   \
    X(PFNGLBUFFERSUBDATAPROC, glBufferSubData)                             \
    X(PFNGLMAPBUFFERRANGEPROC, glMapBufferRange)                           \
    X(PFNGLUNMAPBUFFERPROC, glUnmapBuffer)                                 \
    X(PFNGLFLUSHPROC, glFlush)                                             \
    X(PFNGLBINDBUFFERRANGEPROC, glBindBufferRange)                         \
    X(PFNGLGENTEXTURESPROC, glGenTextures)                                 \
    X(PFNGLDELETETEXTURESPROC, glDeleteTextures)                           \
    X(PFNGLBINDTEXTUREPROC, glBindTexture)                                 \
    X(PFNGLACTIVETEXTUREPROC, glActiveTexture)                             \
    X(PFNGLTEXIMAGE2DPROC, glTexImage2D)                                   \
    X(PFNGLTEXPARAMETERIPROC, glTexParameteri)                             \
    X(PFNGLGETTEXPARAMETERIVPROC, glGetTexParameteriv)                     \
    X(PFNGLPIXELSTOREIPROC, glPixelStorei)                                 \
    X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers)                         \
    X(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers)                   \
    X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer)                         \
    X(PFNGLCOPYTEXSUBIMAGE2DPROC, glCopyTexSubImage2D)                     \
    X(PFNGLCOMPRESSEDTEXIMAGE2DPROC, glCompressedTexImage2D)               \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D)               \
    X(PFNGLFRAMEBUFFERRENDERBUFFERPROC, glFramebufferRenderbuffer)         \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus)           \
    X(PFNGLGENRENDERBUFFERSPROC, glGenRenderbuffers)                       \
    X(PFNGLDELETERENDERBUFFERSPROC, glDeleteRenderbuffers)                 \
    X(PFNGLBINDRENDERBUFFERPROC, glBindRenderbuffer)                       \
    X(PFNGLRENDERBUFFERSTORAGEPROC, glRenderbufferStorage)                 \
    X(PFNGLCREATESHADERPROC, glCreateShader)                               \
    X(PFNGLSHADERSOURCEPROC, glShaderSource)                               \
    X(PFNGLCOMPILESHADERPROC, glCompileShader)                             \
    X(PFNGLGETSHADERIVPROC, glGetShaderiv)                                 \
    X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog)                       \
    X(PFNGLDELETESHADERPROC, glDeleteShader)                               \
    X(PFNGLCREATEPROGRAMPROC, glCreateProgram)                             \
    X(PFNGLATTACHSHADERPROC, glAttachShader)                               \
    X(PFNGLLINKPROGRAMPROC, glLinkProgram)                                 \
    X(PFNGLGETPROGRAMIVPROC, glGetProgramiv)                               \
    X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog)                     \
    X(PFNGLGETPROGRAMBINARYPROC, glGetProgramBinary)                       \
    X(PFNGLPROGRAMBINARYPROC, glProgramBinary)                             \
    X(PFNGLPROGRAMPARAMETERIPROC, glProgramParameteri)                     \
    X(PFNGLDELETEPROGRAMPROC, glDeleteProgram)                             \
    X(PFNGLUSEPROGRAMPROC, glUseProgram)                                   \
    X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer)                 \
    X(PFNGLVERTEXATTRIBIPOINTERPROC, glVertexAttribIPointer)               \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray)         \
    X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, glDisableVertexAttribArray)       \
    X(PFNGLDRAWELEMENTSPROC, glDrawElements)                               \
    X(PFNGLDRAWRANGEELEMENTSPROC, glDrawRangeElements)                     \
    X(PFNGLVIEWPORTPROC, glViewport)                                       \
    X(PFNGLSCISSORPROC, glScissor)                                         \
    X(PFNGLENABLEPROC, glEnable)                                           \
    X(PFNGLDISABLEPROC, glDisable)                                         \
    X(PFNGLCLEARPROC, glClear)                                             \
    X(PFNGLCLEARCOLORPROC, glClearColor)                                   \
    X(PFNGLCLEARDEPTHFPROC, glClearDepthf)                                 \
    X(PFNGLCLEARSTENCILPROC, glClearStencil)                               \
    X(PFNGLDEPTHFUNCPROC, glDepthFunc)                                     \
    X(PFNGLDEPTHMASKPROC, glDepthMask)                                     \
    X(PFNGLDEPTHRANGEFPROC, glDepthRangef)                                 \
    X(PFNGLSTENCILFUNCSEPARATEPROC, glStencilFuncSeparate)                 \
    X(PFNGLSTENCILOPSEPARATEPROC, glStencilOpSeparate)                     \
    X(PFNGLSTENCILMASKSEPARATEPROC, glStencilMaskSeparate)                 \
    X(PFNGLCOLORMASKPROC, glColorMask)                                     \
    X(PFNGLBLENDEQUATIONSEPARATEPROC, glBlendEquationSeparate)             \
    X(PFNGLBLENDFUNCSEPARATEPROC, glBlendFuncSeparate)                     \
    X(PFNGLCULLFACEPROC, glCullFace)                                       \
    X(PFNGLREADPIXELSPROC, glReadPixels)

namespace dcgl {
#define DC_GL_DECL(type, name) extern type name;
DC_GL_FUNCS(DC_GL_DECL)
#undef DC_GL_DECL

// Loads every entry point; returns false (and logs) when one is missing.
bool load(void *(*get_proc)(const char *));
} // namespace dcgl
