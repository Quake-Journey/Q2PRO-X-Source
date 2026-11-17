/* Independent Surface Objects policy, PO 2026-09-10. Separate RNG stream;
 * material/wildlife choices cannot change object participation or appearance.
 * Bounded density and population selection limit new procedural workloads. */
static bool apg_apply_surface_objects_(const apg_request_t *req, apg_accum_t *acc)
{
    static const char *masters[] = {"cl_avfx_surface_grass","cl_avfx_surface_ivy","cl_avfx_surface_ferns","cl_avfx_surface_rubble","cl_avfx_surface_soil","cl_avfx_surface_leaves"};
    static const char *qualities[] = {"cl_avfx_surface_grass_quality","cl_avfx_surface_ivy_quality","cl_avfx_surface_ferns_quality","cl_avfx_surface_rubble_quality","cl_avfx_surface_soil_quality","cl_avfx_surface_leaves_quality"};
    static const struct { int kind; const char *name; const char *values[4]; } domains[] = {
        { 0, "cl_avfx_surface_grass_density", { "0.15", "0.25", "0.4", "0.6" } },
        { 0, "cl_avfx_surface_grass_height", { "12", "18", "24", "32" } },
        { 0, "cl_avfx_surface_grass_height_variation", { "0.4", "0.6", "0.8", "1" } },
        { 0, "cl_avfx_surface_grass_color_variation", { "0.4", "0.6", "0.8", "1" } },
        { 1, "cl_avfx_surface_ivy_density", { "0.15", "0.25", "0.4", "0.6" } },
        { 1, "cl_avfx_surface_ivy_size", { "16", "24", "36", "48" } },
        { 1, "cl_avfx_surface_ivy_seed", { "71", "397", "1091", "7919" } },
        { 1, "cl_avfx_surface_ivy_diversity", { "0.7", "0.8", "0.9", "1" } },
        { 1, "cl_avfx_surface_ivy_roughness", { "0.65", "0.75", "0.85", "0.95" } },
        { 1, "cl_avfx_surface_ivy_clumping", { "0.2", "0.4", "0.65", "0.85" } },
        { 1, "cl_avfx_surface_ivy_wind", { "0.1", "0.2", "0.3", "0.4" } },
        { 1, "cl_avfx_surface_ivy_top_bias", { "0", "0.35", "0.7", "1" } },
        { 1, "cl_avfx_surface_ivy_color_r", { "0.08", "0.12", "0.17", "0.2" } },
        { 1, "cl_avfx_surface_ivy_color_g", { "0.18", "0.24", "0.3", "0.36" } },
        { 1, "cl_avfx_surface_ivy_color_b", { "0.025", "0.04", "0.06", "0.08" } },
        { 2, "cl_avfx_surface_ferns_density", { "0.15", "0.25", "0.4", "0.6" } },
        { 2, "cl_avfx_surface_ferns_size", { "16", "24", "32", "40" } },
        { 2, "cl_avfx_surface_ferns_seed", { "71", "397", "1091", "7919" } },
        { 2, "cl_avfx_surface_ferns_diversity", { "0.7", "0.8", "0.9", "1" } },
        { 2, "cl_avfx_surface_ferns_roughness", { "0.65", "0.75", "0.85", "0.95" } },
        { 2, "cl_avfx_surface_ferns_wind", { "0.1", "0.2", "0.3", "0.4" } },
        { 2, "cl_avfx_surface_ferns_color_r", { "0.08", "0.12", "0.17", "0.2" } },
        { 2, "cl_avfx_surface_ferns_color_g", { "0.18", "0.24", "0.3", "0.36" } },
        { 2, "cl_avfx_surface_ferns_color_b", { "0.025", "0.04", "0.06", "0.08" } },
        { 3, "cl_avfx_surface_rubble_density", { "0.15", "0.25", "0.4", "0.6" } },
        { 3, "cl_avfx_surface_rubble_size", { "8", "16", "24", "48" } },
        { 3, "cl_avfx_surface_rubble_seed", { "71", "397", "1091", "7919" } },
        { 3, "cl_avfx_surface_rubble_diversity", { "0.7", "0.8", "0.9", "1" } },
        { 3, "cl_avfx_surface_rubble_roughness", { "0.65", "0.75", "0.85", "0.95" } },
        { 3, "cl_avfx_surface_rubble_clumping", { "0.2", "0.4", "0.65", "0.85" } },
        { 3, "cl_avfx_surface_rubble_size_spread", { "0.25", "0.5", "0.75", "1" } },
        { 3, "cl_avfx_surface_rubble_color_r", { "0.22", "0.3", "0.38", "0.46" } },
        { 3, "cl_avfx_surface_rubble_color_g", { "0.21", "0.28", "0.35", "0.42" } },
        { 3, "cl_avfx_surface_rubble_color_b", { "0.18", "0.25", "0.32", "0.39" } },
        { 4, "cl_avfx_surface_soil_density", { "0.15", "0.25", "0.4", "0.6" } },
        { 4, "cl_avfx_surface_soil_size", { "12", "18", "24", "32" } },
        { 4, "cl_avfx_surface_soil_seed", { "71", "397", "1091", "7919" } },
        { 4, "cl_avfx_surface_soil_diversity", { "0.7", "0.8", "0.9", "1" } },
        { 4, "cl_avfx_surface_soil_roughness", { "0.65", "0.75", "0.85", "0.95" } },
        { 4, "cl_avfx_surface_soil_clumping", { "0.2", "0.4", "0.65", "0.85" } },
        { 4, "cl_avfx_surface_soil_size_spread", { "0.25", "0.5", "0.75", "1" } },
        { 4, "cl_avfx_surface_soil_color_r", { "0.16", "0.2", "0.25", "0.3" } },
        { 4, "cl_avfx_surface_soil_color_g", { "0.075", "0.1", "0.13", "0.16" } },
        { 4, "cl_avfx_surface_soil_color_b", { "0.03", "0.045", "0.06", "0.075" } },
        { 5, "cl_avfx_surface_leaves_density", { "0.15", "0.25", "0.4", "0.6" } },
        { 5, "cl_avfx_surface_leaves_size", { "4", "6", "8", "10" } },
        { 5, "cl_avfx_surface_leaves_seed", { "71", "397", "1091", "7919" } },
        { 5, "cl_avfx_surface_leaves_diversity", { "0.7", "0.8", "0.9", "1" } },
        { 5, "cl_avfx_surface_leaves_roughness", { "0.65", "0.75", "0.85", "0.95" } },
        { 5, "cl_avfx_surface_leaves_clumping", { "0.2", "0.4", "0.65", "0.85" } },
        { 5, "cl_avfx_surface_leaves_size_spread", { "0.25", "0.5", "0.75", "1" } },
        { 5, "cl_avfx_surface_leaves_wind", { "0.1", "0.2", "0.3", "0.4" } },
        { 5, "cl_avfx_surface_leaves_color_r", { "0.23", "0.32", "0.4", "0.5" } },
        { 5, "cl_avfx_surface_leaves_color_g", { "0.11", "0.15", "0.2", "0.26" } },
        { 5, "cl_avfx_surface_leaves_color_b", { "0.025", "0.04", "0.06", "0.09" } },
        { 3, "cl_avfx_surface_rubble_color_variation", { "0.25", "0.4", "0.6", "0.8" } },
        { 4, "cl_avfx_surface_soil_color_variation", { "0.25", "0.4", "0.6", "0.8" } },
        { 5, "cl_avfx_surface_leaves_color_variation", { "0.25", "0.4", "0.6", "0.8" } },
        { 5, "cl_avfx_surface_leaves_falling", { "0", "0", "1", "1" } },
        { 5, "cl_avfx_surface_leaves_fall_amount", { "5", "10", "15", "20" } },
        { 5, "cl_avfx_surface_leaves_fall_speed", { "12", "24", "40", "56" } },
        { 5, "cl_avfx_surface_leaves_outdoor_only", { "0", "1", "0", "1" } },
    };
    if (req->objects_sel == APG_OBJECTS_LEGACY) return true;
    apg_pcg_t rng; apg_pcg_seed(&rng, req->seed ^ 0x4F424A4543545333ULL);
    unsigned mask=0;
    if (req->tier >= APG_TIER_BALANCED) {
        if (req->objects_sel == APG_OBJECTS_ALL) mask=63;
        else if (req->objects_sel >= APG_OBJECTS_GRASS)
            mask=1u << (req->objects_sel-APG_OBJECTS_GRASS);
        else if (req->objects_sel == APG_OBJECTS_RANDOM) {
            int count=1+apg_pcg_below(&rng, req->tier==APG_TIER_BALANCED ? 2 : 3);
            while(count--) mask |= 1u << apg_pcg_below(&rng,6);
        }
    }
    if (!apg_accum_put(acc,"cl_avfx_surface_objects",mask?"1":"0"))return false;
    for(int k=0;k<6;k++) {
        if(!apg_accum_put(acc,masters[k],(mask&(1u<<k))?"1":"0"))return false;
        if(mask&(1u<<k)) {
            const char *q=req->tier==APG_TIER_EXTRA?"3":req->tier>=APG_TIER_QUALITY?"2":"1";
            if(!apg_accum_put(acc,qualities[k],q))return false;
        }
    }
    for(unsigned i=0;i<sizeof(domains)/sizeof(domains[0]);i++) {
        if(!(mask&(1u<<domains[i].kind)))continue;
        if(!apg_accum_put(acc,domains[i].name,domains[i].values[apg_pcg_below(&rng,4)]))return false;
    }
    /* Independent responsive lighting: same source controls as grass.
     * Separate stream preserves existing object identity and density. */
    apg_pcg_t light_rng;apg_pcg_seed(&light_rng,req->seed ^ 0x4C494748544F424AULL);
    static const struct { int kind; const char *name; const char *values[4]; } lighting[] = {
        { 1, "cl_avfx_surface_ivy_lighting", { "1", "1", "1", "1" } },
        { 1, "cl_avfx_surface_ivy_static_light", { "0.8", "1", "1.2", "1.5" } },
        { 1, "cl_avfx_surface_ivy_light_min_brightness", { "0.01", "0.02", "0.03", "0.04" } },
        { 1, "cl_avfx_surface_ivy_light_local_lift", { "0.8", "1", "1.2", "1.4" } },
        { 1, "cl_avfx_surface_ivy_light_celestial", { "1", "1", "1", "1" } },
        { 1, "cl_avfx_surface_ivy_light_celestial_strength", { "0.8", "1", "1.2", "1.6" } },
        { 1, "cl_avfx_surface_ivy_light_celestial_min_brightness", { "0.02", "0.04", "0.06", "0.08" } },
        { 1, "cl_avfx_surface_ivy_light_celestial_night_tint", { "0.35", "0.35", "0.35", "0.35" } },
        { 1, "cl_avfx_surface_ivy_light_flashlight", { "1", "1", "1", "1" } },
        { 1, "cl_avfx_surface_ivy_light_flashlight_strength", { "1.00", "1.00", "1.00", "1.00" } },
        { 1, "cl_avfx_surface_ivy_light_lightning", { "1", "1", "1", "1" } },
        { 1, "cl_avfx_surface_ivy_light_lightning_strength", { "0.8", "1", "1.2", "1.5" } },
        { 1, "cl_avfx_surface_ivy_light_dynamic", { "1", "1", "1", "1" } },
        { 1, "cl_avfx_surface_ivy_dynamic_light", { "0.8", "1", "1.2", "1.5" } },
        { 1, "cl_avfx_surface_ivy_light_dynamic_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 1, "cl_avfx_surface_ivy_light_emissive", { "1", "1", "1", "1" } },
        { 1, "cl_avfx_surface_ivy_light_emissive_strength", { "0.8", "1", "1.2", "1.5" } },
        { 1, "cl_avfx_surface_ivy_light_emissive_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 2, "cl_avfx_surface_ferns_lighting", { "1", "1", "1", "1" } },
        { 2, "cl_avfx_surface_ferns_static_light", { "0.8", "1", "1.2", "1.5" } },
        { 2, "cl_avfx_surface_ferns_light_min_brightness", { "0.01", "0.02", "0.03", "0.04" } },
        { 2, "cl_avfx_surface_ferns_light_local_lift", { "0.8", "1", "1.2", "1.4" } },
        { 2, "cl_avfx_surface_ferns_light_celestial", { "1", "1", "1", "1" } },
        { 2, "cl_avfx_surface_ferns_light_celestial_strength", { "0.8", "1", "1.2", "1.6" } },
        { 2, "cl_avfx_surface_ferns_light_celestial_min_brightness", { "0.02", "0.04", "0.06", "0.08" } },
        { 2, "cl_avfx_surface_ferns_light_celestial_night_tint", { "0.35", "0.35", "0.35", "0.35" } },
        { 2, "cl_avfx_surface_ferns_light_flashlight", { "1", "1", "1", "1" } },
        { 2, "cl_avfx_surface_ferns_light_flashlight_strength", { "1.00", "1.00", "1.00", "1.00" } },
        { 2, "cl_avfx_surface_ferns_light_lightning", { "1", "1", "1", "1" } },
        { 2, "cl_avfx_surface_ferns_light_lightning_strength", { "0.8", "1", "1.2", "1.5" } },
        { 2, "cl_avfx_surface_ferns_light_dynamic", { "1", "1", "1", "1" } },
        { 2, "cl_avfx_surface_ferns_dynamic_light", { "0.8", "1", "1.2", "1.5" } },
        { 2, "cl_avfx_surface_ferns_light_dynamic_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 2, "cl_avfx_surface_ferns_light_emissive", { "1", "1", "1", "1" } },
        { 2, "cl_avfx_surface_ferns_light_emissive_strength", { "0.8", "1", "1.2", "1.5" } },
        { 2, "cl_avfx_surface_ferns_light_emissive_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 3, "cl_avfx_surface_rubble_lighting", { "1", "1", "1", "1" } },
        { 3, "cl_avfx_surface_rubble_static_light", { "0.8", "1", "1.2", "1.5" } },
        { 3, "cl_avfx_surface_rubble_light_min_brightness", { "0.01", "0.02", "0.03", "0.04" } },
        { 3, "cl_avfx_surface_rubble_light_local_lift", { "0.8", "1", "1.2", "1.4" } },
        { 3, "cl_avfx_surface_rubble_light_celestial", { "1", "1", "1", "1" } },
        { 3, "cl_avfx_surface_rubble_light_celestial_strength", { "0.8", "1", "1.2", "1.6" } },
        { 3, "cl_avfx_surface_rubble_light_celestial_min_brightness", { "0.02", "0.04", "0.06", "0.08" } },
        { 3, "cl_avfx_surface_rubble_light_celestial_night_tint", { "0.35", "0.35", "0.35", "0.35" } },
        { 3, "cl_avfx_surface_rubble_light_flashlight", { "1", "1", "1", "1" } },
        { 3, "cl_avfx_surface_rubble_light_flashlight_strength", { "1.00", "1.00", "1.00", "1.00" } },
        { 3, "cl_avfx_surface_rubble_light_lightning", { "1", "1", "1", "1" } },
        { 3, "cl_avfx_surface_rubble_light_lightning_strength", { "0.8", "1", "1.2", "1.5" } },
        { 3, "cl_avfx_surface_rubble_light_dynamic", { "1", "1", "1", "1" } },
        { 3, "cl_avfx_surface_rubble_dynamic_light", { "0.8", "1", "1.2", "1.5" } },
        { 3, "cl_avfx_surface_rubble_light_dynamic_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 3, "cl_avfx_surface_rubble_light_emissive", { "1", "1", "1", "1" } },
        { 3, "cl_avfx_surface_rubble_light_emissive_strength", { "0.8", "1", "1.2", "1.5" } },
        { 3, "cl_avfx_surface_rubble_light_emissive_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 4, "cl_avfx_surface_soil_lighting", { "1", "1", "1", "1" } },
        { 4, "cl_avfx_surface_soil_static_light", { "0.8", "1", "1.2", "1.5" } },
        { 4, "cl_avfx_surface_soil_light_min_brightness", { "0.01", "0.02", "0.03", "0.04" } },
        { 4, "cl_avfx_surface_soil_light_local_lift", { "0.8", "1", "1.2", "1.4" } },
        { 4, "cl_avfx_surface_soil_light_celestial", { "1", "1", "1", "1" } },
        { 4, "cl_avfx_surface_soil_light_celestial_strength", { "0.8", "1", "1.2", "1.6" } },
        { 4, "cl_avfx_surface_soil_light_celestial_min_brightness", { "0.02", "0.04", "0.06", "0.08" } },
        { 4, "cl_avfx_surface_soil_light_celestial_night_tint", { "0.35", "0.35", "0.35", "0.35" } },
        { 4, "cl_avfx_surface_soil_light_flashlight", { "1", "1", "1", "1" } },
        { 4, "cl_avfx_surface_soil_light_flashlight_strength", { "1.00", "1.00", "1.00", "1.00" } },
        { 4, "cl_avfx_surface_soil_light_lightning", { "1", "1", "1", "1" } },
        { 4, "cl_avfx_surface_soil_light_lightning_strength", { "0.8", "1", "1.2", "1.5" } },
        { 4, "cl_avfx_surface_soil_light_dynamic", { "1", "1", "1", "1" } },
        { 4, "cl_avfx_surface_soil_dynamic_light", { "0.8", "1", "1.2", "1.5" } },
        { 4, "cl_avfx_surface_soil_light_dynamic_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 4, "cl_avfx_surface_soil_light_emissive", { "1", "1", "1", "1" } },
        { 4, "cl_avfx_surface_soil_light_emissive_strength", { "0.8", "1", "1.2", "1.5" } },
        { 4, "cl_avfx_surface_soil_light_emissive_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 5, "cl_avfx_surface_leaves_lighting", { "1", "1", "1", "1" } },
        { 5, "cl_avfx_surface_leaves_static_light", { "0.8", "1", "1.2", "1.5" } },
        { 5, "cl_avfx_surface_leaves_light_min_brightness", { "0.01", "0.02", "0.03", "0.04" } },
        { 5, "cl_avfx_surface_leaves_light_local_lift", { "0.8", "1", "1.2", "1.4" } },
        { 5, "cl_avfx_surface_leaves_light_celestial", { "1", "1", "1", "1" } },
        { 5, "cl_avfx_surface_leaves_light_celestial_strength", { "0.8", "1", "1.2", "1.6" } },
        { 5, "cl_avfx_surface_leaves_light_celestial_min_brightness", { "0.02", "0.04", "0.06", "0.08" } },
        { 5, "cl_avfx_surface_leaves_light_celestial_night_tint", { "0.35", "0.35", "0.35", "0.35" } },
        { 5, "cl_avfx_surface_leaves_light_flashlight", { "1", "1", "1", "1" } },
        { 5, "cl_avfx_surface_leaves_light_flashlight_strength", { "1.00", "1.00", "1.00", "1.00" } },
        { 5, "cl_avfx_surface_leaves_light_lightning", { "1", "1", "1", "1" } },
        { 5, "cl_avfx_surface_leaves_light_lightning_strength", { "0.8", "1", "1.2", "1.5" } },
        { 5, "cl_avfx_surface_leaves_light_dynamic", { "1", "1", "1", "1" } },
        { 5, "cl_avfx_surface_leaves_dynamic_light", { "0.8", "1", "1.2", "1.5" } },
        { 5, "cl_avfx_surface_leaves_light_dynamic_color", { "1.00", "1.00", "1.00", "1.00" } },
        { 5, "cl_avfx_surface_leaves_light_emissive", { "1", "1", "1", "1" } },
        { 5, "cl_avfx_surface_leaves_light_emissive_strength", { "0.8", "1", "1.2", "1.5" } },
        { 5, "cl_avfx_surface_leaves_light_emissive_color", { "1.00", "1.00", "1.00", "1.00" } },
    };
    for(unsigned i=0;i<sizeof(lighting)/sizeof(lighting[0]);i++) {
        if(!(mask&(1u<<lighting[i].kind)))continue;
        if(!apg_accum_put(acc,lighting[i].name,lighting[i].values[apg_pcg_below(&light_rng,4)]))return false;
    }
    return true;
}
