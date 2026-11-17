/*
Copyright (C) 2018 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#pragma once

#if USE_SDL
#include <SDL_opengl.h>
#else
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN 1
#include <windows.h>
#endif
#include <GL/gl.h>
#include <GL/glext.h>
#endif

#ifndef QGLAPI
#define QGLAPI extern
#endif

#ifndef GL_VERSION_4_6
#define GL_TEXTURE_MAX_ANISOTROPY 0x84FE
#define GL_MAX_TEXTURE_MAX_ANISOTROPY 0x84FF
#endif

// GL 1.1
QGLAPI void (APIENTRYP qglBindTexture)(GLenum target, GLuint texture);
QGLAPI void (APIENTRYP qglBlendFunc)(GLenum sfactor, GLenum dfactor);
QGLAPI void (APIENTRYP qglBlendFuncSeparate)(GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha);
QGLAPI void (APIENTRYP qglBlendEquation)(GLenum mode);
QGLAPI void (APIENTRYP qglClearColor)(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
QGLAPI void (APIENTRYP qglClear)(GLbitfield mask);
QGLAPI void (APIENTRYP qglClearStencil)(GLint s);
QGLAPI void (APIENTRYP qglColorMask)(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha);
QGLAPI void (APIENTRYP qglCullFace)(GLenum mode);
QGLAPI void (APIENTRYP qglDeleteTextures)(GLsizei n, const GLuint *textures);
QGLAPI void (APIENTRYP qglDepthFunc)(GLenum func);
QGLAPI void (APIENTRYP qglDepthMask)(GLboolean flag);
QGLAPI void (APIENTRYP qglDisable)(GLenum cap);
QGLAPI void (APIENTRYP qglDrawArrays)(GLenum mode, GLint first, GLsizei count);
QGLAPI void (APIENTRYP qglDrawElements)(GLenum mode, GLsizei count, GLenum type, const void *indices);
QGLAPI void (APIENTRYP qglEnable)(GLenum cap);
QGLAPI void (APIENTRYP qglFinish)(void);
QGLAPI void (APIENTRYP qglFlush)(void);
QGLAPI void (APIENTRYP qglFrontFace)(GLenum mode);
QGLAPI void (APIENTRYP qglGenTextures)(GLsizei n, GLuint *textures);
QGLAPI GLenum (APIENTRYP qglGetError)(void);
QGLAPI void (APIENTRYP qglGetFloatv)(GLenum pname, GLfloat *data);
QGLAPI void (APIENTRYP qglGetIntegerv)(GLenum pname, GLint *data);
QGLAPI void (APIENTRYP qglGetTexLevelParameteriv)(GLenum target, GLint level, GLenum pname, GLint *params);
QGLAPI const GLubyte *(APIENTRYP qglGetString)(GLenum name);
QGLAPI GLboolean (APIENTRYP qglIsEnabled)(GLenum cap);
QGLAPI void (APIENTRYP qglLineWidth)(GLfloat width);
QGLAPI void (APIENTRYP qglPixelStorei)(GLenum pname, GLint param);
QGLAPI void (APIENTRYP qglPolygonOffset)(GLfloat factor, GLfloat units);
QGLAPI void (APIENTRYP qglReadBuffer)(GLenum src);
QGLAPI void (APIENTRYP qglReadPixels)(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels);
QGLAPI void (APIENTRYP qglScissor)(GLint x, GLint y, GLsizei width, GLsizei height);
QGLAPI void (APIENTRYP qglStencilFunc)(GLenum func, GLint ref, GLuint mask);
QGLAPI void (APIENTRYP qglStencilOp)(GLenum fail, GLenum zfail, GLenum zpass);
QGLAPI void (APIENTRYP qglStencilMask)(GLuint mask);
QGLAPI void (APIENTRYP qglTexImage2D)(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels);
// GL 1.2 / ES 3.0 — 3D textures (AVFX volumetric cloud noise, D4-A.Perf-1)
QGLAPI void (APIENTRYP qglTexImage3D)(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type, const void *pixels);
QGLAPI void (APIENTRYP qglTexSubImage3D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const void *pixels);
QGLAPI void (APIENTRYP qglTexParameterf)(GLenum target, GLenum pname, GLfloat param);
QGLAPI void (APIENTRYP qglTexParameteri)(GLenum target, GLenum pname, GLint param);
QGLAPI void (APIENTRYP qglTexSubImage2D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels);
QGLAPI void (APIENTRYP qglViewport)(GLint x, GLint y, GLsizei width, GLsizei height);

// GL 1.1, compat
QGLAPI void (APIENTRYP qglAlphaFunc)(GLenum func, GLclampf ref);
QGLAPI void (APIENTRYP qglColor4f)(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
QGLAPI void (APIENTRYP qglColorPointer)(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr);
QGLAPI void (APIENTRYP qglDisableClientState)(GLenum cap);
QGLAPI void (APIENTRYP qglEnableClientState)(GLenum cap);
QGLAPI void (APIENTRYP qglLoadIdentity)(void);
QGLAPI void (APIENTRYP qglLoadMatrixf)(const GLfloat *m);
QGLAPI void (APIENTRYP qglMatrixMode)(GLenum mode);
QGLAPI void (APIENTRYP qglScalef)(GLfloat x, GLfloat y, GLfloat z);
QGLAPI void (APIENTRYP qglShadeModel)(GLenum mode);
QGLAPI void (APIENTRYP qglTexCoordPointer)(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr);
QGLAPI void (APIENTRYP qglTexEnvf)(GLenum target, GLenum pname, GLfloat param);
QGLAPI void (APIENTRYP qglTranslatef)(GLfloat x, GLfloat y, GLfloat z);
QGLAPI void (APIENTRYP qglVertexPointer)(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr);

// GL 1.1, not ES
QGLAPI void (APIENTRYP qglClearDepth)(GLdouble depth);
QGLAPI void (APIENTRYP qglDepthRange)(GLdouble near, GLdouble far);
QGLAPI void (APIENTRYP qglPolygonMode)(GLenum face, GLenum mode);

// GL 1.3
QGLAPI void (APIENTRYP qglActiveTexture)(GLenum texture);

// GL 1.3, compat
QGLAPI void (APIENTRYP qglClientActiveTexture)(GLenum texture);

// GL 1.5
QGLAPI void (APIENTRYP qglBindBuffer)(GLenum target, GLuint buffer);
QGLAPI void (APIENTRYP qglBufferData)(GLenum target, GLsizeiptr size, const void *data, GLenum usage);
QGLAPI void (APIENTRYP qglBufferSubData)(GLenum target, GLintptr offset, GLsizeiptr size, const void *data);
QGLAPI void (APIENTRYP qglDeleteBuffers)(GLsizei n, const GLuint *buffers);
QGLAPI void (APIENTRYP qglGenBuffers)(GLsizei n, GLuint *buffers);

// GL 1.5, ES 3.0
QGLAPI void (APIENTRYP qglBeginQuery)(GLenum target, GLuint id);
QGLAPI void (APIENTRYP qglDeleteQueries)(GLsizei n, const GLuint *ids);
QGLAPI void (APIENTRYP qglEndQuery)(GLenum target);
QGLAPI void (APIENTRYP qglGenQueries)(GLsizei n, GLuint *ids);
QGLAPI void (APIENTRYP qglGetQueryObjectuiv)(GLuint id, GLenum pname, GLuint *params);

// GL 2.0
QGLAPI void (APIENTRYP qglAttachShader)(GLuint program, GLuint shader);
QGLAPI void (APIENTRYP qglDetachShader)(GLuint program, GLuint shader);
QGLAPI void (APIENTRYP qglBindAttribLocation)(GLuint program, GLuint index, const GLchar *name);
QGLAPI void (APIENTRYP qglCompileShader)(GLuint shader);
QGLAPI GLuint (APIENTRYP qglCreateProgram)(void);
QGLAPI GLuint (APIENTRYP qglCreateShader)(GLenum type);
QGLAPI void (APIENTRYP qglDeleteProgram)(GLuint program);
QGLAPI void (APIENTRYP qglDeleteShader)(GLuint shader);
QGLAPI void (APIENTRYP qglDrawBuffers)(GLsizei n, const GLenum *bufs);
QGLAPI void (APIENTRYP qglDisableVertexAttribArray)(GLuint index);
QGLAPI void (APIENTRYP qglEnableVertexAttribArray)(GLuint index);
QGLAPI GLint (APIENTRYP qglGetAttribLocation)(GLuint program, const GLchar *name);
QGLAPI void (APIENTRYP qglGetProgramInfoLog)(GLuint program, GLsizei bufSize, GLsizei *length, GLchar *infoLog);
QGLAPI void (APIENTRYP qglGetProgramiv)(GLuint program, GLenum pname, GLint *params);
QGLAPI void (APIENTRYP qglGetShaderInfoLog)(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *infoLog);
QGLAPI void (APIENTRYP qglGetShaderiv)(GLuint shader, GLenum pname, GLint *params);
QGLAPI GLint (APIENTRYP qglGetUniformLocation)(GLuint program, const GLchar *name);
QGLAPI void (APIENTRYP qglLinkProgram)(GLuint program);
QGLAPI void (APIENTRYP qglShaderSource)(GLuint shader, GLsizei count, const GLchar *const*string, const GLint *length);
QGLAPI void (APIENTRYP qglUniform1i)(GLint location, GLint v0);
QGLAPI void (APIENTRYP qglUniform1f)(GLint location, GLfloat v0);
QGLAPI void (APIENTRYP qglUniform1fv)(GLint location, GLsizei count, const GLfloat *value);
QGLAPI void (APIENTRYP qglUniform1iv)(GLint location, GLsizei count, const GLint *value);
QGLAPI void (APIENTRYP qglUniform3fv)(GLint location, GLsizei count, const GLfloat *value);
QGLAPI void (APIENTRYP qglUniform2fv)(GLint location, GLsizei count, const GLfloat *value);
QGLAPI void (APIENTRYP qglUniform4fv)(GLint location, GLsizei count, const GLfloat *value);
QGLAPI void (APIENTRYP qglUniformMatrix3fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
QGLAPI void (APIENTRYP qglUniformMatrix4fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
QGLAPI void (APIENTRYP qglUseProgram)(GLuint program);
QGLAPI void (APIENTRYP qglVertexAttrib4f)(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
QGLAPI void (APIENTRYP qglVertexAttribPointer)(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer);

// GL 3.0
QGLAPI void (APIENTRYP qglBindBufferBase)(GLenum target, GLuint index, GLuint buffer);
QGLAPI void (APIENTRYP qglBindBufferRange)(GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size);
QGLAPI void (APIENTRYP qglBindFramebuffer)(GLenum target, GLuint framebuffer);
QGLAPI void (APIENTRYP qglBindRenderbuffer)(GLenum target, GLuint renderbuffer);
QGLAPI void (APIENTRYP qglBindVertexArray)(GLuint array);
QGLAPI GLenum (APIENTRYP qglCheckFramebufferStatus)(GLenum target);
QGLAPI void (APIENTRYP qglClearBufferfv)(GLenum buffer, GLint drawbuffer, const GLfloat *value);
QGLAPI void (APIENTRYP qglDeleteFramebuffers)(GLsizei n, const GLuint *framebuffers);
QGLAPI void (APIENTRYP qglDeleteRenderbuffers)(GLsizei n, const GLuint *renderbuffers);
QGLAPI void (APIENTRYP qglDeleteVertexArrays)(GLsizei n, const GLuint *arrays);
QGLAPI void (APIENTRYP qglFramebufferRenderbuffer)(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer);
QGLAPI void (APIENTRYP qglFramebufferTexture2D)(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
QGLAPI void (APIENTRYP qglFramebufferTextureLayer)(GLenum target, GLenum attachment, GLuint texture, GLint level, GLint layer);
QGLAPI void (APIENTRYP qglGenFramebuffers)(GLsizei n, GLuint *framebuffers);
QGLAPI void (APIENTRYP qglGenRenderbuffers)(GLsizei n, GLuint *renderbuffers);
QGLAPI void (APIENTRYP qglGenVertexArrays)(GLsizei n, GLuint *arrays);
QGLAPI void (APIENTRYP qglGenerateMipmap)(GLenum target);
QGLAPI void (APIENTRYP qglGetFramebufferAttachmentParameteriv)(GLenum target, GLenum attachment, GLenum pname, GLint *params);
QGLAPI const GLubyte *(APIENTRYP qglGetStringi)(GLenum name, GLuint index);
QGLAPI void (APIENTRYP qglRenderbufferStorage)(GLenum target, GLenum internalformat, GLsizei width, GLsizei height);
QGLAPI void (APIENTRYP qglBlitFramebuffer)(GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1, GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1, GLbitfield mask, GLenum filter);
/* Q2PRO-X 1.4 HDR auto-exposure (TZ 2026-06-10) — async PBO readback.
 * Core in GL 3.0 + GLES 3.0. */
