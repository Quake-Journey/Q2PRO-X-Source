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

#define QGLAPI
#include "gl.h"

/* Once per new context, including backend switches. This checks eligibility,
 * followed by an asynchronous out-of-process test of the production shaders.
 * No vendor/version blacklist. */
void QGL_ValidateTessellation(void)
{
    const char *reason = NULL;
    gl_config.tessellation_block_reason = NULL;
    gl_config.max_patch_vertices = 0;
    gl_config.max_tess_gen_level = 0;
    gl_config.max_tess_ctrl_out_components = 0;
    gl_config.max_tess_eval_out_components = 0;
    if (gl_config.ver_es)
        reason = "gles_backend";
    else if (!(gl_config.caps & QGL_CAP_TESSELLATION))
        reason = "no_tess_capability";
    else if (!qglPatchParameteri)
        reason = "no_patchparameteri";
    else if (gl_config.ver_sl < QGL_VER(4, 0))
        reason = "glsl_too_old";
    else {
        qglGetIntegerv(GL_MAX_PATCH_VERTICES, &gl_config.max_patch_vertices);
        qglGetIntegerv(GL_MAX_TESS_GEN_LEVEL, &gl_config.max_tess_gen_level);
        qglGetIntegerv(GL_MAX_TESS_CONTROL_OUTPUT_COMPONENTS,
                      &gl_config.max_tess_ctrl_out_components);
        qglGetIntegerv(GL_MAX_TESS_EVALUATION_OUTPUT_COMPONENTS,
                      &gl_config.max_tess_eval_out_components);
        if (gl_config.max_patch_vertices < 3)
            reason = "patch_vertices_limit";
        else if (gl_config.max_tess_gen_level < 2)
            reason = "tess_gen_level_limit";
        /* Largest shared TCS interface: 19 per-vertex scalar components;
         * TES emits at most 18 including gl_Position and material face id. */
        else if (gl_config.max_tess_ctrl_out_components < 19
                 || gl_config.max_tess_eval_out_components < 18)
            reason = "tess_output_components_limit";
    }
    gl_config.tessellation_block_reason = reason;
    if (reason) {
        gl_config.caps &= ~QGL_CAP_TESSELLATION;
        Com_Printf("Tessellation: hardware disabled (%s); CPU/flat fallback.\n", reason);
    } else {
#ifdef _WIN32
        /* Fail closed from context creation, even before shader/AVFX init. */
        gl_config.tessellation_block_reason = "probe_not_started";
#endif
        Com_Printf("Tessellation: capability checks passed; programs validated before use.\n");
    }
}

typedef struct {
    const char *name;
    void *dest;
} glfunction_t;

typedef struct {
    uint16_t ver_gl;
    uint16_t ver_es;
    uint16_t excl_gl;
    uint16_t excl_es;
    uint32_t caps;
    /* Q2PRO-X AVFX Perf P3D 2026-05-10 — suffix widened from
     * char[4] to char[8].  GL_ANGLE_instanced_arrays needs the 5-
     * char "ANGLE" suffix, which truncated silently in char[4]
     * (compile warning + broken loader lookup).  All existing
     * entries fit unchanged ("ARB" / "?KHR" / "EXT" / ""). */
    char suffix[8];
    const char *extension;
    const glfunction_t *functions;
} glsection_t;

#define QGL_FN(x)   { "gl"#x, &qgl##x }

