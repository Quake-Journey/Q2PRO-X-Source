/*
Copyright (C) 2003-2006 Andrey Nazarov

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

#include "gl.h"

glState_t gls;

const glbackend_t *gl_backend;

const mat4_t gl_identity = { [0] = 1, [5] = 1, [10] = 1, [15] = 1 };

// for uploading
void GL_ForceTexture(glTmu_t tmu, GLuint texnum)
{
    GL_ActiveTexture(tmu);

    if (gls.texnums[tmu] == texnum)
        return;

    qglBindTexture(GL_TEXTURE_2D, texnum);
    gls.texnums[tmu] = texnum;

    c.texSwitches++;
}

// for drawing
void GL_BindTexture(glTmu_t tmu, GLuint texnum)
{
#if USE_DEBUG
    if (gl_nobind->integer && tmu == TMU_TEXTURE)
        texnum = TEXNUM_DEFAULT;
#endif

    if (gls.texnums[tmu] == texnum)
        return;

    if (qglBindTextureUnit) {
        qglBindTextureUnit(tmu, texnum);
    } else {
        GL_ActiveTexture(tmu);
        qglBindTexture(GL_TEXTURE_2D, texnum);
    }
    gls.texnums[tmu] = texnum;

    c.texSwitches++;
}

/* Q2PRO-X 1.5 AVFX Surface Materials (Codex 2026-07-22 §5) — GL_TEXTURE_2D_ARRAY
 * bindings, in a cache separate from the 2D texnums. Draw path (tracked). */
void GL_BindTextureArray(glTmu_t tmu, GLuint texnum)
{
    if (gls.texnum_arrays[tmu] == texnum)
        return;

    if (qglBindTextureUnit) {
        qglBindTextureUnit(tmu, texnum);
    } else {
        GL_ActiveTexture(tmu);
        qglBindTexture(GL_TEXTURE_2D_ARRAY, texnum);
    }
    gls.texnum_arrays[tmu] = texnum;

    c.texSwitches++;
}

/* Upload path — always establishes the active unit + array-target binding even under
 * DSA, because the following qglTexParameteri/qglTexImage3D are target-based. */
void GL_ForceTextureArray(glTmu_t tmu, GLuint texnum)
{
    GL_ActiveTexture(tmu);
    qglBindTexture(GL_TEXTURE_2D_ARRAY, texnum);
    gls.texnum_arrays[tmu] = texnum;

    c.texSwitches++;
}

void GL_ForceCubemap(GLuint texnum)
{
    GL_ActiveTexture(TMU_TEXTURE);

    if (gls.texnumcube == texnum)
        return;

    qglBindTexture(GL_TEXTURE_CUBE_MAP, texnum);
    gls.texnumcube = texnum;

    c.texSwitches++;
}

void GL_BindCubemap(GLuint texnum)
{
    if (!gl_drawsky->integer)
        texnum = TEXNUM_CUBEMAP_BLACK;

    if (gls.texnumcube == texnum)
        return;

    if (qglBindTextureUnit) {
        qglBindTextureUnit(TMU_TEXTURE, texnum);
    } else {
        GL_ActiveTexture(TMU_TEXTURE);
        qglBindTexture(GL_TEXTURE_CUBE_MAP, texnum);
    }
    gls.texnumcube = texnum;

    c.texSwitches++;
}

void GL_DeleteBuffers(GLsizei n, const GLuint *buffers)
{
    int i, j;

    for (i = 0; i < n; i++)
        if (buffers[i])
            break;
    if (i == n)
        return;

    Q_assert(qglDeleteBuffers);
    qglDeleteBuffers(n, buffers);

    // invalidate bindings
    for (i = 0; i < n; i++)
        for (j = 0; j < GLB_COUNT; j++)
            if (gls.currentbuffer[j] == buffers[i])
                gls.currentbuffer[j] = 0;
}