QGLAPI void *(APIENTRYP qglMapBufferRange)(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access);
QGLAPI GLboolean (APIENTRYP qglUnmapBuffer)(GLenum target);
QGLAPI void (APIENTRYP qglVertexAttribIPointer)(GLuint index, GLint size, GLenum type, GLsizei stride, const void *pointer);

// GL 3.0, not ES
QGLAPI void (APIENTRYP qglBindFragDataLocation)(GLuint program, GLuint colorNumber, const GLchar *name);

// GL 3.1, ES 3.0 — instancing.  Q2PRO-X 2026-04-27 perf — Phase 3 of
// Option O.  Both core in GL 3.1 + GLES 3.0; available via
// ARB_instanced_arrays + ARB_draw_instanced (both with the ARB suffix).
QGLAPI void (APIENTRYP qglDrawElementsInstanced)(GLenum mode, GLsizei count, GLenum type, const void *indices, GLsizei instancecount);
QGLAPI void (APIENTRYP qglVertexAttribDivisor)(GLuint index, GLuint divisor);

// GL 4.1, ES 3.0 — GL_ARB_get_program_binary.  Q2PRO-X 1.4 persistent
// shader binary cache 2026-06-04.
QGLAPI void (APIENTRYP qglGetProgramBinary)(GLuint program, GLsizei bufSize, GLsizei *length, GLenum *binaryFormat, void *binary);
QGLAPI void (APIENTRYP qglProgramBinary)(GLuint program, GLenum binaryFormat, const void *binary, GLsizei length);
QGLAPI void (APIENTRYP qglProgramParameteri)(GLuint program, GLenum pname, GLint value);

