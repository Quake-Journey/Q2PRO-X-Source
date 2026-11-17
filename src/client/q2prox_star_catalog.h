/*
 * Q2PRO-X 1.4 — AVFX Celestial Stars Catalog (P1j-B3.1)
 *
 * Hand-curated subset of the brightest named stars (apparent magnitude
 * < ~2.5) plus constellation anchors for the recognisable groups
 * Codex's TZ called out (Orion, Big Dipper, Cassiopeia, Cygnus, Lyra,
 * Aquila, Taurus, Scorpius, Sagittarius region, Pegasus / Andromeda).
 *
 * Data: name, right ascension in hours (0..24), declination in degrees
 * (-90..+90), apparent magnitude, spectral colour (B-V derived
 * approximate RGB).  The runtime cache converts RA/Dec to a unit
 * direction vector via the standard equatorial→cartesian formula
 * (RA hours → radians via × 15° × π/180; Dec degrees → radians × π/180)
 * once at first use.
 *
 * Sources / cross-references:
 *   - Yale Bright Star Catalog (BSC5) public domain
 *   - https://tdc-www.harvard.edu/catalogs/bsc5.html
 *   - HYG database (https://www.astronexus.com/projects/hyg)
 *
 * The unit-direction vector is reconstructed at boot from RA/Dec via
 * (cos(dec)*cos(ra), cos(dec)*sin(ra), sin(dec)).  At render time the
 * direction is treated as a fixed sky direction (no precession / proper
 * motion / latitude rotation — the TZ explicitly defers those to a
 * future planetarium pass).
 *
 * Names are kept for diagnostics/debug only.  At runtime the rendering
 * code reads direction + magnitude + colour, slot 0..N-1.
 */

#ifndef Q2PROX_STAR_CATALOG_H
#define Q2PROX_STAR_CATALOG_H

typedef struct {
    const char *name;
    float       ra_h;           /* right ascension hours (0..24) */
    float       dec_deg;        /* declination degrees (-90..+90) */
    float       magnitude;      /* apparent magnitude (lower = brighter) */
    float       color_r;        /* spectral RGB approximation */
    float       color_g;
    float       color_b;
} q2prox_star_t;

/*
 * Curated set of bright named stars + constellation anchors.
 * Colour approximation by spectral class:
 *   O/B (hot blue-white): (0.78, 0.85, 1.00)
 *   A (white):            (0.95, 0.96, 1.00)
 *   F (yellow-white):     (1.00, 0.98, 0.92)
 *   G (yellow, sun-like): (1.00, 0.94, 0.80)
 *   K (orange):           (1.00, 0.82, 0.62)
 *   M (red giant):        (1.00, 0.68, 0.48)
 */