void GL_CommonStateBits(glStateBits_t bits)
{
    static bool mirror_capture_separate_alpha;
    glStateBits_t diff = (glStateBits_t)GL_StateDiff(gls.state_bits, bits);
    const bool want_capture_alpha = glr.avfx_mirror_model_layer
                                 && (bits & GLS_BLEND_MASK)
                                 && qglBlendFuncSeparate;

    if ((diff & GLS_BLEND_MASK)
        || want_capture_alpha != mirror_capture_separate_alpha) {
        if (bits & GLS_BLEND_MASK) {
            qglEnable(GL_BLEND);
            /* Q2PRO-X 2026-06-14 — renderer invariant: all existing engine
             * blend modes are additive/over/modulate under GL_FUNC_ADD.
             * Raw AVFX passes also rely on this; make it explicit so a
             * backend-specific or external state leak cannot turn additive
             * light sprites into subtractive/dark marks. */
            if (qglBlendEquation)
                qglBlendEquation(GL_FUNC_ADD);
            if (bits & GLS_BLEND_BLEND) {
                if (want_capture_alpha)
                    qglBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                         GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                else
                    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            } else if (bits & GLS_BLEND_ADD) {
                if (want_capture_alpha)
                    qglBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE,
                                         GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                else
                    qglBlendFunc(GL_SRC_ALPHA, GL_ONE);
            }
            else if (bits & GLS_BLEND_MODULATE)
                qglBlendFunc(GL_DST_COLOR, GL_ONE);
            else if (bits & GLS_BLEND_PREMULT_OVER)
                qglBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        } else {
            qglDisable(GL_BLEND);
        }
        mirror_capture_separate_alpha = want_capture_alpha;
    }

    if (diff & GLS_DEPTHMASK_FALSE) {
        if (bits & GLS_DEPTHMASK_FALSE)
            qglDepthMask(GL_FALSE);
        else
            qglDepthMask(GL_TRUE);
    }

    if (diff & GLS_DEPTHTEST_DISABLE) {
        if (bits & GLS_DEPTHTEST_DISABLE)
            qglDisable(GL_DEPTH_TEST);
        else
            qglEnable(GL_DEPTH_TEST);
    }

    if (diff & GLS_CULL_DISABLE) {
        if (bits & GLS_CULL_DISABLE)
            qglDisable(GL_CULL_FACE);
        else
            qglEnable(GL_CULL_FACE);
    }
}

void GL_ScrollPos(vec2_t scroll, glStateBits_t bits)
{
    float speed = 1.6f;

    if (bits & (GLS_SCROLL_X | GLS_SCROLL_Y))
        speed = 0.78125f;
    else if (bits & GLS_SCROLL_SLOW)
        speed = 0.5f;

    if (bits & GLS_SCROLL_FLIP)
        speed = -speed;

    speed *= glr.fd.time;

    if (bits & GLS_SCROLL_Y) {
        scroll[0] = 0;
        scroll[1] = speed;
    } else {
        scroll[0] = -speed;
        scroll[1] = 0;
    }
}

void GL_Ortho(GLfloat xmin, GLfloat xmax, GLfloat ymin, GLfloat ymax, GLfloat znear, GLfloat zfar)
{
    GLfloat width, height, depth;
    mat4_t matrix;

    width  = xmax - xmin;
    height = ymax - ymin;
    depth  = zfar - znear;

    matrix[ 0] = 2 / width;
    matrix[ 4] = 0;
    matrix[ 8] = 0;
    matrix[12] = -(xmax + xmin) / width;

    matrix[ 1] = 0;
    matrix[ 5] = 2 / height;
    matrix[ 9] = 0;
    matrix[13] = -(ymax + ymin) / height;

    matrix[ 2] = 0;
    matrix[ 6] = 0;
    matrix[10] = -2 / depth;
    matrix[14] = -(zfar + znear) / depth;

    matrix[ 3] = 0;
    matrix[ 7] = 0;
    matrix[11] = 0;
    matrix[15] = 1;

    gl_backend->load_matrix(GL_PROJECTION, matrix);
}