// GL 4.6 / ES ext — GL_ARB/KHR_parallel_shader_compile.  Q2PRO-X 1.4 parallel
// shader prewarm 2026-06-07.  qglMaxShaderCompilerThreads == NULL ⇒ unsupported
// (fall back to the accepted serial/chunked prewarm).
QGLAPI void (APIENTRYP qglMaxShaderCompilerThreads)(GLuint count);
#ifndef GL_MAX_SHADER_COMPILER_THREADS_ARB
#define GL_MAX_SHADER_COMPILER_THREADS_ARB 0x91B0
#endif
#ifndef GL_COMPLETION_STATUS_ARB
#define GL_COMPLETION_STATUS_ARB 0x91B1
#endif

// GL 4.0 (desktop) / GL_ARB_tessellation_shader — hardware tessellation
// control point count. Q2PRO-X 1.5 general WGL BSP tessellation. Desktop only;
// the QGL section that loads this is NEVER given an ES core version, and
// win32egl deliberately never resolves it (qglPatchParameteri stays NULL) so
// the CPU-baked fallback is selected.  The tokens are present in modern
// Khronos headers but guarded here for older SDL/GL include paths.
QGLAPI void (APIENTRYP qglPatchParameteri)(GLenum pname, GLint value);
#ifndef GL_PATCHES
#define GL_PATCHES 0x000E
#endif
#ifndef GL_PATCH_VERTICES
#define GL_PATCH_VERTICES 0x8E72
#endif
#ifndef GL_MAX_PATCH_VERTICES
#define GL_MAX_PATCH_VERTICES 0x8E7D
#endif
/* Q2PRO-X 1.5 AVFX Surface Materials sampler/attribute/array-layer limits */
#ifndef GL_MAX_TEXTURE_IMAGE_UNITS
#define GL_MAX_TEXTURE_IMAGE_UNITS 0x8872
#endif
#ifndef GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS
#define GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS 0x8B4D
#endif
#ifndef GL_MAX_VERTEX_ATTRIBS
#define GL_MAX_VERTEX_ATTRIBS 0x8869
#endif
#ifndef GL_MAX_ARRAY_TEXTURE_LAYERS
#define GL_MAX_ARRAY_TEXTURE_LAYERS 0x88FF
#endif
#ifndef GL_TEXTURE_2D_ARRAY
#define GL_TEXTURE_2D_ARRAY 0x8C1A
#endif
#ifndef GL_MAX_TESS_GEN_LEVEL
#define GL_MAX_TESS_GEN_LEVEL 0x8E7E
#endif
#ifndef GL_MAX_TESS_CONTROL_OUTPUT_COMPONENTS
#define GL_MAX_TESS_CONTROL_OUTPUT_COMPONENTS 0x8E83
#endif
#ifndef GL_MAX_TESS_PATCH_COMPONENTS
#define GL_MAX_TESS_PATCH_COMPONENTS 0x8E84
#endif
#ifndef GL_MAX_TESS_EVALUATION_OUTPUT_COMPONENTS
#define GL_MAX_TESS_EVALUATION_OUTPUT_COMPONENTS 0x8E86
#endif
#ifndef GL_TESS_CONTROL_SHADER
#define GL_TESS_CONTROL_SHADER 0x8E88
#endif
#ifndef GL_TESS_EVALUATION_SHADER
#define GL_TESS_EVALUATION_SHADER 0x8E87
#endif