static const glsection_t sections[] = {
    // GL 1.1
    {
        .ver_gl = QGL_VER(1, 1),
        .ver_es = QGL_VER(1, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(BindTexture),
            QGL_FN(BlendFunc),
            QGL_FN(Clear),
            QGL_FN(ClearColor),
            QGL_FN(ClearStencil),
            QGL_FN(ColorMask),
            QGL_FN(CullFace),
            QGL_FN(DeleteTextures),
            QGL_FN(DepthFunc),
            QGL_FN(DepthMask),
            QGL_FN(Disable),
            QGL_FN(DrawArrays),
            QGL_FN(DrawElements),
            QGL_FN(Enable),
            QGL_FN(Finish),
            QGL_FN(Flush),
            QGL_FN(FrontFace),
            QGL_FN(GenTextures),
            QGL_FN(GetError),
            QGL_FN(GetFloatv),
            QGL_FN(GetIntegerv),
            QGL_FN(GetTexLevelParameteriv),
            QGL_FN(GetString),
            QGL_FN(IsEnabled),
            QGL_FN(LineWidth),
            QGL_FN(PixelStorei),
            QGL_FN(PolygonOffset),
            QGL_FN(ReadPixels),
            QGL_FN(Scissor),
            QGL_FN(StencilFunc),
            QGL_FN(StencilOp),
            QGL_FN(StencilMask),
            QGL_FN(TexImage2D),
            QGL_FN(TexParameterf),
            QGL_FN(TexParameteri),
            QGL_FN(TexSubImage2D),
            QGL_FN(Viewport),
            { NULL }
        }
    },

    // GL 1.2 / ES 3.0 — 3D textures (AVFX volumetric cloud noise, D4-A.Perf-1)
    {
        .ver_gl = QGL_VER(1, 2),
        .ver_es = QGL_VER(3, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(TexImage3D),
            QGL_FN(TexSubImage3D),
            { NULL }
        }
    },

    // GL 1.1, compat
    {
        .ver_gl = QGL_VER(1, 1),
        .ver_es = QGL_VER(1, 0),
        .excl_gl = QGL_VER(3, 1),
        .excl_es = QGL_VER(2, 0),
        .caps = QGL_CAP_LEGACY | QGL_CAP_CLIENT_VA,
        .functions = (const glfunction_t []) {
            QGL_FN(AlphaFunc),
            QGL_FN(Color4f),
            QGL_FN(ColorPointer),
            QGL_FN(DisableClientState),
            QGL_FN(EnableClientState),
            QGL_FN(LoadIdentity),
            QGL_FN(LoadMatrixf),
            QGL_FN(MatrixMode),
            QGL_FN(Scalef),
            QGL_FN(ShadeModel),
            QGL_FN(TexCoordPointer),
            QGL_FN(TexEnvf),
            QGL_FN(Translatef),
            QGL_FN(VertexPointer),
            { NULL }
        }
    },

    // GL 1.1, not ES
    {
        .ver_gl = QGL_VER(1, 1),
        .functions = (const glfunction_t []) {
            QGL_FN(ClearDepth),
            QGL_FN(DepthRange),
            QGL_FN(PolygonMode),
            { NULL }
        }
    },

    // GL 1.1, ES 3.0
    {
        .ver_gl = QGL_VER(1, 1),
        .ver_es = QGL_VER(3, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(ReadBuffer),
            { NULL }
        }
    },

    // GL 1.1, not ES, compat
    {
        .ver_gl = QGL_VER(1, 1),
        .excl_gl = QGL_VER(3, 1),
        .caps = QGL_CAP_TEXTURE_BITS,
    },

    // GL 1.1, ES 3.0
    // EXT_unpack_subimage
    {
        .extension = "GL_EXT_unpack_subimage",
        .ver_gl = QGL_VER(1, 1),
        .ver_es = QGL_VER(3, 0),
        .caps = QGL_CAP_UNPACK_SUBIMAGE,
    },

    // GL 1.1, ES 3.0
    // OES_element_index_uint
    {
        .extension = "GL_OES_element_index_uint",
        .ver_gl = QGL_VER(1, 1),
        .ver_es = QGL_VER(3, 0),
        .caps = QGL_CAP_ELEMENT_INDEX_UINT,
    },

    // GL 1.1, ES 1.0 up to 2.0
    {
        .ver_gl = QGL_VER(1, 1),
        .ver_es = QGL_VER(1, 0),
        .excl_es = QGL_VER(2, 0),
        .caps = QGL_CAP_LINE_SMOOTH,
    },

    // ES 1.1
    {
        .ver_es = QGL_VER(1, 1),
        .caps = QGL_CAP_TEXTURE_CLAMP_TO_EDGE | QGL_CAP_CLIENT_VA,
    },

    // GL 1.2
    {
        .ver_gl = QGL_VER(1, 2),
        .caps = QGL_CAP_TEXTURE_CLAMP_TO_EDGE | QGL_CAP_TEXTURE_MAX_LEVEL,
    },

    // GL 1.3
    // ARB_multitexture
    {
        .extension = "GL_ARB_multitexture",
        .suffix = "ARB",
        .ver_gl = QGL_VER(1, 3),
        .ver_es = QGL_VER(1, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(ActiveTexture),
            { NULL }
        }
    },

    // GL 1.3, compat
    // ARB_multitexture
    {
        .extension = "GL_ARB_multitexture",
        .suffix = "ARB",
        .ver_gl = QGL_VER(1, 3),
        .ver_es = QGL_VER(1, 0),
        .excl_gl = QGL_VER(3, 1),
        .excl_es = QGL_VER(2, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(ClientActiveTexture),
            { NULL }
        }
    },

    // GL 1.4, compat
    {
        .ver_gl = QGL_VER(1, 4),
        .excl_gl = QGL_VER(3, 1),
        .caps = QGL_CAP_TEXTURE_LOD_BIAS,
    },

    // GL 1.4 / ES 2.0
    {
        .ver_gl = QGL_VER(1, 4),
        .ver_es = QGL_VER(2, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(BlendFuncSeparate),
            { NULL }
        }
    },

    // GL 1.5
    // ARB_vertex_buffer_object
    {
        .extension = "GL_ARB_vertex_buffer_object",
        .suffix = "ARB",
        .ver_gl = QGL_VER(1, 5),
        .ver_es = QGL_VER(1, 1),
        .functions = (const glfunction_t []) {
            QGL_FN(BindBuffer),
            QGL_FN(BufferData),
            QGL_FN(BufferSubData),
            QGL_FN(DeleteBuffers),
            QGL_FN(GenBuffers),
            { NULL }
        }
    },

    // GL 1.5, ES 3.0
    // ARB_occlusion_query
    {
        .extension = "GL_ARB_occlusion_query",
        .suffix = "ARB",
        .ver_gl = QGL_VER(1, 5),
        .ver_es = QGL_VER(3, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(BeginQuery),
            QGL_FN(DeleteQueries),
            QGL_FN(EndQuery),
            QGL_FN(GenQueries),
            QGL_FN(GetQueryObjectuiv),
            { NULL }
        }
    },

    // GL 2.0
    {
        .ver_gl = QGL_VER(2, 0),
        .ver_es = QGL_VER(2, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(AttachShader),
            QGL_FN(DetachShader),
            QGL_FN(BindAttribLocation),
            QGL_FN(BlendEquation),
            QGL_FN(CompileShader),
            QGL_FN(CreateProgram),
            QGL_FN(CreateShader),
            QGL_FN(DeleteProgram),
            QGL_FN(DeleteShader),
            QGL_FN(DrawBuffers),
            QGL_FN(DisableVertexAttribArray),
            QGL_FN(EnableVertexAttribArray),
            QGL_FN(GetAttribLocation),
            QGL_FN(GetProgramInfoLog),
            QGL_FN(GetProgramiv),
            QGL_FN(GetShaderInfoLog),
            QGL_FN(GetShaderiv),
            QGL_FN(GetUniformLocation),
            QGL_FN(LinkProgram),
            QGL_FN(ShaderSource),
            QGL_FN(Uniform1f),
            QGL_FN(Uniform1i),
            QGL_FN(Uniform1fv),
            QGL_FN(Uniform1iv),
            QGL_FN(Uniform2fv),
            QGL_FN(Uniform3fv),
            QGL_FN(Uniform4fv),
            QGL_FN(UniformMatrix3fv),
            QGL_FN(UniformMatrix4fv),
            QGL_FN(UseProgram),
            QGL_FN(VertexAttrib4f),
            QGL_FN(VertexAttribPointer),
            { NULL }
        }
    },

    // GL 3.0, ES 2.0
    {
        .ver_gl = QGL_VER(3, 0),
        .ver_es = QGL_VER(2, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(BindFramebuffer),
            QGL_FN(BindRenderbuffer),
            QGL_FN(CheckFramebufferStatus),
            QGL_FN(DeleteFramebuffers),
            QGL_FN(DeleteRenderbuffers),
            QGL_FN(FramebufferRenderbuffer),
            QGL_FN(FramebufferTexture2D),
            QGL_FN(GenFramebuffers),
            QGL_FN(GenRenderbuffers),
            QGL_FN(GenerateMipmap),
            QGL_FN(GetFramebufferAttachmentParameteriv),
            QGL_FN(RenderbufferStorage),
            { NULL }
        }
    },

    // GL 3.0, ES 3.0
    {
        .ver_gl = QGL_VER(3, 0),
        .ver_es = QGL_VER(3, 0),
        // NPOT textures are technically GL 2.0, but only enable them on 3.0 to
        // ensure full hardware support, including mipmaps.
        .caps = QGL_CAP_TEXTURE_MAX_LEVEL | QGL_CAP_TEXTURE_NON_POWER_OF_TWO,
        .functions = (const glfunction_t []) {
            QGL_FN(BindBufferBase),
            QGL_FN(FramebufferTextureLayer),
            QGL_FN(BindBufferRange),
            QGL_FN(BindVertexArray),
            QGL_FN(BlitFramebuffer),
            QGL_FN(ClearBufferfv),
            QGL_FN(DeleteVertexArrays),
            QGL_FN(GenVertexArrays),
            QGL_FN(GetStringi),
            /* Q2PRO-X 1.4 HDR auto-exposure (TZ 2026-06-10) — async PBO
             * readback of the 1x1 luminance meter result.  Both core in
             * GL 3.0 and GLES 3.0 (MapBufferRange replaces the legacy
             * non-ES glMapBuffer; UnmapBuffer is core alongside it). */
            QGL_FN(MapBufferRange),
            QGL_FN(UnmapBuffer),
            QGL_FN(VertexAttribIPointer),
            { NULL }
        }
    },

    // GL 3.0, not ES
    {
        .ver_gl = QGL_VER(3, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(BindFragDataLocation),
            { NULL }
        }
    },

    // GL 3.1, ES 3.0 — instancing.  Q2PRO-X 2026-04-27 perf — Phase 3
    // of Option O.  Pulls in glDrawElementsInstanced + glVertexAttribDivisor
    // for the visibility-overlay batched render path (src/refresh/main.c
    // GL_RenderVisOverlays).  Both entry points are core in GL 3.1 and
    // GLES 3.0 — covers ANGLE/win32egl ES 3.0+, native ES 3.0+, and any
    // modern desktop GL.
    //
    // Q2PRO-X AVFX Perf P3D 2026-05-10 — extended fallback path.  The
    // P3C bulk-snow renderer also depends on QGL_CAP_INSTANCING; on
    // ANGLE/ES 2.0 contexts and pre-3.1 desktop drivers the core entry
    // is unreachable, but `GL_ANGLE_instanced_arrays` and
    // `GL_ARB_instanced_arrays` (paired with `GL_ARB_draw_instanced`)
    // expose suffixed entry points that map onto the same qglXxx
    // function pointers.  Sections are tried in order; on modern
    // drivers all three may match and the last successful one wins
    // — that is harmless because the suffixed entry points are
    // aliased to core in those drivers.
    {
        .ver_gl = QGL_VER(3, 1),
        .ver_es = QGL_VER(3, 0),
        .caps = QGL_CAP_INSTANCING,
        .functions = (const glfunction_t []) {
            QGL_FN(DrawElementsInstanced),
            QGL_FN(VertexAttribDivisor),
            { NULL }
        }
    },

    // ANGLE_instanced_arrays — covers Win32 ANGLE / WebGL contexts that
    // expose ES 2.0 + extension instead of ES 3.0 core.
    {
        .extension = "GL_ANGLE_instanced_arrays",
        .suffix = "ANGLE",
        .caps = QGL_CAP_INSTANCING,
        .functions = (const glfunction_t []) {
            QGL_FN(DrawElementsInstanced),
            QGL_FN(VertexAttribDivisor),
            { NULL }
        }
    },

    // ARB_instanced_arrays — desktop GL pre-3.1 fallback.  GL_ARB_instanced_arrays
    // defines glVertexAttribDivisorARB and is the more recent of the two
    // related ARBs; on every driver that ships it the matching
    // glDrawElementsInstancedARB from GL_ARB_draw_instanced is also
    // present (NV/AMD/Intel all bundled them).  If for some reason
    // glDrawElementsInstancedARB fails to load the loader skips the
    // section without setting QGL_CAP_INSTANCING.
    {
        .extension = "GL_ARB_instanced_arrays",
        .suffix = "ARB",
        .caps = QGL_CAP_INSTANCING,
        .functions = (const glfunction_t []) {
            QGL_FN(DrawElementsInstanced),
            QGL_FN(VertexAttribDivisor),
            { NULL }
        }
    },

    // GL 3.1
    // ES 3.2
    {
        .ver_gl = QGL_VER(3, 1),
        .ver_es = QGL_VER(3, 2),
        .caps = QGL_CAP_BUFFER_TEXTURE,
        .functions = (const glfunction_t []) {
            QGL_FN(TexBuffer),
            { NULL }
        }
    },

    // GL 3.1
    // ARB_uniform_buffer_object
    {
        .extension = "GL_ARB_uniform_buffer_object",
        .ver_gl = QGL_VER(3, 1),
        .ver_es = QGL_VER(3, 0),
        .caps = QGL_CAP_SHADER,
        .functions = (const glfunction_t []) {
            QGL_FN(GetActiveUniformBlockiv),
            QGL_FN(GetUniformBlockIndex),
            QGL_FN(UniformBlockBinding),
            { NULL }
        }
    },

    // GL 3.2, ES 3.0
    // GL_ARB_sync
    {
        .extension = "GL_ARB_sync",
        .ver_gl = QGL_VER(3, 2),
        .ver_es = QGL_VER(3, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(ClientWaitSync),
            QGL_FN(DeleteSync),
            QGL_FN(FenceSync),
            { NULL }
        }
    },

    // GL 4.1, ES 3.0
    // GL_ARB_get_program_binary — Q2PRO-X 1.4 persistent shader binary
    // cache 2026-06-04.  Used to save/reload linked GL programs and skip
    // GLSL compile/link on warm runs.
    {
        .extension = "GL_ARB_get_program_binary",
        .ver_gl = QGL_VER(4, 1),
        .ver_es = QGL_VER(3, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(GetProgramBinary),
            QGL_FN(ProgramBinary),
            QGL_FN(ProgramParameteri),
            { NULL }
        }
    },

    // GL_ARB/KHR_parallel_shader_compile — Q2PRO-X 1.4 parallel shader prewarm
    // 2026-06-07.  Extension-string driven (no core ver) so the suffixed entry
    // point glMaxShaderCompilerThreadsARB/KHR is resolved by suffix.  Both map to
    // the same qglMaxShaderCompilerThreads; absent on both ⇒ NULL ⇒ serial.
    {
        .extension = "GL_ARB_parallel_shader_compile",
        .suffix = "ARB",
        .functions = (const glfunction_t []) {
            QGL_FN(MaxShaderCompilerThreads),
            { NULL }
        }
    },
    {
        .extension = "GL_KHR_parallel_shader_compile",
        .suffix = "KHR",
        .functions = (const glfunction_t []) {
            QGL_FN(MaxShaderCompilerThreads),
            { NULL }
        }
    },

    // GL 4.1
    {
        .ver_gl = QGL_VER(4, 1),
        .ver_es = QGL_VER(1, 0),
        .functions = (const glfunction_t []) {
            QGL_FN(ClearDepthf),
            QGL_FN(DepthRangef),
            { NULL }
        }
    },

    // GL 4.0 (desktop) — hardware tessellation.  Q2PRO-X 1.5 WGL SP-Geo
    // tessellation.  DESKTOP ONLY: no .ver_es is set, and there is no
    // GL_EXT_tessellation_shader/ES fallback section on purpose, so win32egl
    // (ANGLE / GLES) never resolves qglPatchParameteri and never gains
    // QGL_CAP_TESSELLATION — it keeps the accepted CPU-baked SP-Geo path.
    {
        .ver_gl = QGL_VER(4, 0),
        .caps = QGL_CAP_TESSELLATION,
        .functions = (const glfunction_t []) {
            QGL_FN(PatchParameteri),
            { NULL }
        }
    },
    {
        .extension = "GL_ARB_tessellation_shader",
        .caps = QGL_CAP_TESSELLATION,
        .functions = (const glfunction_t []) {
            QGL_FN(PatchParameteri),
            { NULL }
        }
    },

    // GL 4.3
    // KHR_debug
    {
        .extension = "GL_KHR_debug",
        .suffix = "?KHR",
        .ver_gl = QGL_VER(4, 3),
        .ver_es = QGL_VER(3, 2),
        .functions = (const glfunction_t []) {
            QGL_FN(DebugMessageCallback),
            QGL_FN(DebugMessageControl),
            { NULL }
        }
    },

    // GL 4.3
    // ES 3.1
    {
        .ver_gl = QGL_VER(4, 3),
        .ver_es = QGL_VER(3, 1),
        .caps = QGL_CAP_SHADER_STORAGE,
    },

    // GL 4.4
    {
        .ver_gl = QGL_VER(4, 4),
        .caps = QGL_CAP_QUERY_RESULT_NO_WAIT,
    },

    // GL 4.4
    // ARB_multi_bind
    {
        .ver_gl = QGL_VER(4, 4),
        .extension = "GL_ARB_multi_bind",
        .functions = (const glfunction_t []) {
            QGL_FN(BindTextures),
            { NULL }
        }
    },

    // GL 4.4
    // ARB_buffer_storage — persistent mapped streaming candidate.  Q2PRO-X 1.4 G0b
    // loads it as a capability PROBE only (never called yet); G2 will use it.
    {
        .ver_gl = QGL_VER(4, 4),
        .extension = "GL_ARB_buffer_storage",
        .functions = (const glfunction_t []) {
            QGL_FN(BufferStorage),
            { NULL }
        }
    },

    // ES: EXT_buffer_storage (glBufferStorageEXT) — same persistent-mapping family
    // on GLES contexts that expose it (probe only).
    {
        .extension = "GL_EXT_buffer_storage",
        .suffix = "EXT",
        .functions = (const glfunction_t []) {
            QGL_FN(BufferStorage),
            { NULL }
        }
    },

    // GL 4.2 / ES 3.0
    // ARB_texture_storage — immutable 2D texture storage.  Q2PRO-X 1.4 G4a
    // capability probe (G4b converts renderer-owned FBO textures); single
    // entrypoint so the 2D cap never fails on a missing optional 3D entrypoint.
    {
        .ver_gl = QGL_VER(4, 2),
        .ver_es = QGL_VER(3, 0),
        .extension = "GL_ARB_texture_storage",
        .functions = (const glfunction_t []) {
            QGL_FN(TexStorage2D),
            { NULL }
        },
        .caps = QGL_CAP_TEXTURE_STORAGE,
    },

    // GL 4.5
    // ARB_direct_state_access — Q2PRO-X 1.4 G4a: full entrypoint set + capability
    // for the G4b renderer-owned FBO/texture DSA conversion.  All are core GL 4.5,
    // so on a 4.5+ core context they are guaranteed present (same contract as the
    // pre-existing BindTextureUnit core load); win32egl/ES lacks the extension and
    // skips the whole section (DSAfull=no).
    {
        .ver_gl = QGL_VER(4, 5),
        .extension = "GL_ARB_direct_state_access",
        .functions = (const glfunction_t []) {
            QGL_FN(BindTextureUnit),
            QGL_FN(CreateTextures),
            QGL_FN(TextureStorage2D),
            QGL_FN(TextureParameteri),
            QGL_FN(TextureParameteriv),
            QGL_FN(TextureSubImage2D),
            QGL_FN(GenerateTextureMipmap),
            QGL_FN(CreateFramebuffers),
            QGL_FN(NamedFramebufferTexture),
            QGL_FN(NamedFramebufferRenderbuffer),
            QGL_FN(NamedFramebufferDrawBuffers),
            QGL_FN(CheckNamedFramebufferStatus),
            QGL_FN(CreateRenderbuffers),
            QGL_FN(NamedRenderbufferStorage),
            { NULL }
        },
        .caps = QGL_CAP_DIRECT_STATE_ACCESS_FULL,
    },

    // GL 4.5
    // ARB_robustness
    {
        .extension = "GL_ARB_robustness",
        .suffix = "ARB",
        .ver_gl = QGL_VER(4, 5),
        .ver_es = QGL_VER(3, 2),
        .functions = (const glfunction_t []) {
            QGL_FN(ReadnPixels),
            { NULL }
        }
    },

    // GL 4.6
    // EXT_texture_filter_anisotropic
    {
        .extension = "GL_EXT_texture_filter_anisotropic",
        .ver_gl = QGL_VER(4, 6),
        .caps = QGL_CAP_TEXTURE_ANISOTROPY
    },

    // ARB_fragment_program
    {
        .extension = "GL_ARB_fragment_program",
        .functions = (const glfunction_t []) {
            QGL_FN(BindProgramARB),
            QGL_FN(DeleteProgramsARB),
            QGL_FN(GenProgramsARB),
            QGL_FN(ProgramLocalParameter4fvARB),
            QGL_FN(ProgramStringARB),
            { NULL }
        }
    },

    // EXT_compiled_vertex_array
    {
        .extension = "GL_EXT_compiled_vertex_array",
        .functions = (const glfunction_t []) {
            QGL_FN(LockArraysEXT),
            QGL_FN(UnlockArraysEXT),
            { NULL }
        }
    },
};

