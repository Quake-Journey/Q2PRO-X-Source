/* Per-source bloom policy. Zero skips emission work, not scene visibility. */
#include "gl.h"
#include "../client/avfx.h"
#include <math.h>

static cvar_t *bloom_categories[BLOOM_CATEGORY_COUNT];
static float surface_common_gain = 1.0f;

static void bloom_percent_changed(cvar_t *v)
{
    Cvar_ClampValue(v, 0, 100);
}

void R_BloomCategoriesInit(void)
{
#define BLOOM_CATEGORY(id, name, en, ru) \
    bloom_categories[BLOOM_##id] = Cvar_Get("gl_bloom_" #name "_percent", "100", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL); \
    bloom_categories[BLOOM_##id]->changed = bloom_percent_changed;
#include "refresh/bloom_categories.inc"
#undef BLOOM_CATEGORY
}

float R_BloomCategoryGain(bloom_category_t category)
{
    if ((unsigned)category >= BLOOM_CATEGORY_COUNT)
        category = BLOOM_MODELS;
    const cvar_t *v = bloom_categories[category];
    if (!v) return 1.0f;
    return isfinite(v->value) ? Q_clipf(v->value, 0.0f, 100.0f) * 0.01f : 0.0f;
}

bool R_BloomCategoriesAny(void)
{
    for (int i = 0; i < BLOOM_CATEGORY_COUNT; i++)
        if (R_BloomCategoryGain(i) > 0.0f) return true;
    return false;
}

void R_BloomSetup3D(void)
{
    Vector4Set(gls.u_block.bloom_source, 1.0f, R_BloomCategoryGain(BLOOM_SUN),
               R_BloomCategoryGain(BLOOM_STARS), R_BloomCategoryGain(BLOOM_BLACKHOLE));
    surface_common_gain = R_BloomCategoryGain(BLOOM_LAVA);
    for (int i = BLOOM_WATER; i <= BLOOM_WORLD; i++) {
        if (R_BloomCategoryGain(i) != surface_common_gain) {
            surface_common_gain = -1.0f;
            break;
        }
    }
}

float R_BloomSurfaceGain(const mface_t *face, bool to_lava)
{
    /* Default/all-equal settings do not classify textures or split batches. */
    return surface_common_gain >= 0.0f ? surface_common_gain
        : R_BloomCategoryGain(R_BloomSurfaceCategory(face, to_lava));
}

float R_BloomSource(float gain)
{
    float old = gls.u_block.bloom_source[0];
    if (old != gain) {
        gls.u_block.bloom_source[0] = gain;
        gls.u_block_dirty = true;
    }
    return old;
}

float R_BloomEntityGain(const entity_t *ent)
{
    bloom_category_t category = ent->bloom_category;
    if (ent->flags & RF_AVFX_FORCE_BLOOM) category = BLOOM_LIGHTNING;
    else if ((ent->flags & RF_SHELL_MASK) &&
             !(ent->flags & (RF_VIS_SHELL | RF_VIS_TINT | RF_VIS_PART_TINT)))
        category = BLOOM_POWERUP_SHELL;
    else if (ent->flags & RF_WEAPONMODEL) category = BLOOM_PLAYER_WEAPON;
    else if (ent->flags & RF_Q2PX_PROJECTILE) category = BLOOM_WEAPON_FX;
    return R_BloomCategoryGain(category);
}

bloom_category_t R_BloomSurfaceCategory(const mface_t *face, bool to_lava)
{
    if (face->drawflags & SURF_WARP) {
        if (to_lava) return BLOOM_LAVA;
        if (R_Q2ProX_IsLavaSurface(face))
            return CL_Q2ProX_LavaShouldRenderAsWater() ? BLOOM_WATER : BLOOM_LAVA;
        const char *n = face->texinfo->name;
        char lower[MAX_QPATH];
        Q_strlcpy(lower, n, sizeof(lower));
        Q_strlwr(lower);
        if (strstr(lower, "slime") || strstr(lower, "acid") ||
            strstr(lower, "toxic") || strstr(lower, "nukage")) return BLOOM_SLIME;
        if (R_Q2ProX_IsWaterSurface(face)) return BLOOM_WATER;
    }
    return (face->texinfo->c.flags & SURF_LIGHT) || face->texinfo->image->texnum2
        ? BLOOM_WORLD_EMISSIVE : BLOOM_WORLD;
}
