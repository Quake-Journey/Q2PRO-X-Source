/* avfx_contact_preset_data.inc -- Q2PRO-X 1.6 Player Contact Effects
 * descriptor registry.  THE single source of truth for every contact cvar:
 * its exact name, Factory default, type, range, menu group and preset
 * ownership.  The defaults command, the schema dump, the snapshot writer, the
 * Factory seeds, the menu-coverage guard and the cvar-info coverage guard all
 * read THIS table.  A second name list anywhere is a contract violation
 * (TZ 2026-08-25 section 4.4).
 *
 * Values are verbatim from TZ sections 8.1, 8.2, 8.3 and 8.4.
 *
 * Q2PX_CONTACT_CVAR(name, default, type, min, max, group, owned)
 *   type  : BOOL | INT | FLOAT
 *   group : GENERAL | BLOOD | DECALS | DEBRIS | REFLECTION | VAPOR | BUDGET
 *   owned : OWNED (preset-owned) | SESSION (never enters a preset)
 *
 * Q2PX_CONTACT_WEAPON(id, ENUM, enable, live, corpse, decal, vaporize, debris, debris_size)
 *   ENUM must be the exact upper-case form of id (guard-checked).
 *   expands to the seven per-weapon cvars
 *   cl_avfx_contact_weapon_<id>_{enable,live_blood,corpse_blood,decal,vaporize,debris,debris_size}
 *   Exactly one row per accepted weapon_sound_group_t combat group, plus the
 *   explicit `generic` fallback.
 */