static const char *const es_prefixes[] = {
    "OpenGL ES-CM ",
    "OpenGL ES-CL ",
    "OpenGL ES "
};

static int parse_version(const char *s)
{
    int major, minor;

    if (sscanf(s, "%d.%d", &major, &minor) < 2)
        return 0;

    if (major < 1 || major > (INT_MAX - 99) / 100 || minor < 0 || minor > 99)
        return 0;

    return QGL_VER(major, minor);
}

static bool parse_gl_version(void)
{
    const char *s;
    int ver;
    bool gl_es = false;

    qglGetString = vid->get_proc_addr("glGetString");
    if (!qglGetString)
        return false;

    Com_DPrintf("GL_VENDOR: %s\n", qglGetString(GL_VENDOR));
    Com_DPrintf("GL_RENDERER: %s\n", qglGetString(GL_RENDERER));

    // get version string
    s = (const char *)qglGetString(GL_VERSION);
    if (!s || !*s)
        return false;

    Com_DPrintf("GL_VERSION: %s\n", s);

    // parse ES profile prefix
    for (int i = 0; i < q_countof(es_prefixes); i++) {
        size_t len = strlen(es_prefixes[i]);
        if (!strncmp(s, es_prefixes[i], len)) {
            s += len;
            gl_es = true;
            break;
        }
    }

    // parse version
    ver = parse_version(s);
    if (gl_es) {
        gl_config.ver_es = ver;
        if (ver >= QGL_VER(3, 0))
            gl_config.webgl = strstr(s, "WebGL");
        return ver;
    }

    // reject GL 1.0
    if (ver >= QGL_VER(1, 1)) {
        gl_config.ver_gl = ver;
        return true;
    }

    return false;
}