void GL_Setup2D(void)
{
    // Q2PRO-X: when a presentation rect is active, restrict 2D viewport+ortho
    // to it so HUD/menus/UI render inside the aspect-preserved content area.
    int px = draw.present_active ? draw.present_x : 0;
    int py = draw.present_active ? draw.present_y : 0;
    int pw = draw.present_active ? draw.present_w : r_config.width;
    int ph = draw.present_active ? draw.present_h : r_config.height;

    GL_ViewportTracked(px, r_config.height - py - ph, pw, ph);

    GL_Ortho(0, pw, ph, 0, -1, 1);
    draw.scale = 1;

    draw.colors[0].u32 = U32_WHITE;
    draw.colors[1].u32 = U32_WHITE;

    if (draw.scissor) {
        qglDisable(GL_SCISSOR_TEST);
        draw.scissor = false;
    }

    if (gl_backend->setup_2d)
        gl_backend->setup_2d();

    gl_backend->load_matrix(GL_MODELVIEW, gl_identity);
}

void GL_Frustum(GLfloat fov_x, GLfloat fov_y, GLfloat reflect_x)
{
    GLfloat xmin, xmax, ymin, ymax, zfar, znear;
    GLfloat width, height, depth;
    mat4_t matrix;

    znear = gl_znear->value;

    if (glr.fd.rdflags & RDF_NOWORLDMODEL)
        zfar = 2048;
    else
        zfar = gl_static.world.size * 2;

    xmax = znear * tanf(fov_x * (M_PIf / 360));
    xmin = -xmax;

    ymax = znear * tanf(fov_y * (M_PIf / 360));
    ymin = -ymax;

    width  = xmax - xmin;
    height = ymax - ymin;
    depth  = zfar - znear;

    matrix[ 0] = reflect_x * 2 * znear / width;
    matrix[ 4] = 0;
    matrix[ 8] = (xmax + xmin) / width;
    matrix[12] = 0;

    matrix[ 1] = 0;
    matrix[ 5] = 2 * znear / height;
    matrix[ 9] = (ymax + ymin) / height;
    matrix[13] = 0;

    matrix[ 2] = 0;
    matrix[ 6] = 0;
    matrix[10] = -(zfar + znear) / depth;
    matrix[14] = -2 * zfar * znear / depth;

    matrix[ 3] = 0;
    matrix[ 7] = 0;
    matrix[11] = -1;
    matrix[15] = 0;

    gl_backend->load_matrix(GL_PROJECTION, matrix);
}

// Sub-frustum projection for tiled rendering.
// tile_x0..tile_x1, tile_y0..tile_y1 are normalized [0,1] within the full virtual frame.
void GL_TileFrustum(GLfloat fov_x, GLfloat fov_y, GLfloat reflect_x,
                    float tile_x0, float tile_y0, float tile_x1, float tile_y1)
{
    GLfloat zfar, znear;
    mat4_t matrix;

    znear = gl_znear->value;
    if (glr.fd.rdflags & RDF_NOWORLDMODEL)
        zfar = 2048;
    else
        zfar = gl_static.world.size * 2;

    // Full frustum extents at znear.
    GLfloat full_right = znear * tanf(fov_x * (M_PIf / 360));
    GLfloat full_left  = -full_right;
    GLfloat full_top   = znear * tanf(fov_y * (M_PIf / 360));
    GLfloat full_bottom = -full_top;

    // Map tile bounds to asymmetric frustum.
    GLfloat xmin = full_left  + tile_x0 * (full_right - full_left);
    GLfloat xmax = full_left  + tile_x1 * (full_right - full_left);
    GLfloat ymin = full_bottom + (1.0f - tile_y1) * (full_top - full_bottom);
    GLfloat ymax = full_bottom + (1.0f - tile_y0) * (full_top - full_bottom);

    GLfloat width  = xmax - xmin;
    GLfloat height = ymax - ymin;
    GLfloat depth  = zfar - znear;

    matrix[ 0] = reflect_x * 2 * znear / width;
    matrix[ 4] = 0;
    matrix[ 8] = (xmax + xmin) / width;
    matrix[12] = 0;

    matrix[ 1] = 0;
    matrix[ 5] = 2 * znear / height;
    matrix[ 9] = (ymax + ymin) / height;
    matrix[13] = 0;

    matrix[ 2] = 0;
    matrix[ 6] = 0;
    matrix[10] = -(zfar + znear) / depth;
    matrix[14] = -2 * zfar * znear / depth;

    matrix[ 3] = 0;
    matrix[ 7] = 0;
    matrix[11] = -1;
    matrix[15] = 0;

    gl_backend->load_matrix(GL_PROJECTION, matrix);
}