// GL 3.1
QGLAPI void (APIENTRYP qglGetActiveUniformBlockiv)(GLuint program, GLuint uniformBlockIndex, GLenum pname, GLint *params);
QGLAPI GLuint (APIENTRYP qglGetUniformBlockIndex)(GLuint program, const GLchar *uniformBlockName);
QGLAPI void (APIENTRYP qglTexBuffer)(GLenum target, GLenum internalformat, GLuint buffer);
QGLAPI void (APIENTRYP qglUniformBlockBinding)(GLuint program, GLuint uniformBlockIndex, GLuint uniformBlockBinding);

// GL 3.2
QGLAPI GLenum (APIENTRYP qglClientWaitSync)(GLsync sync, GLbitfield flags, GLuint64 timeout);
QGLAPI void (APIENTRYP qglDeleteSync)(GLsync sync);
QGLAPI GLsync (APIENTRYP qglFenceSync)(GLenum condition, GLbitfield flags);

// GL 4.1
QGLAPI void (APIENTRYP qglClearDepthf)(GLfloat d);
QGLAPI void (APIENTRYP qglDepthRangef)(GLfloat n, GLfloat f);

// GL 4.3
QGLAPI void (APIENTRYP qglDebugMessageCallback)(GLDEBUGPROC callback, const void *userParam);
QGLAPI void (APIENTRYP qglDebugMessageControl)(GLenum source, GLenum type, GLenum severity, GLsizei count, const GLuint *ids, GLboolean enabled);

