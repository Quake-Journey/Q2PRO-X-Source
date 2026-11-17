/* Existing BSP material response, no new pass/texture/cvar. Quake II's
 * lightmap contains irradiance, not a directional light field. Reconstruct a
 * bounded local tangent gradient; do not misrepresent it as shadowed PBR. */
static void write_surface_detail_helpers(sizebuf_t *buf)
{
    GLSL(
        vec3 q2px_surface_light_gradient = vec3(0.0);

        vec3 q2px_surface_irradiance_gradient(vec3 dx, vec3 dy, vec2 dl) {
            vec3 n = cross(dx, dy);
            float area2 = dot(n, n);
            if (area2 < 1.0e-12) return vec3(0.0);
            return (cross(dy, n) * dl.x + cross(n, dx) * dl.y) / area2;
        }

        vec3 q2px_surface_light_direction(vec3 normal, float span) {
            vec3 g = q2px_surface_light_gradient;
            g -= normal * dot(normal, g);
            g *= max(span, 1.0);
            /* Atlas borders, saturated lamps and grazing derivatives may be
             * arbitrarily steep. Bounded angular response cannot amplify those
             * discontinuities into white/blue flecks or invert a normal. */
            g /= max(1.0, length(g));
            return normalize(normal + g);
        }

        float q2px_surface_rough_response(vec3 N, vec3 L, vec3 V,
                                           float roughness, float relief) {
            vec3 h = L + V;
            float h2 = dot(h, h);
            if (h2 < 0.0001) return 0.0;
            float rough = clamp(roughness, 0.45, 1.0);
            float exponent = mix(6.0, 48.0, (1.0 - rough) * (1.0 - rough));
            /* Broad, bounded dielectric lobe. Applied to albedo before its
             * normal lightmap multiplication: black irradiance stays black,
             * no invented emission or duplicate light contribution. */
            return pow(max(dot(N, h * inversesqrt(h2)), 0.0), exponent)
                * (1.0 - rough) * clamp(relief, 0.0, 1.0) * 0.12;
        }
    )
}

static void write_surface_detail_inputs(sizebuf_t *buf, glStateBits_t bits)
{
    if (!(bits & GLS_LIGHTMAP_ENABLE))
        return;
    /* Before face/mask branches or discard, so derivatives have uniform flow.
     * Reuse the same fetch in the downstream ordinary lightmap compositor. */
    GLSL(vec4 q2px_surface_lightmap = texture(u_lightmap, v_lmtc);)
    GLSL(float q2px_surface_irradiance = log2(max(
        dot(q2px_surface_lightmap.rgb, vec3(0.2126, 0.7152, 0.0722)), 0.02));)
    GLSL(q2px_surface_light_gradient = q2px_surface_irradiance_gradient(
        dFdx(v_world_pos), dFdy(v_world_pos),
        vec2(dFdx(q2px_surface_irradiance), dFdy(q2px_surface_irradiance)));)
}