void GL_RotateForViewer(void)
{
    GLfloat *matrix = glr.viewmatrix;

    AnglesToAxis(glr.fd.viewangles, glr.viewaxis);

    matrix[ 0] = -glr.viewaxis[1][0];
    matrix[ 4] = -glr.viewaxis[1][1];
    matrix[ 8] = -glr.viewaxis[1][2];
    matrix[12] = DotProduct(glr.viewaxis[1], glr.fd.vieworg);

    matrix[ 1] = glr.viewaxis[2][0];
    matrix[ 5] = glr.viewaxis[2][1];
    matrix[ 9] = glr.viewaxis[2][2];
    matrix[13] = -DotProduct(glr.viewaxis[2], glr.fd.vieworg);

    matrix[ 2] = -glr.viewaxis[0][0];
    matrix[ 6] = -glr.viewaxis[0][1];
    matrix[10] = -glr.viewaxis[0][2];
    matrix[14] = DotProduct(glr.viewaxis[0], glr.fd.vieworg);

    matrix[ 3] = 0;
    matrix[ 7] = 0;
    matrix[11] = 0;
    matrix[15] = 1;

    GL_ForceMatrix(matrix);
}

void GL_Setup3D(void)
{
    if (glr.framebuffer_bound) {
        GL_ViewportTracked(0, 0, glr.scene_width, glr.scene_height);
    } else {
        // Q2PRO-X: glr.fd.x/y are content-local; add the active presentation
        // offset so the 3D viewport lands at the correct place inside the
        // window when pillarbox aspect-fit is active.
        int px = draw.present_active ? draw.present_x : 0;
        int py = draw.present_active ? draw.present_y : 0;
        int abs_x = px + glr.fd.x;
        int abs_y = py + glr.fd.y;
        GL_ViewportTracked(abs_x, r_config.height - (abs_y + glr.fd.height),
                    glr.fd.width, glr.fd.height);
    }

    GL_Frustum(glr.fd.fov_x, glr.fd.fov_y, 1.0f);

    GL_RotateForViewer();

    /* Shader camera rays must describe the SAME view as this frame's depth.
     * setup_3d copies glr.viewaxis into the shared reconstruction uniforms;
     * before RotateForViewer it read the previous frame (or another view).
     * Tessellated puddles then reconstructed outside their fixed footprints
     * and disappeared on camera motion. No extra work or LOD change. */
    if (gl_backend->setup_3d)
        gl_backend->setup_3d();

    // enable depth writes before clearing
    GL_StateBits(GLS_DEFAULT);
    /* Q2PRO-X AVFX hardening: several custom render passes use raw
     * qglDepthMask(GL_FALSE) and then invalidate the state cache.  Do
     * not trust cached state for the next-frame depth clear; force the
     * real GL depth write mask on immediately before clearing.  If this
     * mask stays false, the scene can visually look like a stale/frozen
     * frame while frame timings remain normal. */
    qglDepthMask(GL_TRUE);

    /* Q2PRO-X 2026-05-16 — also clear the color buffer for
     * RDF_NOWORLDMODEL sub-refdefs (the player setup / demo browser
     * preview screens) WHEN an offscreen FBO is bound.  Without a
     * color clear the FBO retains the previous frame's model render
     * — producing a visible ghost trail of the previous animation
     * pose when post-process / render-scale / bloom routes the
     * scene through the offscreen FBO.
     *
     * Gated on `glr.framebuffer_bound` because:
     *   - With FBO bound the FBO is sized to the sub-refdef rect
     *     (see GL_ApplyRenderScale), so a full FBO color clear is
     *     equivalent to a viewport-scoped clear and is safe.
     *   - Without FBO bound the clear would target the main
     *     framebuffer at full screen extent and would obliterate
     *     the menu chrome (the playerconfig menu draws chrome on
     *     the main FB BEFORE R_RenderFrame).  In that case the
     *     caller's pre-R_RenderFrame R_DrawFill32 backdrop covers
     *     the rect on the main FB.
     *
     * For normal in-world gameplay rendering the world geometry
     * fills every pixel so the color clear is unnecessary and we
     * skip it via the RDF_NOWORLDMODEL gate. */
    GLbitfield clear_bits = GL_DEPTH_BUFFER_BIT | gl_static.stencil_buffer_bit;
    if ((glr.fd.rdflags & RDF_NOWORLDMODEL) && glr.framebuffer_bound)
        clear_bits |= GL_COLOR_BUFFER_BIT;
    /* HF36 (Codex round-9): qglClear obeys the stencil write mask.
     * Any prior pass that left mask=0x00 (read-only stencil) would
     * silently skip the stencil clear here, preserving stale sky bits
     * across frames.  Force the mask wide open before clearing so the
     * clear actually clears.  Hardens every stencil user, not just
     * stars. */
    if (gl_static.stencil_buffer_bit)
        qglStencilMask(0xFF);
    qglClear(clear_bits);
}