// GL 4.4
QGLAPI void (APIENTRYP qglBindTextures)(GLuint first, GLsizei count, const GLuint *textures);

// GL 4.4 / ARB_buffer_storage (ES: EXT_buffer_storage) — immutable buffer storage
// for persistent/coherent mapped streaming.  Q2PRO-X 1.4 G0b: loaded as a
// capability PROBE only (never called yet); the G2 persistent-ring streaming pilot
// will use it.  qglBufferStorage == NULL ⇒ persistent mapped streaming unavailable.
QGLAPI void (APIENTRYP qglBufferStorage)(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags);

// GL 4.5
QGLAPI void (APIENTRYP qglBindTextureUnit)(GLuint unit, GLuint texture);
QGLAPI void (APIENTRYP qglReadnPixels)(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLsizei bufSize, void *data);

// GL 4.2 / ARB_texture_storage (ES 3.0) — immutable 2D texture storage.  Q2PRO-X
// 1.4 G4a: capability probe; G4b uses it for renderer-owned FBO textures.
QGLAPI void (APIENTRYP qglTexStorage2D)(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height);

// GL 4.5 / ARB_direct_state_access (full) — Q2PRO-X 1.4 G4a capability probe; G4b
// converts renderer-owned FBO/texture allocation to DSA + immutable storage.
// All are core GL 4.5; the full DSA cap is set only if every one loads.
QGLAPI void (APIENTRYP qglCreateTextures)(GLenum target, GLsizei n, GLuint *textures);
QGLAPI void (APIENTRYP qglTextureStorage2D)(GLuint texture, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height);
QGLAPI void (APIENTRYP qglTextureParameteri)(GLuint texture, GLenum pname, GLint param);
QGLAPI void (APIENTRYP qglTextureParameteriv)(GLuint texture, GLenum pname, const GLint *param);
QGLAPI void (APIENTRYP qglTextureSubImage2D)(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels);
QGLAPI void (APIENTRYP qglGenerateTextureMipmap)(GLuint texture);
QGLAPI void (APIENTRYP qglCreateFramebuffers)(GLsizei n, GLuint *framebuffers);
QGLAPI void (APIENTRYP qglNamedFramebufferTexture)(GLuint framebuffer, GLenum attachment, GLuint texture, GLint level);
QGLAPI void (APIENTRYP qglNamedFramebufferRenderbuffer)(GLuint framebuffer, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer);
QGLAPI void (APIENTRYP qglNamedFramebufferDrawBuffers)(GLuint framebuffer, GLsizei n, const GLenum *bufs);
QGLAPI GLenum (APIENTRYP qglCheckNamedFramebufferStatus)(GLuint framebuffer, GLenum target);
QGLAPI void (APIENTRYP qglCreateRenderbuffers)(GLsizei n, GLuint *renderbuffers);
QGLAPI void (APIENTRYP qglNamedRenderbufferStorage)(GLuint renderbuffer, GLenum internalformat, GLsizei width, GLsizei height);

// GL_ARB_fragment_program
QGLAPI void (APIENTRYP qglBindProgramARB)(GLenum target, GLuint program);
QGLAPI void (APIENTRYP qglDeleteProgramsARB)(GLsizei n, const GLuint *programs);
QGLAPI void (APIENTRYP qglGenProgramsARB)(GLsizei n, GLuint *programs);
QGLAPI void (APIENTRYP qglProgramLocalParameter4fvARB)(GLenum target, GLuint index, const GLfloat *params);
QGLAPI void (APIENTRYP qglProgramStringARB)(GLenum target, GLenum format, GLsizei len, const void *string);

// GL_EXT_compiled_vertex_array
QGLAPI void (APIENTRYP qglLockArraysEXT)(GLint first, GLsizei count);
QGLAPI void (APIENTRYP qglUnlockArraysEXT)(void);

bool QGL_Init(void);
void QGL_Shutdown(void);