static bool parse_glsl_version(void)
{
    const char *s;

    if (gl_config.ver_gl < QGL_VER(2, 0) && gl_config.ver_es < QGL_VER(2, 0))
        return true;

    s = (const char *)qglGetString(GL_SHADING_LANGUAGE_VERSION);
    if (!s || !*s)
        return false;

    Com_DPrintf("GL_SHADING_LANGUAGE_VERSION: %s\n", s);

    if (gl_config.ver_es && !strncmp(s, "OpenGL ES GLSL ES ", 18))
        s += 18;

    gl_config.ver_sl = parse_version(s);
    return gl_config.ver_sl;
}

static bool extension_blacklisted(const char *search)
{
    cvar_t *var = Cvar_FindVar(search);

    if (!var) {
        char buffer[MAX_QPATH];
        Q_strlcpy(buffer, search, sizeof(buffer));
        Q_strlwr(buffer);
        var = Cvar_FindVar(buffer);
    }

    return var && !strcmp(var->string, "0");
}

static bool extension_present(const char *search)
{
    const char *s, *p;
    size_t len;

    if (!search || !*search)
        return false;

    if (qglGetStringi) {
        GLint count = 0;
        qglGetIntegerv(GL_NUM_EXTENSIONS, &count);

        for (int i = 0; i < count; i++) {
            s = (const char *)qglGetStringi(GL_EXTENSIONS, i);
            if (s && !strcmp(s, search))
                return true;
        }

        return false;
    }

    s = (const char *)qglGetString(GL_EXTENSIONS);
    if (!s)
        return false;

    len = strlen(search);
    while (*s) {
        p = Q_strchrnul(s, ' ');
        if (p - s == len && !memcmp(s, search, len))
            return true;
        if (!*p)
            break;
        s = p + 1;
    }

    return false;
}

