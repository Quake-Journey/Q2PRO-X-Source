/*
 * World appearance ("Упрощение архитектуры"): architecture-only material
 * styling applied inside the BSP surface draws, before later AVFX layers.
 *
 * Owner of the gl_world_style_* settings (validation, global persistence),
 * the effective state, per-face eligibility, the WorldStyle uniform block and
 * the shared GLSL helpers.  It owns no model tinting, AVFX configuration,
 * menu navigation or networking.  While the feature is off or its strength is
 * zero GLS_WORLD_STYLE is never set, so every draw keeps its original program.
 */
#ifndef REFRESH_WORLD_STYLE_H
#define REFRESH_WORLD_STYLE_H

#define WORLD_STYLE_VEC4S   7   /* vec4 u_world_style[7] in the WorldStyle block */

void R_WorldStyle_Register(void);
void R_WorldStyle_Unregister(void);

/* GL objects: the private uniform buffer at binding UBO_WORLD_STYLE. */
void R_WorldStyle_InitGL(void);
void R_WorldStyle_ShutdownGL(void);

/* Once per 3D setup: roll the diagnostic counters and upload changed values. */
void R_WorldStyle_SetupFrame(void);

/* Effective style for the current session, renderer and user settings. */
bool R_WorldStyle_Active(void);
bool R_WorldStyle_NeedDepth(void);
void R_WorldStyle_Composite(GLuint program);

/* Affirmative architecture test: a face owned by the BSP (world/brush face
 * array or the geometry-rounding faces), not sky/liquid, with no AVFX overlay,
 * mirror, mesh or post-process bit in its draw state.  Pure; no active check. */
bool R_WorldStyle_FaceEligible(const mface_t *surf, glStateBits_t state);

/* GL_DrawFace: GLS_WORLD_STYLE for this face draw, or 0. */
glStateBits_t R_WorldStyle_FaceBits(const mface_t *surf, glStateBits_t state);

/* Observed-work counters (session only, printed by gl_world_style_status). */
void R_WorldStyle_NoteBatch(glStateBits_t state, unsigned indices);
void R_WorldStyle_NoteState(glStateBits_t bits);

/* GLSL source of the fragment helpers (block declaration + functions). */
const char *R_WorldStyle_GlslHelpers(void);

/* shader.c: write the generated VS/FS of `key` with and without the bit
 * (gl_world_style_dump_glsl evidence; nothing is compiled). */
bool GL_DumpWorldStylePair(glStateBits_t key, char *outmsg, size_t outcap);

#endif /* REFRESH_WORLD_STYLE_H */