static const q2prox_star_t q2prox_star_catalog[] = {
    /* --- Top-magnitude named stars (visible from mid-northern latitudes) --- */
    { "Sirius",       6.752f,  -16.716f, -1.46f, 0.95f, 0.96f, 1.00f }, /* Canis Major, brightest */
    { "Canopus",      6.399f,  -52.696f, -0.72f, 1.00f, 0.98f, 0.92f }, /* Carina */
    { "Arcturus",    14.261f,  +19.182f, -0.05f, 1.00f, 0.82f, 0.62f }, /* Bootes, K-orange */
    { "Vega",        18.616f,  +38.784f,  0.03f, 0.95f, 0.96f, 1.00f }, /* Lyra anchor */
    { "Capella",      5.278f,  +45.998f,  0.08f, 1.00f, 0.94f, 0.80f }, /* Auriga */
    { "Rigel",        5.242f,   -8.202f,  0.18f, 0.78f, 0.85f, 1.00f }, /* Orion blue-white */
    { "Procyon",      7.655f,   +5.225f,  0.40f, 1.00f, 0.98f, 0.92f }, /* Canis Minor */
    { "Betelgeuse",   5.919f,   +7.407f,  0.45f, 1.00f, 0.68f, 0.48f }, /* Orion red giant */
    { "Achernar",     1.629f,  -57.237f,  0.45f, 0.78f, 0.85f, 1.00f }, /* Eridanus */
    { "Hadar",       14.064f,  -60.373f,  0.61f, 0.78f, 0.85f, 1.00f }, /* Centaurus */
    { "Altair",      19.846f,   +8.868f,  0.76f, 0.95f, 0.96f, 1.00f }, /* Aquila anchor */
    { "Aldebaran",    4.599f,  +16.509f,  0.87f, 1.00f, 0.68f, 0.48f }, /* Taurus red giant */
    { "Spica",       13.420f,  -11.161f,  0.98f, 0.78f, 0.85f, 1.00f }, /* Virgo */
    { "Antares",     16.490f,  -26.432f,  1.06f, 1.00f, 0.68f, 0.48f }, /* Scorpius red supergiant */
    { "Pollux",       7.755f,  +28.026f,  1.16f, 1.00f, 0.82f, 0.62f }, /* Gemini K-orange */
    { "Fomalhaut",   22.961f,  -29.622f,  1.16f, 0.95f, 0.96f, 1.00f }, /* Piscis Austrinus */
    { "Deneb",       20.690f,  +45.280f,  1.25f, 0.95f, 0.96f, 1.00f }, /* Cygnus anchor */
    { "Regulus",     10.139f,  +11.967f,  1.36f, 0.78f, 0.85f, 1.00f }, /* Leo */
    { "Castor",       7.577f,  +31.888f,  1.58f, 0.95f, 0.96f, 1.00f }, /* Gemini */
    { "Bellatrix",    5.418f,   +6.350f,  1.64f, 0.78f, 0.85f, 1.00f }, /* Orion shoulder */
    { "Elnath",       5.438f,  +28.608f,  1.65f, 0.78f, 0.85f, 1.00f }, /* Taurus / Auriga border */
    /* --- Big Dipper / Ursa Major (7 stars) --- */
    { "Dubhe",       11.062f,  +61.751f,  1.79f, 1.00f, 0.82f, 0.62f }, /* α UMa */
    { "Alkaid",      13.792f,  +49.313f,  1.85f, 0.78f, 0.85f, 1.00f }, /* η UMa, tail tip */
    { "Mizar",       13.398f,  +54.926f,  2.04f, 0.95f, 0.96f, 1.00f }, /* ζ UMa */
    { "Alioth",      12.900f,  +55.960f,  1.76f, 0.95f, 0.96f, 1.00f }, /* ε UMa */
    { "Merak",       11.030f,  +56.382f,  2.37f, 0.95f, 0.96f, 1.00f }, /* β UMa */
    { "Phecda",      11.897f,  +53.695f,  2.44f, 0.95f, 0.96f, 1.00f }, /* γ UMa */
    { "Megrez",      12.257f,  +57.033f,  3.32f, 0.95f, 0.96f, 1.00f }, /* δ UMa */
    /* --- Cassiopeia W (5 stars) --- */
    { "Schedar",      0.675f,  +56.537f,  2.24f, 1.00f, 0.82f, 0.62f }, /* α Cas */
    { "Caph",         0.153f,  +59.150f,  2.27f, 1.00f, 0.98f, 0.92f }, /* β Cas */
    { "GamCas",       0.945f,  +60.717f,  2.47f, 0.78f, 0.85f, 1.00f }, /* γ Cas */
    { "DelCas",       1.430f,  +60.235f,  2.68f, 0.95f, 0.96f, 1.00f }, /* δ Cas (Ruchbah) */
    { "EpsCas",       1.907f,  +63.670f,  3.38f, 0.78f, 0.85f, 1.00f }, /* ε Cas */
    /* --- Orion belt + Saiph + lower body --- */
    { "Alnitak",      5.679f,   -1.943f,  1.74f, 0.78f, 0.85f, 1.00f }, /* ζ Ori, belt-east */
    { "Alnilam",      5.604f,   -1.202f,  1.69f, 0.78f, 0.85f, 1.00f }, /* ε Ori, belt-mid */
    { "Mintaka",      5.533f,   -0.299f,  2.23f, 0.78f, 0.85f, 1.00f }, /* δ Ori, belt-west */
    { "Saiph",        5.796f,   -9.670f,  2.09f, 0.78f, 0.85f, 1.00f }, /* κ Ori */
    /* --- Lyra parallelogram --- */
    { "Sheliak",     18.834f,  +33.363f,  3.52f, 0.78f, 0.85f, 1.00f }, /* β Lyr */
    { "Sulafat",     18.983f,  +32.690f,  3.24f, 0.78f, 0.85f, 1.00f }, /* γ Lyr */
    /* --- Cygnus cross --- */
    { "Albireo",     19.512f,  +27.960f,  3.05f, 1.00f, 0.82f, 0.62f }, /* β Cyg, beak */
    { "Sadr",        20.371f,  +40.257f,  2.23f, 1.00f, 0.98f, 0.92f }, /* γ Cyg, centre */
    { "Gienah",      20.770f,  +33.970f,  2.46f, 1.00f, 0.82f, 0.62f }, /* ε Cyg, wing */
    /* --- Aquila + neighbours --- */
    { "Tarazed",     19.771f,  +10.613f,  2.72f, 1.00f, 0.82f, 0.62f }, /* γ Aql */
    { "Alshain",     19.922f,   +6.407f,  3.71f, 1.00f, 0.94f, 0.80f }, /* β Aql, G-yellow */
    /* --- Constellation anchors added for B3.3 line completeness --- */
    { "DelCyg",      19.749f,  +45.130f,  2.87f, 0.78f, 0.85f, 1.00f }, /* δ Cyg, west wing */
    { "DelLyr",      18.895f,  +36.967f,  4.30f, 1.00f, 0.68f, 0.48f }, /* δ Lyr, M-red, parallelogram corner */
    /* --- Pleiades (treated as one bright cluster anchor) --- */
    { "Alcyone",      3.791f,  +24.105f,  2.87f, 0.78f, 0.85f, 1.00f }, /* η Tau, Pleiades brightest */
    /* --- Scorpius tail anchors --- */
    { "Shaula",      17.560f,  -37.104f,  1.62f, 0.78f, 0.85f, 1.00f }, /* λ Sco */
    { "Sargas",      17.622f,  -42.998f,  1.86f, 1.00f, 0.98f, 0.92f }, /* θ Sco */
    /* --- Sagittarius teapot anchors (galactic centre direction) --- */
    { "Kaus_Aus",    18.402f,  -34.385f,  1.85f, 0.78f, 0.85f, 1.00f }, /* ε Sgr */
    { "Nunki",       18.921f,  -26.297f,  2.05f, 0.78f, 0.85f, 1.00f }, /* σ Sgr */
    /* --- Pegasus square + Andromeda --- */
    { "Markab",     23.079f,  +15.205f,  2.49f, 0.95f, 0.96f, 1.00f }, /* α Peg */
    { "Scheat",     23.063f,  +28.083f,  2.42f, 1.00f, 0.68f, 0.48f }, /* β Peg, red */
    { "Alpheratz",   0.140f,  +29.090f,  2.06f, 0.95f, 0.96f, 1.00f }, /* α And */
    { "Mirach",      1.162f,  +35.621f,  2.05f, 1.00f, 0.68f, 0.48f }, /* β And */
    /* --- Polaris (north celestial pole anchor) --- */
    { "Polaris",     2.530f,  +89.264f,  1.98f, 1.00f, 0.98f, 0.92f }, /* α UMi */
};

