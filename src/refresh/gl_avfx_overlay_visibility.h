/* Render-only rejection. The client still spawns, ages and fills every decal.
 * A rejected draw has no vertices inside one of this view's side planes. */
static bool GL_AvfxOverlayVisible_(const r_avfx_overlay_t *ov, float lift)
{
    /* These emitters can move vertices outside the flat footprint. Keep them
     * until their complete displacement envelopes are available here. */
    if (ov->flags & (R_AVFX_OVERLAY_SNOW_VOLUME |
                     R_AVFX_OVERLAY_SNOW_MATERIAL_STAMP |
                     R_AVFX_OVERLAY_WATER_CONFORM | R_AVFX_OVERLAY_WAKE_CREST))
        return true;
    if (R_AvfxOverlaySolidConformActive(ov))
        return true;

    float ru = max(fabsf(ov->extent_u_pos), fabsf(ov->extent_u_neg));
    float rv = max(fabsf(ov->extent_v_pos), fabsf(ov->extent_v_neg));
    if (ov->flags & R_AVFX_OVERLAY_FAN8) {
        for (int i = 0; i < R_AVFX_FAN_N; i++) {
            ru = max(ru, fabsf(ov->fan_extents[i]));
            rv = max(rv, fabsf(ov->fan_extents[i]));
        }
    }
    if (ov->flags & R_AVFX_OVERLAY_RING_STROKE) {
        ru = rv = fabsf(ov->extent_u_pos);
        lift = 0; /* the ring emitter does not apply the decal normal lift */
    }
    vec3_t center;
    VectorMA(ov->origin, lift, ov->normal, center);
    if (!isfinite(ru) || !isfinite(rv))
        return true;
    for (int i = 0; i < 4; i++) {
        const cplane_t *p = &glr.frustumPlanes[i];
        /* Support of an oriented box, also enclosing the fan/ring. Do not use
         * GL_CullSphere: its entity scale is unrelated to world-space decals.
         * One world unit of guard exceeds float/raster edge error here. */
        float radius = fabsf(DotProduct(p->normal, ov->axis_u)) * ru
                     + fabsf(DotProduct(p->normal, ov->axis_v)) * rv + 1.0f;
        float distance = DotProduct(p->normal, center) - p->dist;
        if (!isfinite(distance) || !isfinite(radius))
            return true;
        if (distance < -radius)
            return false;
    }
    return true;
}