void GL_DrawOutlines(GLsizei count, GLenum type, const void *indices)
{
    GL_BindTexture(TMU_TEXTURE, TEXNUM_WHITE);
    GL_StateBits(GLS_DEPTHMASK_FALSE | GLS_TEXTURE_REPLACE | (gls.state_bits & GLS_MESH_MASK));
    if (gls.currentva)
        GL_ArrayBits(GLA_VERTEX);
    GL_DepthRange(0, 0);

    if (qglPolygonMode) {
        qglPolygonMode(GL_FRONT_AND_BACK, GL_LINE);

        if (type)
            qglDrawElements(GL_TRIANGLES, count, type, indices);
        else
            qglDrawArrays(GL_TRIANGLES, 0, count);

        qglPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    } else if (type) {
        uintptr_t base = (uintptr_t)indices;
        uintptr_t size = 0;

        switch (type) {
        case GL_UNSIGNED_INT:
            size = 4 * 3;
            break;
        case GL_UNSIGNED_SHORT:
            size = 2 * 3;
            break;
        default:
            Q_assert(!"bad type");
        }

        for (int i = 0; i < count / 3; i++, base += size)
            qglDrawElements(GL_LINE_LOOP, 3, type, VBO_OFS(base));
    } else {
        for (int i = 0; i < count / 3; i++)
            qglDrawArrays(GL_LINE_LOOP, i * 3, 3);
    }

    GL_DepthRange(0, 1);
}

void GL_ClearState(void)
{
    qglClearColor(Vector4Unpack(gl_static.clearcolor));
    GL_ClearDepth(1);
    qglClearStencil(0);

    qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    GL_DepthRange(0, 1);
    qglDepthMask(GL_TRUE);
    qglDisable(GL_BLEND);
    qglFrontFace(GL_CW);
    qglCullFace(GL_BACK);
    qglEnable(GL_CULL_FACE);

    // unbind buffers
    if (qglBindBuffer) {
        qglBindBuffer(GL_ARRAY_BUFFER, 0);
        qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    }

    gl_backend->clear_state();

    /* HF36 (Codex round-9): force stencil mask open before clear. */
    if (gl_static.stencil_buffer_bit)
        qglStencilMask(0xFF);
    qglClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | gl_static.stencil_buffer_bit);

    memset(&gls, 0, sizeof(gls));
    GL_ShowErrors(__func__);
}

extern const glbackend_t backend_legacy;
extern const glbackend_t backend_shader;

void GL_InitState(void)
{
    gl_static.use_shaders = gl_shaders->integer > 0;

    if (gl_static.use_shaders) {
        if (!(gl_config.caps & QGL_CAP_SHADER)) {
            Com_WPrintf("GLSL rendering backend not available.\n");
            gl_static.use_shaders = false;
            Cvar_Set("gl_shaders", "0");
        }
    } else {
        if (!(gl_config.caps & QGL_CAP_LEGACY)) {
            Com_WPrintf("Legacy rendering backend not available.\n");
            gl_static.use_shaders = true;
            Cvar_Set("gl_shaders", "1");
        }
    }

    gl_shaders->modified = false;

    gl_backend = gl_static.use_shaders ? &backend_shader : &backend_legacy;
    gl_backend->init();

    Com_Printf("Using %s rendering backend.\n", gl_backend->name);
}

void GL_ShutdownState(void)
{
    if (gl_backend) {
        gl_backend->shutdown();
        gl_backend = NULL;
    }
}