#define Q2PROX_STAR_CATALOG_COUNT \
    ((int)(sizeof(q2prox_star_catalog) / sizeof(q2prox_star_catalog[0])))

/*
 * Maximum number of stars uploaded to the GLS_AVFX_SKY UBO for per-
 * fragment dot-product rendering.  Larger than the catalog so future
 * growth doesn't need a layout change.
 */
#define Q2PROX_STARS_UBO_MAX  256

/*
 * P1j-B3.2 2026-05-29 — celestial reference directions.
 *
 *   Galactic North Pole  ≈ RA 12h 51m, Dec +27.13°  (J2000)
 *   Galactic Centre      ≈ RA 17h 45m, Dec -29°     (J2000)
 *
 * Used to compute galactic latitude / longitude of any sky direction
 * for the Milky Way band shader block.  CPU pre-computes the unit
 * vectors once and uploads them via UBO so the fragment shader does
 * not redo RA/Dec → cartesian trig per pixel.
 */
#define Q2PROX_GALACTIC_NORTH_POLE_RA_H    12.85f   /* 12h 51m */
#define Q2PROX_GALACTIC_NORTH_POLE_DEC_DEG  27.13f
#define Q2PROX_GALACTIC_CENTRE_RA_H        17.75f   /* 17h 45m */
#define Q2PROX_GALACTIC_CENTRE_DEC_DEG    -29.00f

/*
 * P1j-B3.2 2026-05-29 — Venus + Mars as bright star-like points.
 *
 * Codex direction (Q-S7.1): no ephemeris in B3.2, fixed sky positions
 * on a plausible ecliptic-like path.  Visual readability matters more
 * than astronomical precision in this landing.
 *
 * Positions chosen for clear separation from the densest catalog
 * regions (Orion / Big Dipper / Cassiopeia) so users see "two extra
 * bright points" rather than "two more stars in a known cluster".
 *
 * Magnitudes pinned tighter than the brightest real-sky values
 * (Venus reaches mag -4, Mars mag -2.9 at opposition) — clamped down
 * so the shader intensity clamp keeps them visible as bright points
 * without saturating into bloom-feeding spots.
 */
typedef struct {
    const char *name;
    float       ra_h;
    float       dec_deg;
    float       magnitude;
    float       color_r;
    float       color_g;
    float       color_b;
} q2prox_planet_t;