void QGL_Shutdown(void)
{
    for (int i = 0; i < q_countof(sections); i++) {
        const glsection_t *sec = &sections[i];
        const glfunction_t *func;

        if (sec->functions)
            for (func = sec->functions; func->name; func++)
                *(void **)func->dest = NULL;
    }
}

bool QGL_Init(void)
{
    if (!parse_gl_version()) {
        Com_EPrintf("OpenGL returned invalid version string\n");
        return false;
    }

    if (!parse_glsl_version()) {
        Com_EPrintf("OpenGL returned invalid GLSL version string\n");
        return false;
    }

    if (gl_config.ver_gl >= QGL_VER(3, 0) || gl_config.ver_es >= QGL_VER(3, 0)) {
        qglGetStringi = vid->get_proc_addr("glGetStringi");
        qglGetIntegerv = vid->get_proc_addr("glGetIntegerv");
        if (!qglGetStringi || !qglGetIntegerv) {
            Com_EPrintf("Required OpenGL entry points not found\n");
            return false;
        }
    }

    int non_compat_ver = 0;
    if (gl_config.ver_gl >= QGL_VER(3, 2)) {
        // Profile is correctly set by Mesa, but can be 0 for compatibility
        // context on NVidia. Thus only check for core bit.
        GLint profile = 0;
        qglGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile);
        if (profile & GL_CONTEXT_CORE_PROFILE_BIT)
            non_compat_ver = gl_config.ver_gl;
    } else if (gl_config.ver_gl == QGL_VER(3, 1)) {
        if (!extension_present("GL_ARB_compatibility"))
            non_compat_ver = gl_config.ver_gl;
    } else if (gl_config.ver_gl == QGL_VER(3, 0)) {
        // 3.0 deprecates functionality removed by 3.1. If forward compatible
        // bit is set, it also removes this functionality.
        GLint flags = 0;
        qglGetIntegerv(GL_CONTEXT_FLAGS, &flags);
        if (flags & GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT)
            non_compat_ver = QGL_VER(3, 1);
    }

    if (gl_config.ver_es) {
        Com_DPrintf("Detected OpenGL ES %d.%d\n",
                    QGL_UNPACK_VER(gl_config.ver_es));
    } else if (gl_config.ver_gl >= QGL_VER(3, 2) || non_compat_ver) {
        Com_DPrintf("Detected OpenGL %d.%d (%s profile)\n",
                    QGL_UNPACK_VER(gl_config.ver_gl),
                    non_compat_ver ? "core" : "compatibility");
    } else {
        Com_DPrintf("Detected OpenGL %d.%d\n",
                    QGL_UNPACK_VER(gl_config.ver_gl));
    }

    for (int i = 0; i < q_countof(sections); i++) {
        const glsection_t *sec = &sections[i];
        const glfunction_t *func;
        bool core;

        if (sec->excl_gl && non_compat_ver >= sec->excl_gl)
            continue;
        if (sec->excl_es && gl_config.ver_es >= sec->excl_es)
            continue;

        core  = sec->ver_gl && gl_config.ver_gl >= sec->ver_gl;
        core |= sec->ver_es && gl_config.ver_es >= sec->ver_es;

        if (!core) {
            if (!extension_present(sec->extension))
                continue;
            if (extension_blacklisted(sec->extension)) {
                Com_Printf("Blacklisted extension %s\n", sec->extension);
                continue;
            }
        }

        if (sec->functions) {
            const char *suffix = sec->suffix;

            // GL_KHR_debug weirdness
            if (*suffix == '?') {
                if (gl_config.ver_es)
                    suffix++;
                else
                    suffix = "";
            }

            for (func = sec->functions; func->name; func++) {
                const char *name = func->name;

                // add suffix if this is an extension
                // P3D 2026-05-10: format widened from %.3s to %.7s so
                // 5-char ANGLE suffix loads correctly; bound matches
                // the new char[8] suffix array (1 byte for '\0').
                if (!core && *suffix)
                    name = va("%s%.7s", name, suffix);

                void *addr = vid->get_proc_addr(name);
                if (!addr) {
                    Com_EPrintf("Couldn't get entry point: %s\n", name);
                    break;
                }

                *(void **)func->dest = addr;
            }

            if (func->name) {
                if (core) {
                    Com_EPrintf("Required OpenGL entry points not found\n");
                    return false;
                }

                // NULL out all functions
                for (func = sec->functions; func->name; func++)
                    *(void **)func->dest = NULL;

                Com_EPrintf("Couldn't load extension %s\n", sec->extension);
                continue;
            }
        }

        if (!core)
            Com_DPrintf("Loaded extension %s\n", sec->extension);

        gl_config.caps |= sec->caps;
    }

    if (gl_config.ver_es) {
        // don't ever attempt to use shaders with GL ES < 3.0, or GLSL ES < 3.0
        if (gl_config.ver_es < QGL_VER(3, 0) || gl_config.ver_sl < QGL_VER(3, 0))
            gl_config.caps &= ~QGL_CAP_SHADER;
    } else {
        // don't ever attempt to use shaders with GL < 3.0, or GLSL < 1.30
        if (gl_config.ver_gl < QGL_VER(3, 0) || gl_config.ver_sl < QGL_VER(1, 30))
            gl_config.caps &= ~QGL_CAP_SHADER;
    }

    // reject unsupported configurations, such as GL ES 2.0
    if (!(gl_config.caps & (QGL_CAP_LEGACY | QGL_CAP_SHADER))) {
        Com_EPrintf("Unsupported OpenGL version: %s\n", qglGetString(GL_VERSION));
        return false;
    }

#if !USE_GLES
    // reject if GL_UNSIGNED_INT indices are not supported
    if (!(gl_config.caps & QGL_CAP_ELEMENT_INDEX_UINT)) {
        Com_EPrintf("UINT indices are not supported, recompile with USE_GLES.\n");
        return false;
    }
#endif

    // disable qglLineWidth in forward compatible core profile contexts
    if (non_compat_ver >= QGL_VER(3, 1)) {
        GLint flags = 0;
        qglGetIntegerv(GL_CONTEXT_FLAGS, &flags);
        if (flags & GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT) {
            Com_DPrintf("Detected forward compatible context\n");
            qglLineWidth = NULL;
        }
    }

    if (gl_config.ver_es >= QGL_VER(3, 0) && !gl_config.webgl)
        gl_config.webgl = extension_present("GL_ANGLE_webgl_compatibility");

    // disable client vertex arrays in WebGL contexts
    if (gl_config.webgl) {
        Com_DPrintf("Detected WebGL compatible context\n");
        gl_config.caps &= ~QGL_CAP_CLIENT_VA;
    }

    Com_DPrintf("Detected OpenGL capabilities: %#x\n", gl_config.caps);
    return true;
}