/* ---- section 8.1: layer, blood and simulation ---- */
Q2PX_CONTACT_CVAR("cl_avfx_contact",                       "1",     BOOL,     0.00f,    1.00f, GENERAL, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_source_player",         "1",     BOOL,     0.00f,    1.00f, GENERAL, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_source_demos",          "0",     BOOL,     0.00f,    1.00f, GENERAL, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_source_monsters",       "0",     BOOL,     0.00f,    1.00f, GENERAL, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_source_multiplayer",    "0",     BOOL,     0.00f,    1.00f, GENERAL, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_quality",               "2",     INT,      0.00f,    3.00f, GENERAL, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_distance",              "2048",  INT,    256.00f, 8192.00f, GENERAL, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_lod",                   "1.00",  FLOAT,    0.25f,    2.00f, GENERAL, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood",                 "1",     BOOL,     0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model",           "1",     BOOL,     0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_spray",           "1",     BOOL,     0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_surface",         "1",     BOOL,     0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_corpse",          "1",     BOOL,     0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_water",           "1",     BOOL,     0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_r",               "0.46",  FLOAT,    0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_g",               "0.01",  FLOAT,    0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_b",               "0.01",  FLOAT,    0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_alpha",           "0.92",  FLOAT,    0.00f,    1.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_amount",          "1.00",  FLOAT,    0.00f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_size",            "1.00",  FLOAT,    0.25f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_velocity",        "1.00",  FLOAT,    0.25f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_gravity",         "1.00",  FLOAT,    0.00f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_drag",            "1.00",  FLOAT,    0.10f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_spread",          "1.00",  FLOAT,    0.10f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_viscosity",       "1.00",  FLOAT,    0.10f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_sustained",       "1.00",  FLOAT,    0.00f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_corpse_flow",     "1.00",  FLOAT,    0.00f,    3.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_lifetime",  "45",    INT,      0.00f,  600.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_surface_lifetime","90",    INT,      0.00f,  600.00f, BLOOD,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_corpse_lifetime", "120",   INT,      0.00f,  600.00f, BLOOD,   OWNED)

/* ---- section 8.2: decals and vaporization ---- */
Q2PX_CONTACT_CVAR("cl_avfx_contact_decals",                "1",     BOOL,     0.00f,    1.00f, DECALS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_decal_alpha",           "0.95",  FLOAT,    0.00f,    1.00f, DECALS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_decal_size",            "1.00",  FLOAT,    0.25f,    3.00f, DECALS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_decal_roughness",       "1.00",  FLOAT,    0.00f,    2.00f, DECALS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_decal_lifetime",        "120",   INT,      0.00f,  900.00f, DECALS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_debris",                "1",     BOOL,     0.00f,    1.00f, DEBRIS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_debris_amount",         "1.00",  FLOAT,    0.00f,    3.00f, DEBRIS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_debris_size",           "1.00",  FLOAT,    0.25f,    3.00f, DEBRIS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_debris_lifetime",       "1.20",  FLOAT,    0.10f,    5.00f, DEBRIS,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_debris_gravity",        "1.00",  FLOAT,    0.00f,    3.00f, DEBRIS,  OWNED)

/* Blood-pool reflection is contact-owned.  It borrows the renderer's shared
 * world/static SSR snapshot and local model-mirror machinery, but none of the
 * ordinary water/puddle cvars.  Both expensive parents default off. */
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_scene_reflection",          "0",    BOOL,  0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_scene_reflection_strength", "0.55", FLOAT, 0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_scene_reflection_quality",  "1",    INT,   0.00f, 3.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_reflection",          "0",    BOOL,  0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_reflection_strength", "0.65", FLOAT, 0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_reflection_quality",  "2",    INT,   0.00f, 4.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_reflection_weapons",  "0",    BOOL,  0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_reflection_armor",    "0",    BOOL,  0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_reflection_items",    "0",    BOOL,  0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_reflection_actors",   "0",    BOOL,  0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_model_reflection_projectiles","0",  BOOL,  0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_reflection_distort",        "0.00", FLOAT, 0.00f, 1.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_blood_reflection_distort_speed",  "1.00", FLOAT, 0.00f, 5.00f, REFLECTION, OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_vaporize",              "1",     BOOL,     0.00f,    1.00f, VAPOR,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_vapor_residue",         "1.00",  FLOAT,    0.00f,    3.00f, VAPOR,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_vapor_residue_lifetime","6",     INT,      0.00f,  600.00f, VAPOR,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_vapor_smoke",           "1.00",  FLOAT,    0.00f,    3.00f, VAPOR,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_vapor_smoke_lifetime",  "2",     INT,      0.00f,   60.00f, VAPOR,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_vapor_smoke_height",    "1.00",  FLOAT,    0.25f,    3.00f, VAPOR,   OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_vapor_heat_haze",       "1",     BOOL,     0.00f,    1.00f, VAPOR,   OWNED)

/* ---- section 8.3: hard user caps ---- */
Q2PX_CONTACT_CVAR("cl_avfx_contact_max_targets",           "32",    INT,      1.00f,   64.00f, BUDGET,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_max_droplets",          "768",   INT,      0.00f, 2048.00f, BUDGET,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_max_collision_probes",  "192",   INT,      0.00f,  512.00f, BUDGET,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_max_model_marks",       "96",    INT,      0.00f,  256.00f, BUDGET,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_max_surface_blood",     "384",   INT,      0.00f, 1024.00f, BUDGET,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_max_decals",            "512",   INT,      0.00f, 1536.00f, BUDGET,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_max_vapor",             "128",   INT,      0.00f,  512.00f, BUDGET,  OWNED)
Q2PX_CONTACT_CVAR("cl_avfx_contact_max_debris",            "512",   INT,      0.00f, 1024.00f, BUDGET,  OWNED)

/* ---- section 8.4: per-weapon coefficients ----
 * id                ENUM              enable live    corpse  decal   vapor debris debris-size */
Q2PX_CONTACT_WEAPON(generic,          GENERIC,          "1", "0.75", "0.85", "0.75", "0", "0.30", "0.70")
Q2PX_CONTACT_WEAPON(blaster,          BLASTER,          "1", "0.55", "0.65", "0.75", "0", "0.30", "0.65")
Q2PX_CONTACT_WEAPON(shotgun,          SHOTGUN,          "1", "1.15", "1.10", "1.20", "0", "0.20", "0.65")
Q2PX_CONTACT_WEAPON(supershotgun,     SUPERSHOTGUN,     "1", "1.45", "1.25", "1.45", "0", "0.28", "1.00")
Q2PX_CONTACT_WEAPON(machinegun,       MACHINEGUN,       "1", "1.05", "0.90", "1.00", "0", "0.30", "0.65")
Q2PX_CONTACT_WEAPON(chaingun,         CHAINGUN,         "1", "1.75", "1.00", "0.90", "0", "0.32", "1.00")
Q2PX_CONTACT_WEAPON(handgrenade,      HANDGRENADE,      "1", "0.85", "1.70", "1.50", "0", "1.55", "1.55")
Q2PX_CONTACT_WEAPON(grenadelauncher,  GRENADELAUNCHER,  "1", "0.85", "1.80", "1.60", "0", "1.65", "1.60")
Q2PX_CONTACT_WEAPON(rocketlauncher,   ROCKETLAUNCHER,   "1", "0.85", "1.90", "1.80", "0", "1.80", "1.70")
Q2PX_CONTACT_WEAPON(hyperblaster,     HYPERBLASTER,     "1", "0.45", "0.60", "0.65", "0", "0.45", "1.00")
Q2PX_CONTACT_WEAPON(railgun,          RAILGUN,          "1", "0.90", "1.10", "1.60", "0", "1.90", "1.75")
Q2PX_CONTACT_WEAPON(bfg,              BFG,              "1", "0.00", "0.00", "2.00", "1", "2.50", "2.10")