static const q2prox_planet_t q2prox_planet_catalog[] = {
    /* Venus — bright white-gold near the Pisces/Aquarius border (autumn
     * evening / morning star sky).  Magnitude -2.0 cap. */
    { "Venus", 22.0f, -10.0f, -2.0f, 1.00f, 0.95f, 0.82f },
    /* Mars — red-orange near Gemini / Cancer border (winter sky).
     * Magnitude -1.0 cap. */
    { "Mars",   8.0f, +20.0f, -1.0f, 1.00f, 0.62f, 0.45f },
};

#define Q2PROX_PLANET_CATALOG_COUNT \
    ((int)(sizeof(q2prox_planet_catalog) / sizeof(q2prox_planet_catalog[0])))

/* P1j-B4.1 Stage 4 2026-05-30 — bumped from 2 (B3.2 Venus + Mars) to
 * 5 to fit Mercury + Venus + Mars + Jupiter + Saturn at real
 * ecliptic positions.  Legacy B3.2 hand-curated Venus/Mars synthetic
 * placements remain as the `cl_avfx_planets_real 0` fallback. */
#define Q2PROX_PLANETS_UBO_MAX  5

/*
 * P1j-B3.3 2026-05-29 — Constellation line segments.
 *
 * Codex direction (Q-S8): render via sky-shader angular line distance,
 * NOT world `RF_BEAM`.  Curated small set covering the constellations
 * Codex listed: Big Dipper / Orion / Cassiopeia / Cygnus / Lyra /
 * Aquila.
 *
 * Each entry stores two star names from `q2prox_star_catalog[]`.  The
 * CPU cache resolves names to catalog indices once at boot via linear
 * scan, then copies the corresponding unit direction vectors into the
 * UBO so the shader sees the endpoints directly (no per-fragment
 * catalog lookup).  Name-based references survive catalog reorders
 * and additions without manual fixup.
 *
 * If a future catalog edit removes or renames a referenced star, the
 * boot pass prints a `Com_DPrintf` warning and skips that segment —
 * the remaining constellation lines still render correctly.
 */
typedef struct {
    const char *star_a;
    const char *star_b;
} q2prox_constellation_segment_t;

static const q2prox_constellation_segment_t q2prox_constellation_segments[] = {
    /* --- Big Dipper (Ursa Major handle + bowl, 7 segments) --- */
    { "Dubhe",    "Merak"   },
    { "Merak",    "Phecda"  },
    { "Phecda",   "Megrez"  },
    { "Megrez",   "Alioth"  },
    { "Alioth",   "Mizar"   },
    { "Mizar",    "Alkaid"  },
    { "Megrez",   "Dubhe"   },   /* closes the bowl */
    /* --- Orion (shoulders + belt + feet, 6 segments) --- */
    { "Bellatrix", "Alnilam" }, /* right shoulder → belt centre */
    { "Betelgeuse","Alnitak" }, /* left shoulder → belt east */
    { "Mintaka",  "Alnilam"  }, /* belt west → centre */
    { "Alnilam",  "Alnitak"  }, /* belt centre → east */
    { "Rigel",    "Mintaka"  }, /* right foot → belt west */
    { "Saiph",    "Alnitak"  }, /* left foot → belt east */
    /* --- Cassiopeia W (4 segments) --- */
    { "Schedar",  "Caph"     },
    { "Caph",     "GamCas"   },
    { "GamCas",   "DelCas"   },
    { "DelCas",   "EpsCas"   },
    /* --- Cygnus cross (4 segments) --- */
    { "Deneb",    "Sadr"     },  /* spine top */
    { "Sadr",     "Albireo"  },  /* spine bottom (beak) */
    { "Sadr",     "Gienah"   },  /* east wing */
    { "Sadr",     "DelCyg"   },  /* west wing */
    /* --- Lyra parallelogram (4 segments) --- */
    { "Vega",     "Sheliak"  },
    { "Sheliak",  "Sulafat"  },
    { "Sulafat",  "DelLyr"   },
    { "DelLyr",   "Vega"     },
    /* --- Aquila (2 segments) --- */
    { "Altair",   "Tarazed"  },  /* head → north (γ Aql) */
    { "Altair",   "Alshain"  },  /* head → south (β Aql) */
};

#define Q2PROX_CONSTELLATION_SEGMENT_COUNT \
    ((int)(sizeof(q2prox_constellation_segments) / sizeof(q2prox_constellation_segments[0])))

#define Q2PROX_CONSTELLATION_UBO_MAX  32

#endif /* Q2PROX_STAR_CATALOG_H */
