#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Deterministic builder for the AVFX Surface Materials family assets (Q2SM v1).

Two project-generated bundles (no network, no external input):

  mold_v1.avsm        8 seamless 512x512 Mold profiles  (accepted; byte-frozen)
  wall_water_v1.avsm  6 seamless 512x512 Wall-runoff profiles (Стекание воды)

Each layer has a real albedo/tint+mask (plane 0) and matching tangent-normal +
height + roughness/gloss (plane 1), packed with a complete 10-level mip chain.
Wall runoff supplies seamless microstructure and per-profile breakup/micro-normal
identity; the moving beads/trails are analytic in the shader, never a pre-rendered
video.

Seamlessness: all base fields are FFT-filtered periodic noise, so opposite edges
tile exactly. Determinism: fixed per-layer seeds; no time/OS randomness. The Mold
family is reproduced verbatim (identical seeds/recipe/bytes) so the accepted asset
never changes.

Outputs:
  assets/avfx_surface_materials/manifest.json          (both families)
  baseq2/q2pro-x/avfx/surface_materials/mold_v1.avsm
  baseq2/q2pro-x/avfx/surface_materials/wall_water_v1.avsm
Run: python tools/build_avfx_surface_material_assets.py [--check-only]
"""
import os, sys, json, struct, hashlib
import numpy as np

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST = os.path.join(REPO, "assets", "avfx_surface_materials", "manifest.json")
ASSET_DIR = os.path.join(REPO, "baseq2", "q2pro-x", "avfx", "surface_materials")

N = 512
MIPS = 10
PLANES = 2
HEADER_BYTES = 128
MAGIC = b"Q2SM"
VERSION = 1
PLANE0_FORMAT = 1   # sRGB RGB + linear mask A
PLANE1_FORMAT = 2   # linear normalXY + height + roughness
BUILDER_VERSION = "1.2.0"

# Bytes for one plane of one layer across the full mip pyramid:
#   sum_{m=0..9} (512>>m)^2 * 4  ==  349525 * 4  ==  1398100
LAYER_PLANE_BYTES = sum((N >> m) * (N >> m) for m in range(MIPS)) * 4  # 1398100


def payload_bytes(layers):
    return LAYER_PLANE_BYTES * PLANES * layers


# ---------------------------------------------------------------------------
# Mold family — 8 GENUINELY distinct profiles (TZ 2026-07-22 section 15.3).
# FROZEN: seeds/recipe/bytes must not change (accepted asset).  Each differs
# SIMULTANEOUSLY in mask topology (mask_mode), spatial spectrum (beta/aniso),
# dominant scale + fine breakup, edge character, a CONTINUOUS multi-stop palette
# driven by an independent low-frequency colour field (never a hard 2-colour
# contour), and normal/height/roughness response.  Palettes are deliberately
# MUTED/DARK: real mold DARKENS a surface; a bright albedo over a lit wall
# over-exposes the scene (PO 2026-07-22).
# ---------------------------------------------------------------------------
MOLD_VARIANTS = [
    # 1 Current mixed — dense mixed character, continuous green, softened boundary
    dict(id="mold_current_mixed", seed=0x5EED0101, mask_mode="blobs", beta=3.0, ax=1.0, ay=1.0,
         scale=1.0, coverage=0.60, edge=0.14, breakup=0.45, speck=0.10,
         palette=((16,36,12),(30,66,22),(46,92,32),(64,104,40)), color_beta=3.4, color_amt=0.28,
         normal_amp=1.5, rough=(0.72,0.16)),
    # 2 Soft green wash — low-contrast translucent haze + fine speckle
    dict(id="mold_soft_green_wash", seed=0x5EED0102, mask_mode="haze", beta=2.4, ax=1.0, ay=1.0,
         scale=1.4, coverage=0.80, edge=0.34, breakup=0.15, speck=0.30,
         palette=((26,54,22),(44,86,36),(72,118,58)), color_beta=3.8, color_amt=0.18,
         normal_amp=0.5, rough=(0.86,0.08)),
    # 3 Damp dark — dense dark near-black damp colonies with irregular holes, wet
    dict(id="mold_damp_dark", seed=0x5EED0103, mask_mode="blobs", beta=3.6, ax=1.0, ay=1.0,
         scale=0.7, coverage=0.55, edge=0.10, breakup=0.55, speck=0.06,
         palette=((4,14,6),(10,30,14),(20,50,24),(34,68,34)), color_beta=3.0, color_amt=0.30,
         normal_amp=2.1, rough=(0.55,0.26)),
    # 4 Black spotting — sparse separated near-BLACK dots + small blooms
    dict(id="mold_black_spotting", seed=0x5EED0104, mask_mode="dots", beta=1.4, ax=1.0, ay=1.0,
         scale=1.0, coverage=0.22, edge=0.06, breakup=0.20, speck=0.20,
         palette=((4,5,4),(10,11,9),(22,24,20),(48,50,42)), color_beta=2.6, color_amt=0.22,
         normal_amp=1.2, rough=(0.66,0.18)),
    # 5 Grey powdery — desaturated pale grey dusty granular colonies
    dict(id="mold_grey_powdery", seed=0x5EED0105, mask_mode="granular", beta=2.0, ax=1.0, ay=1.0,
         scale=1.2, coverage=0.48, edge=0.20, breakup=0.35, speck=0.45,
         palette=((60,62,60),(92,94,92),(124,126,124),(158,158,156)), color_beta=4.0, color_amt=0.12,
         normal_amp=0.7, rough=(0.90,0.06)),
    # 6 White fuzzy — light off-white / blue-green fibrous halo colonies
    dict(id="mold_white_fuzzy", seed=0x5EED0106, mask_mode="halo", beta=2.8, ax=1.0, ay=1.0,
         scale=0.9, coverage=0.42, edge=0.24, breakup=0.30, speck=0.35,
         palette=((120,140,132),(160,180,172),(196,210,204),(224,232,228)), color_beta=3.6, color_amt=0.16,
         normal_amp=1.0, rough=(0.82,0.10)),
    # 7 Olive fibrous — directional OLIVE (yellow-green) tendrils, several scales
    dict(id="mold_olive_fibrous", seed=0x5EED0107, mask_mode="fibrous", beta=2.6, ax=4.0, ay=0.7,
         scale=1.1, coverage=0.50, edge=0.16, breakup=0.40, speck=0.14,
         palette=((36,34,8),(66,62,16),(100,92,28),(126,112,40)), color_beta=3.2, color_amt=0.26,
         normal_amp=1.6, rough=(0.74,0.16)),
    # 8 Aged brown-green — mottled aged damp staining, continuous brown<->green
    dict(id="mold_aged_brown_green", seed=0x5EED0108, mask_mode="mottle", beta=3.4, ax=1.0, ay=1.0,
         scale=1.5, coverage=0.72, edge=0.30, breakup=0.20, speck=0.10,
         palette=((54,34,16),(84,58,26),(58,74,32),(92,104,46),(108,72,34)), color_beta=2.4, color_amt=0.42,
         normal_amp=0.9, rough=(0.78,0.14)),
]

# ---------------------------------------------------------------------------
# Wall runoff family — 6 GENUINELY distinct profiles (TZ M2 section 7).  Water,
# not mold: tints are RESTRAINED near-neutral cool (subtle modulation the shader
# applies, never a full recolour); the mask is droplet/film support; plane1
# carries rounded micro-normal + gloss (LOW roughness where wet).  Distinctness
# comes from mask topology (droplets / bead chains / rivulets / streams / film /
# mixed), vertical anisotropy, scale and gloss response.
# ---------------------------------------------------------------------------
WW_VARIANTS = [
    # 1 Fine droplets — dense small rounded beads, short faint tails, restrained
    dict(id="ww_fine_droplets", seed=0x77A70101, mask_mode="droplets", beta=0.6, ax=1.0, ay=1.0,
         scale=0.8, coverage=0.55, edge=0.05, breakup=0.20, speck=0.10,
         palette=((150,160,168),(176,186,193),(203,210,216)), color_beta=3.4, color_amt=0.16,
         normal_amp=1.7, rough=(0.55, -0.32, 0.10)),
    # 2 Bead trails — vertical segmented pearl chains + pulsed joins
    dict(id="ww_bead_trails", seed=0x77A70102, mask_mode="bead_chain", beta=2.2, ax=3.4, ay=0.6,
         scale=1.0, coverage=0.42, edge=0.08, breakup=0.30, speck=0.10,
         palette=((120,130,140),(150,161,171),(186,194,201)), color_beta=3.2, color_amt=0.18,
         normal_amp=1.5, rough=(0.52, -0.30, 0.12)),
    # 3 Thin slow rivulets — few narrow long sinuous vertical tracks
    dict(id="ww_thin_rivulets", seed=0x77A70103, mask_mode="rivulet", beta=2.8, ax=4.2, ay=0.5,
         scale=1.1, coverage=0.26, edge=0.06, breakup=0.18, speck=0.08,
         palette=((110,128,150),(141,159,178),(171,187,202)), color_beta=3.0, color_amt=0.20,
         normal_amp=1.3, rough=(0.50, -0.28, 0.10)),
    # 4 Heavy streams — fewer broad fast vertical channels, long strong trails
    dict(id="ww_heavy_streams", seed=0x77A70104, mask_mode="stream", beta=3.0, ax=3.0, ay=0.55,
         scale=1.5, coverage=0.44, edge=0.10, breakup=0.22, speck=0.06,
         palette=((90,110,135),(120,145,170),(151,175,198)), color_beta=2.8, color_amt=0.22,
         normal_amp=2.0, rough=(0.46, -0.34, 0.14)),
    # 5 Broad wet film — broad damp creeping sheets, strong gloss, few beads
    dict(id="ww_broad_film", seed=0x77A70105, mask_mode="film", beta=2.2, ax=1.0, ay=1.0,
         scale=1.6, coverage=0.82, edge=0.30, breakup=0.10, speck=0.20,
         palette=((140,150,158),(168,178,186),(196,205,211)), color_beta=3.8, color_amt=0.12,
         normal_amp=0.5, rough=(0.42, -0.30, 0.06)),
    # 6 Intermittent mixed runoff — dry pauses + small drops + occasional streams
    dict(id="ww_mixed_runoff", seed=0x77A70106, mask_mode="mixed", beta=2.0, ax=2.6, ay=0.7,
         scale=1.0, coverage=0.40, edge=0.08, breakup=0.42, speck=0.14,
         palette=((115,125,135),(150,160,169),(188,196,203)), color_beta=3.0, color_amt=0.18,
         normal_amp=1.6, rough=(0.54, -0.30, 0.12)),
]


def seamless_noise(n, rng, beta, ax=1.0, ay=1.0):
    """Periodic (FFT) fractal noise in [0,1]; opposite edges tile exactly.
    ax/ay scale the frequency axes so ax!=ay yields directional structure that is
    still perfectly periodic (seamless)."""
    w = rng.standard_normal((n, n))
    F = np.fft.fft2(w)
    fx = np.fft.fftfreq(n)[None, :] * ax
    fy = np.fft.fftfreq(n)[:, None] * ay
    f = np.hypot(fx, fy)
    f[0, 0] = 1.0
    F = F / (f ** beta)
    out = np.fft.ifft2(F).real
    out -= out.min()
    mx = out.max()
    return out / mx if mx > 0 else out


def lerp_palette(stops, t):
    """Continuous multi-stop RGB interpolation along t in [0,1] (no hard 2-colour
    contour). `stops` is a list of (r,g,b) in 0..255."""
    p = np.array(stops, dtype=np.float64) / 255.0
    m = len(p) - 1
    tc = np.clip(t, 0.0, 1.0) * m
    i = np.clip(np.floor(tc).astype(int), 0, m - 1)
    f = (tc - i)[..., None]
    return p[i] * (1 - f) + p[i + 1] * f


def smoothstep(a, b, x):
    t = np.clip((x - a) / (b - a), 0.0, 1.0)
    return t * t * (3 - 2 * t)


def srgb_encode(lin):
    lin = np.clip(lin, 0.0, 1.0)
    return np.where(lin <= 0.0031308, lin * 12.92, 1.055 * np.power(lin, 1/2.4) - 0.055)


def _norm01(a):
    return (a - a.min()) / (a.max() - a.min() + 1e-9)


def gen_variant(v):
    """Mold layer (plane0 RGBA, plane1 RGBA) in [0,1].  FROZEN recipe.
    Distinct per mask_mode: blobs/haze/dots/granular/halo/fibrous/mottle."""
    rng = np.random.default_rng(v["seed"])
    mode = v["mask_mode"]
    ax, ay, sc = v["ax"], v["ay"], v["scale"]
    base = seamless_noise(N, rng, v["beta"], ax, ay)
    coarse = seamless_noise(N, rng, v["beta"] + 1.1, ax, ay)
    detail = seamless_noise(N, rng, 1.8)
    fine = seamless_noise(N, rng, 1.05)
    field = _norm01(base * (1.0 / sc) + coarse * (sc - 1.0 if sc > 1 else 0.0) + 0.22 * detail)

    cov, edge, breakup = v["coverage"], v["edge"], v["breakup"]
    if mode == "blobs":
        thr = np.quantile(field, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, field)
    elif mode == "haze":                       # soft translucent, no hard threshold
        mask = smoothstep(0.10, 0.95, field) ** 1.6 * (0.35 + 0.65 * cov)
    elif mode == "dots":                       # sparse high-freq points in low-freq clusters
        pts = seamless_noise(N, rng, 0.7)
        cluster = smoothstep(0.4, 0.85, seamless_noise(N, rng, 3.2))
        thr = np.quantile(pts, 1.0 - cov * 0.5)
        mask = smoothstep(thr - edge, thr + edge, pts) * (0.35 + 0.65 * cluster)
    elif mode == "granular":                   # grainy dusty breakup over mid blobs
        thr = np.quantile(field, 1.0 - cov)
        grain = seamless_noise(N, rng, 0.6)
        mask = smoothstep(thr - edge, thr + edge, field) * (0.45 + 0.55 * grain)
    elif mode == "halo":                       # band-pass ring/halo colonies + fringe
        band = np.abs(field - np.quantile(field, 1.0 - cov))
        mask = smoothstep(edge * 1.4, 0.0, band)          # peak on the contour band
        mask = np.clip(mask + 0.5 * smoothstep(np.quantile(field, 1.0 - cov * 0.6), 1.0, field), 0, 1)
    elif mode == "fibrous":                    # anisotropic streaks/tendrils
        thr = np.quantile(field, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, field)
    else:                                      # "mottle": near-full continuous staining
        mask = smoothstep(0.05, 0.9, field) * (0.55 + 0.45 * cov)
    # breakup holes (independent fine field) for every mode except haze/mottle washes
    if breakup > 0.0:
        holes = smoothstep(0.34, 0.66, seamless_noise(N, rng, 1.1))
        mask = mask * (1.0 - breakup * (1.0 - holes))
    mask = np.clip(mask, 0.0, 1.0)

    cfield = _norm01(seamless_noise(N, rng, v["color_beta"]))
    t = np.clip(0.5 * field + v["color_amt"] * (cfield - 0.5) + 0.5
                + v["speck"] * (fine - 0.5), 0.0, 1.0)
    alb_lin = np.clip(lerp_palette(v["palette"], t), 0.0, 1.0)
    plane0 = np.empty((N, N, 4), np.float64)
    plane0[..., :3] = srgb_encode(alb_lin)
    plane0[..., 3] = mask                                    # linear colony mask in A

    height = np.clip(field * mask, 0.0, 1.0)
    hs = height * v["normal_amp"]
    gx = 0.5 * (np.roll(hs, -1, axis=1) - np.roll(hs, 1, axis=1))
    gy = 0.5 * (np.roll(hs, -1, axis=0) - np.roll(hs, 1, axis=0))
    nrm = np.stack([-gx, -gy, np.ones_like(height)], axis=-1)
    nrm /= np.linalg.norm(nrm, axis=-1, keepdims=True) + 1e-9
    rough = np.clip(v["rough"][0] + v["rough"][1] * (detail - 0.5) * 2.0, 0.05, 1.0)
    plane1 = np.empty((N, N, 4), np.float64)
    plane1[..., 0] = nrm[..., 0] * 0.5 + 0.5
    plane1[..., 1] = nrm[..., 1] * 0.5 + 0.5
    plane1[..., 2] = height
    plane1[..., 3] = rough
    return plane0, plane1



# ---------------------------------------------------------------------------
# Greenery (Зелень) — six growth profiles.  They differ in island STRUCTURE
# (smooth colony vs crusty islands vs branching filaments vs clustered leaves),
# edge character, relief and roughness, not in palette alone.  Reference mapping
# is recorded in memory/project_avfx_surface_materials_evidence_ledger.md §11;
# no reference photograph is sampled, traced or packaged.
# ---------------------------------------------------------------------------
GREEN_VARIANTS = [
    # 1 Soft moss film — dense fine fuzzy carpet, soft edges, cushioned relief
    dict(id="gr_soft_moss", seed=0x67A70101, mask_mode="carpet", beta=1.4, ax=1.0, ay=1.0,
         scale=0.9, coverage=0.78, edge=0.16, breakup=0.16, speck=0.16,
         palette=((44, 62, 30), (74, 104, 44), (126, 156, 72)), color_beta=3.2, color_amt=0.20,
         normal_amp=1.9, rough=(0.80, 0.10, 0.10)),
    # 2 Lichen mottling — crusty flat islands, hard rims, pale mixed colours
    dict(id="gr_lichen", seed=0x67A70102, mask_mode="islands", beta=2.4, ax=1.0, ay=1.0,
         scale=1.0, coverage=0.44, edge=0.045, breakup=0.34, speck=0.24,
         palette=((96, 104, 74), (150, 158, 118), (196, 200, 168)), color_beta=2.6, color_amt=0.34,
         normal_amp=0.7, rough=(0.86, 0.06, 0.14)),
    # 3 Ivy and vines — branching anchored filaments, sparse leaves, hangs down
    dict(id="gr_ivy", seed=0x67A70103, mask_mode="branch", beta=2.6, ax=0.55, ay=3.6,
         scale=1.3, coverage=0.34, edge=0.07, breakup=0.26, speck=0.10,
         palette=((26, 48, 24), (52, 88, 40), (96, 132, 58)), color_beta=3.0, color_amt=0.18,
         normal_amp=1.6, rough=(0.66, 0.08, 0.12)),
    # 4 Leafy creep — dense overlapping leaf-shaped islands with real gaps
    dict(id="gr_leafy", seed=0x67A70104, mask_mode="leaves", beta=1.1, ax=1.0, ay=1.0,
         scale=1.0, coverage=0.62, edge=0.06, breakup=0.30, speck=0.12,
         palette=((30, 60, 26), (66, 112, 44), (118, 166, 70)), color_beta=2.8, color_amt=0.22,
         normal_amp=1.8, rough=(0.60, 0.10, 0.12)),
    # 5 Weeds and ferns — small rooted frond clusters, strong vertical structure
    dict(id="gr_weeds", seed=0x67A70105, mask_mode="fronds", beta=2.0, ax=0.6, ay=3.0,
         scale=0.8, coverage=0.30, edge=0.05, breakup=0.38, speck=0.14,
         palette=((40, 66, 28), (82, 118, 46), (140, 172, 82)), color_beta=3.4, color_amt=0.20,
         normal_amp=1.5, rough=(0.72, 0.08, 0.14)),
    # 6 Damp overgrowth — broad damp colonies mixing moss, lichen and sparse leaf
    dict(id="gr_damp_mix", seed=0x67A70106, mask_mode="mixed_growth", beta=1.8, ax=1.2, ay=1.0,
         scale=1.2, coverage=0.56, edge=0.12, breakup=0.28, speck=0.18,
         palette=((38, 56, 34), (78, 100, 56), (132, 148, 92)), color_beta=3.0, color_amt=0.26,
         normal_amp=1.4, rough=(0.78, 0.08, 0.12)),
]

def gen_ww_variant(v):
    """Wall-runoff layer (plane0 tint+mask, plane1 micro-normal+height+gloss).
    Distinct per mask_mode: droplets/bead_chain/rivulet/stream/film/mixed.  The
    mask is droplet/film SUPPORT (where water may sit); the analytic bead heads
    and trails are added by the shader.  plane1.a is roughness: LOW where wet
    (glossy), so rough = base + gloss*(1-mask) with gloss<0 tightening beads."""
    rng = np.random.default_rng(v["seed"])
    mode = v["mask_mode"]
    ax, ay, sc = v["ax"], v["ay"], v["scale"]
    base = seamless_noise(N, rng, v["beta"], ax, ay)
    streak = seamless_noise(N, rng, v["beta"] + 0.8, ax, ay)
    detail = seamless_noise(N, rng, 1.6)
    fine = seamless_noise(N, rng, 0.9)
    field = _norm01(base * (1.0 / sc) + streak * (sc - 1.0 if sc > 1 else 0.0) + 0.20 * detail)

    cov, edge, breakup = v["coverage"], v["edge"], v["breakup"]
    if mode == "droplets":                     # dense small rounded beads
        pts = seamless_noise(N, rng, 0.55)
        thr = np.quantile(pts, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, pts)
    elif mode == "bead_chain":                 # vertical channels modulated by beads
        col = smoothstep(0.45, 0.85, field)
        pts = seamless_noise(N, rng, 0.5)
        thr = np.quantile(pts, 1.0 - cov)
        beads = smoothstep(thr - edge, thr + edge, pts)
        mask = np.clip(col * (0.35 + 0.65 * beads), 0.0, 1.0)
    elif mode == "rivulet":                    # thin long vertical tracks
        thr = np.quantile(field, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, field)
    elif mode == "stream":                     # broad vertical channels
        thr = np.quantile(field, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, field)
    elif mode == "film":                       # broad wet haze, few discrete beads
        mask = smoothstep(0.10, 0.90, field) ** 1.4 * (0.40 + 0.60 * cov)
    else:                                      # "mixed": drops + occasional streaks
        pts = seamless_noise(N, rng, 0.55)
        drops = smoothstep(np.quantile(pts, 1.0 - cov * 0.5) - edge,
                           np.quantile(pts, 1.0 - cov * 0.5) + edge, pts)
        streaks = smoothstep(np.quantile(field, 1.0 - cov * 0.4) - edge,
                             np.quantile(field, 1.0 - cov * 0.4) + edge, field)
        mask = np.clip(np.maximum(drops, 0.7 * streaks), 0.0, 1.0)
    if breakup > 0.0:
        holes = smoothstep(0.34, 0.66, seamless_noise(N, rng, 1.0))
        mask = mask * (1.0 - breakup * (1.0 - holes))
    mask = np.clip(mask, 0.0, 1.0)

    # RESTRAINED cool tint driven by an independent low-frequency colour field.
    cfield = _norm01(seamless_noise(N, rng, v["color_beta"]))
    t = np.clip(0.5 * field + v["color_amt"] * (cfield - 0.5) + 0.5
                + v["speck"] * (fine - 0.5), 0.0, 1.0)
    tint_lin = np.clip(lerp_palette(v["palette"], t), 0.0, 1.0)
    plane0 = np.empty((N, N, 4), np.float64)
    plane0[..., :3] = srgb_encode(tint_lin)
    plane0[..., 3] = mask                                    # droplet/film support in A

    # rounded bead micro-normal: height peaks at bead centres (mask * local field)
    height = np.clip((0.4 + 0.6 * field) * mask, 0.0, 1.0)
    hs = height * v["normal_amp"]
    gx = 0.5 * (np.roll(hs, -1, axis=1) - np.roll(hs, 1, axis=1))
    gy = 0.5 * (np.roll(hs, -1, axis=0) - np.roll(hs, 1, axis=0))
    nrm = np.stack([-gx, -gy, np.ones_like(height)], axis=-1)
    nrm /= np.linalg.norm(nrm, axis=-1, keepdims=True) + 1e-9
    rbase, gloss, jitter = v["rough"]
    # LOW roughness where wet (glossy); slightly rougher in the dry gaps.
    rough = np.clip(rbase + gloss * mask + jitter * (detail - 0.5) * 2.0, 0.03, 1.0)
    plane1 = np.empty((N, N, 4), np.float64)
    plane1[..., 0] = nrm[..., 0] * 0.5 + 0.5
    plane1[..., 1] = nrm[..., 1] * 0.5 + 0.5
    plane1[..., 2] = height
    plane1[..., 3] = rough
    return plane0, plane1




# ---------------------------------------------------------------------------
# Cracks (Трещины) — six damage profiles.  The runtime builds the crack
# CENTRELINES analytically (hierarchical signed distance), so these layers carry
# the MATERIAL response of damage: cavity/rim colour, tangent micro-normal,
# correlated depth and roughness.  Profiles differ in grain, rim contrast and
# depth character, never in palette alone.  Reference direction is recorded in
# memory/project_avfx_surface_materials_evidence_ledger.md; no reference
# photograph is sampled, traced or packaged.
# ---------------------------------------------------------------------------
CRACK_VARIANTS = [
    # 1 Hairline — fine dark cavity, almost no rim, shallow relief
    dict(id="cr_hairline", seed=0x63A70101, grain=2.6, rim=0.10, depth=0.28,
         speck=0.06, palette=((28, 27, 26), (74, 72, 70), (126, 124, 121)),
         color_beta=3.4, color_amt=0.10, normal_amp=0.8, rough=(0.62, 0.16, 0.08)),
    # 2 Branching structural — stronger cavity contrast at junctions
    dict(id="cr_branching", seed=0x63A70102, grain=2.0, rim=0.35, depth=0.66,
         speck=0.10, palette=((20, 19, 19), (62, 60, 58), (118, 115, 112)),
         color_beta=3.0, color_amt=0.14, normal_amp=1.5, rough=(0.66, 0.18, 0.10)),
    # 3 Dry network — many shallow cells, dusty rim, medium relief
    dict(id="cr_network", seed=0x63A70103, grain=1.4, rim=0.28, depth=0.45,
         speck=0.16, palette=((38, 35, 32), (92, 87, 81), (150, 144, 136)),
         color_beta=2.6, color_amt=0.18, normal_amp=1.1, rough=(0.72, 0.14, 0.12)),
    # 4 Chipped surface — bright exposed substrate fragments at the rim
    dict(id="cr_chipped", seed=0x63A70104, grain=1.0, rim=0.95, depth=0.55,
         speck=0.22, palette=((34, 32, 30), (108, 103, 97), (176, 170, 161)),
         color_beta=2.2, color_amt=0.22, normal_amp=1.7, rough=(0.74, 0.12, 0.14)),
    # 5 Deep fractured — dark deep cavity, coarse junction relief
    dict(id="cr_deep", seed=0x63A70105, grain=1.8, rim=0.45, depth=1.00,
         speck=0.08, palette=((14, 13, 13), (48, 46, 45), (96, 93, 90)),
         color_beta=3.2, color_amt=0.12, normal_amp=2.0, rough=(0.60, 0.20, 0.10)),
    # 6 Irregular mixed — moderate everything, broad intact areas
    dict(id="cr_mixed", seed=0x63A70106, grain=2.2, rim=0.40, depth=0.55,
         speck=0.14, palette=((26, 25, 24), (80, 77, 74), (138, 133, 128)),
         color_beta=2.8, color_amt=0.16, normal_amp=1.3, rough=(0.68, 0.16, 0.12)),
]

def gen_green_variant(v):
    """Greenery layer (plane0 albedo + linear growth/shape mask A, plane1
    micro-normal XY + root/height B + roughness A).

    Structure comes from the mask_mode, so the six profiles are genuinely
    different growth SHAPES rather than one field recoloured:
      carpet        dense fine fuzzy cover with soft borders (moss)
      islands       discrete crusty patches with hard rims (lichen)
      branch        ridged folded field -> branching filaments (ivy/vines)
      leaves        overlapping rounded lobes with independent holes (leafy)
      fronds        narrow vertical rooted clusters (weeds/ferns)
      mixed_growth  broad damp colonies + a sparse leaf lane (damp overgrowth)

    plane1.b carries the ROOT/height field: high at anchored roots, low at free
    tips, which is what the shader uses to keep foliage motion root-anchored."""
    rng = np.random.default_rng(v["seed"])
    mode = v["mask_mode"]
    ax, ay, sc = v["ax"], v["ay"], v["scale"]
    broad = seamless_noise(N, rng, v["beta"], ax, ay)
    med = seamless_noise(N, rng, max(v["beta"] - 0.7, 0.3), ax, ay)
    detail = seamless_noise(N, rng, 1.5)
    fine = seamless_noise(N, rng, 0.8)
    field = _norm01(broad * (1.0 / sc) + 0.55 * med + 0.20 * detail)

    cov, edge, breakup = v["coverage"], v["edge"], v["breakup"]
    if mode == "carpet":
        thr = np.quantile(field, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, field)
        mask = np.clip(mask * (0.72 + 0.28 * _norm01(fine)), 0.0, 1.0)
    elif mode == "islands":
        thr = np.quantile(med, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, med)
        rim = smoothstep(thr + edge, thr + edge * 3.0, med)
        mask = np.clip(mask * (0.80 + 0.20 * rim), 0.0, 1.0)
    elif mode == "branch":
        folded = 1.0 - np.abs(_norm01(med) * 2.0 - 1.0)
        thr = np.quantile(folded, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, folded)
    elif mode == "leaves":
        lobes = _norm01(seamless_noise(N, rng, 0.45))
        thr = np.quantile(lobes, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, lobes)
        holes = smoothstep(0.30, 0.70, _norm01(seamless_noise(N, rng, 0.9)))
        mask = np.clip(mask * (0.45 + 0.55 * holes), 0.0, 1.0)
    elif mode == "fronds":
        stalks = _norm01(seamless_noise(N, rng, 2.4, 0.5, 3.4))
        clumps = _norm01(seamless_noise(N, rng, 0.6))
        thr = np.quantile(stalks, 1.0 - cov)
        mask = smoothstep(thr - edge, thr + edge, stalks)
        mask = np.clip(mask * smoothstep(0.25, 0.75, clumps), 0.0, 1.0)
    else:  # mixed_growth
        thr = np.quantile(field, 1.0 - cov)
        moss = smoothstep(thr - edge, thr + edge, field)
        leafy = smoothstep(np.quantile(med, 1.0 - cov * 0.35) - edge,
                           np.quantile(med, 1.0 - cov * 0.35) + edge, med)
        mask = np.clip(np.maximum(moss * 0.9, leafy), 0.0, 1.0)
    if breakup > 0.0:
        gaps = smoothstep(0.30, 0.70, _norm01(seamless_noise(N, rng, 1.1)))
        mask = mask * (1.0 - breakup * (1.0 - gaps))
    mask = np.clip(mask, 0.0, 1.0)

    cfield = _norm01(seamless_noise(N, rng, v["color_beta"]))
    t = np.clip(0.5 * _norm01(field) + v["color_amt"] * (cfield - 0.5) + 0.5
                + v["speck"] * (fine - 0.5), 0.0, 1.0)
    tint_lin = np.clip(lerp_palette(v["palette"], t), 0.0, 1.0)
    plane0 = np.empty((N, N, 4), np.float64)
    plane0[..., :3] = srgb_encode(tint_lin)
    plane0[..., 3] = mask

    # Root/height: growth is thickest where the mask is strongest and thins to
    # the island border, so the shader's root weight is a real asset property.
    root = np.clip(mask * (0.35 + 0.65 * _norm01(med)), 0.0, 1.0)
    hs = root * v["normal_amp"]
    gx = 0.5 * (np.roll(hs, -1, axis=1) - np.roll(hs, 1, axis=1))
    gy = 0.5 * (np.roll(hs, -1, axis=0) - np.roll(hs, 1, axis=0))
    nrm = np.stack([-gx, -gy, np.ones_like(root)], axis=-1)
    nrm /= np.linalg.norm(nrm, axis=-1, keepdims=True) + 1e-9
    rbase, rgrow, jitter = v["rough"]
    # Growth is ROUGHER than the substrate (opposite of the wet runoff lane).
    rough = np.clip(rbase + rgrow * mask + jitter * (detail - 0.5) * 2.0, 0.05, 1.0)
    plane1 = np.empty((N, N, 4), np.float64)
    plane1[..., 0] = nrm[..., 0] * 0.5 + 0.5
    plane1[..., 1] = nrm[..., 1] * 0.5 + 0.5
    plane1[..., 2] = root
    plane1[..., 3] = rough
    return plane0, plane1



def gen_crack_variant(v):
    """Cracks layer (plane0 cavity/rim material RGB + linear crack/rim mask A,
    plane1 tangent micro-normal XY + correlated depth/chip height B + roughness A).

    The centreline geometry is analytic at runtime, so this bundle must NOT contain
    a drawn crack picture — that would be the repeated-vector-stamp trap.  What it
    carries is the fine MATERIAL of fractured stone: a correlated grain field whose
    dark end is cavity interior and whose bright end is freshly exposed substrate at
    a chipped rim, plus the matching micro-relief and roughness."""
    rng = np.random.default_rng(v["seed"])
    grain = _norm01(seamless_noise(N, rng, v["grain"]))
    fine = _norm01(seamless_noise(N, rng, 0.8))
    chips = _norm01(seamless_noise(N, rng, 0.5))
    # cavity/rim material mask: interior grain modulated by chip-sized fragments
    mask = np.clip(0.35 + 0.65 * grain, 0.0, 1.0)
    mask = np.clip(mask * (1.0 - v["rim"] * 0.35 * (1.0 - chips)), 0.0, 1.0)

    cfield = _norm01(seamless_noise(N, rng, v["color_beta"]))
    t = np.clip(0.5 * grain + v["color_amt"] * (cfield - 0.5) + 0.5
                + v["speck"] * (fine - 0.5), 0.0, 1.0)
    # brighter where a chip exposes fresh substrate, darker inside the cavity
    t = np.clip(t + v["rim"] * 0.35 * (chips - 0.5), 0.0, 1.0)
    tint_lin = np.clip(lerp_palette(v["palette"], t), 0.0, 1.0)
    plane0 = np.empty((N, N, 4), np.float64)
    plane0[..., :3] = srgb_encode(tint_lin)
    plane0[..., 3] = mask

    # depth/height: deepest in the cavity grain, raised at chipped fragments
    height = np.clip(v["depth"] * (0.25 + 0.75 * grain)
                     + v["rim"] * 0.30 * chips, 0.0, 1.0)
    hs = height * v["normal_amp"]
    gx = 0.5 * (np.roll(hs, -1, axis=1) - np.roll(hs, 1, axis=1))
    gy = 0.5 * (np.roll(hs, -1, axis=0) - np.roll(hs, 1, axis=0))
    nrm = np.stack([-gx, -gy, np.ones_like(height)], axis=-1)
    nrm /= np.linalg.norm(nrm, axis=-1, keepdims=True) + 1e-9
    rbase, rdmg, jitter = v["rough"]
    # damaged material is ROUGHER than the intact substrate
    rough = np.clip(rbase + rdmg * mask + jitter * (fine - 0.5) * 2.0, 0.05, 1.0)
    plane1 = np.empty((N, N, 4), np.float64)
    plane1[..., 0] = nrm[..., 0] * 0.5 + 0.5
    plane1[..., 1] = nrm[..., 1] * 0.5 + 0.5
    plane1[..., 2] = height
    plane1[..., 3] = rough
    return plane0, plane1


BRICK_VARIANTS = [
    # 1 Чистая кладка / Clean masonry — refs 3, 10, 20: restrained brown running
    #   bond, fine even clay grain, almost no spalling
    dict(id="br_clean", seed=0x62520101, grain=2.2, aggregate=0.30, pit=0.10,
         mottle=0.16, mottle_beta=3.2, soot=0.00, efflor=0.04,
         palette=((96, 58, 44), (146, 94, 70), (184, 132, 104)),
         normal_amp=0.7, height_amt=0.35, rough=(0.60, 0.14, 0.06)),
    # 2 Старая неровная / Aged uneven — refs 1, 6, 13, 15, 22: coarse aggregate,
    #   worn faces, wider spread of face tone
    dict(id="br_aged", seed=0x62520102, grain=1.5, aggregate=0.62, pit=0.34,
         mottle=0.30, mottle_beta=2.4, soot=0.10, efflor=0.10,
         palette=((74, 44, 36), (138, 82, 60), (192, 142, 112)),
         normal_amp=1.5, height_amt=0.62, rough=(0.70, 0.18, 0.10)),
    # 3 Под штукатуркой / Exposed under plaster — ref 2: two materials in one
    #   layer, a pale coating body and the warmer brick beneath it
    dict(id="br_plaster", seed=0x62520103, grain=1.9, aggregate=0.34, pit=0.24,
         mottle=0.42, mottle_beta=1.8, soot=0.04, efflor=0.30,
         palette=((118, 84, 66), (176, 152, 132), (214, 206, 196)),
         normal_amp=1.1, height_amt=0.48, rough=(0.66, 0.16, 0.12)),
    # 4 Тёмная промышленная / Dark industrial — refs 5, 9, 14, 18: sooty, dense,
    #   damp-looking, fine hard grain
    dict(id="br_dark", seed=0x62520104, grain=2.6, aggregate=0.40, pit=0.18,
         mottle=0.26, mottle_beta=2.8, soot=0.55, efflor=0.02,
         palette=((30, 22, 20), (72, 46, 38), (112, 78, 64)),
         normal_amp=1.0, height_amt=0.44, rough=(0.48, 0.22, 0.08)),
    # 5 Светлая кладка / Pale masonry — refs 4, 12, 17: cream/grey-green bodies,
    #   visible efflorescence, restrained relief
    dict(id="br_pale", seed=0x62520105, grain=1.7, aggregate=0.44, pit=0.26,
         mottle=0.24, mottle_beta=2.6, soot=0.02, efflor=0.42,
         palette=((150, 142, 126), (196, 190, 174), (226, 222, 210)),
         normal_amp=0.9, height_amt=0.40, rough=(0.72, 0.12, 0.10)),
    # 6 Влажная и сколотая / Damp chipped relief — refs 7, 11, 16, 21: strongest
    #   bounded relief, heavy pitting, dark damp zones
    dict(id="br_damp", seed=0x62520106, grain=1.2, aggregate=0.70, pit=0.55,
         mottle=0.38, mottle_beta=2.0, soot=0.30, efflor=0.08,
         palette=((52, 34, 30), (104, 62, 50), (158, 108, 88)),
         normal_amp=2.0, height_amt=1.00, rough=(0.78, 0.16, 0.14)),
]


def gen_brick_variant(v):
    """Brick layer (plane0 material RGB + linear face-wear/chip-susceptibility
    mask A, plane1 tangent micro-normal XY + height microdetail B + roughness A).

    The analytic SDF owns the courses, the bricks and the mortar at runtime, so
    this bundle must NOT contain drawn brick rectangles: a baked lattice would
    fight the analytic one and produce double mortar and moire — the same trap
    already recorded for Cracks as the repeated-vector-stamp trap.  What it
    carries is the MATERIAL of fired clay: aggregate speckle, face pitting,
    low-frequency body mottling, soot and efflorescence, plus the matching
    micro-relief and roughness.

    The A channel of plane 0 is documented as the face-wear / chip-susceptibility
    mask: the analytic evaluator uses it to decide where a face is worn and where
    a corner is likely to break, so wear correlates with the material instead of
    being unrelated noise."""
    rng = np.random.default_rng(v["seed"])
    grain = _norm01(seamless_noise(N, rng, v["grain"]))
    fine = _norm01(seamless_noise(N, rng, 0.7))
    aggregate = _norm01(seamless_noise(N, rng, 0.35))
    body = _norm01(seamless_noise(N, rng, v["mottle_beta"]))
    damp = _norm01(seamless_noise(N, rng, 1.6))

    # face wear / chip susceptibility: coarse where the aggregate is exposed
    wear = np.clip(0.30 + 0.70 * grain, 0.0, 1.0)
    wear = np.clip(wear * (0.55 + 0.45 * aggregate)
                   + v["pit"] * 0.45 * (fine - 0.5), 0.0, 1.0)

    # material colour: one restrained family per profile, never a carnival
    t = np.clip(0.5 + v["mottle"] * (body - 0.5)
                + 0.28 * (grain - 0.5)
                + v["aggregate"] * 0.20 * (aggregate - 0.5), 0.0, 1.0)
    lin = np.clip(lerp_palette(v["palette"], t), 0.0, 1.0)
    if v["soot"] > 0.0:
        # soot darkens without tinting: it multiplies, it does not paint grey
        s = np.clip(0.55 + 0.45 * _norm01(seamless_noise(N, rng, 1.1)), 0.0, 1.0)
        lin = lin * (1.0 - v["soot"] * (1.0 - s))[..., None]
    if v["efflor"] > 0.0:
        # efflorescence: pale salt bloom, lifts toward the profile's own light end
        e = smoothstep(0.58, 0.92, _norm01(seamless_noise(N, rng, 1.4)))
        top = np.asarray(v["palette"][2], np.float64) / 255.0
        lin = lin + v["efflor"] * e[..., None] * (top[None, None, :] - lin) * 0.75
    lin = np.clip(lin, 0.0, 1.0)

    plane0 = np.empty((N, N, 4), np.float64)
    plane0[..., :3] = srgb_encode(lin)
    plane0[..., 3] = wear

    # height microdetail: aggregate stands proud, pits recess.  This is MICRO
    # relief only - the brick-versus-mortar step is analytic and lives in the
    # shader, so nothing here may encode a joint.
    height = np.clip(0.45 + v["height_amt"] * (0.55 * (grain - 0.5)
                                               + 0.45 * (aggregate - 0.5))
                     - v["pit"] * 0.35 * smoothstep(0.62, 1.0, 1.0 - wear),
                     0.0, 1.0)
    hs = height * v["normal_amp"]
    gx = 0.5 * (np.roll(hs, -1, axis=1) - np.roll(hs, 1, axis=1))
    gy = 0.5 * (np.roll(hs, -1, axis=0) - np.roll(hs, 1, axis=0))
    nrm = np.stack([-gx, -gy, np.ones_like(height)], axis=-1)
    nrm /= np.linalg.norm(nrm, axis=-1, keepdims=True) + 1e-9

    rbase, rwear, jitter = v["rough"]
    # a worn, damp brick face is rougher than a fired skin
    rough = np.clip(rbase + rwear * wear + jitter * (damp - 0.5) * 2.0, 0.05, 1.0)

    plane1 = np.empty((N, N, 4), np.float64)
    plane1[..., 0] = nrm[..., 0] * 0.5 + 0.5
    plane1[..., 1] = nrm[..., 1] * 0.5 + 0.5
    plane1[..., 2] = height
    plane1[..., 3] = rough
    return plane0, plane1


# ---------------------------------------------------------------------------
# Crawlers (Ползающие) — nine creature material profiles.  The public enum is
# stable and extensible: 0 Auto, 1 Random, fixed species 2..10.  Runtime maps
# those fixed values to the zero-based material layers below.
#
# This family is the one bundle that is NOT a seamless material field.  Each
# layer retains the generated 4x4 creature atlas, but the final round-3 renderer
# builds every silhouette and gait analytically.  Runtime samples only bounded
# RGB grain/roughness from the owned atlas after choosing the winning route; its
# alpha silhouette and baked gait frames do not define coverage or motion.
# Content remains inside a 96x96 box with a 16-texel gutter so filtered material
# samples can never bleed from a neighbouring tile.
#
# The bodies are analytic distance fields (segmented body capsules, per-frame
# gait-phased legs, antennae), never traced photographs.  The RGB planes are
# defined over the WHOLE tile — the silhouette lives only in the alpha channel —
# so no mip level can ever fetch an undefined "outside" colour and fringe.
# ---------------------------------------------------------------------------
CRAWLER_TILE = 128           # atlas tile edge in texels (4x4 tiles in a 512 layer)
CRAWLER_GRID = 4             # 4 identities x 4 gait frames
CRAWLER_CONTENT_HALF = 48.0  # content half-extent in texels (16-texel gutter)


def _cr_capsule(px, py, ax, ay, bx, by, r):
    """Distance from each (px,py) to a capsule segment a->b of radius r."""
    pax = px - ax
    pay = py - ay
    bax = bx - ax
    bay = by - ay
    denom = bax * bax + bay * bay
    h = np.clip((pax * bax + pay * bay) / (denom if denom > 1e-9 else 1e-9), 0.0, 1.0)
    dx = pax - bax * h
    dy = pay - bay * h
    return np.hypot(dx, dy) - r


def _cr_blob(px, py, cx, cy, rx, ry):
    """Distance-like field for an axis-aligned ellipse (exact enough for a mask)."""
    qx = (px - cx) / max(rx, 1e-6)
    qy = (py - cy) / max(ry, 1e-6)
    k = np.hypot(qx, qy)
    return (k - 1.0) * min(rx, ry)


CRAWLER_VARIANTS = [
    # Public 2: Муравьиные тропы / Ant columns — small, three clearly separated body
    #   segments with a narrow waist, long antennae, fast light gait, matte dark
    #   chitin.  The readable "ant" cue is the waist, not the colour.
    dict(id="cr_ants", seed=0x0C7A0101, legs=6, scale=0.74,
         body=((-0.56, 0.20, 0.86), (0.02, 0.13, 0.80), (0.50, 0.15, 0.95)),
         waist=0.20, leg_len=0.62, leg_thick=0.036, leg_splay=1.05, gait=0.44,
         knee=0.26, foot=-0.40,
         antenna=0.44, antenna_thick=0.026, gloss=0.16, elytra=0.0,
         palette=((14, 9, 7), (54, 30, 18), (96, 60, 34)),
         normal_amp=1.1, rough=(0.74, 0.10)),
    # Public 3: Жуки / Beetles — one broad armoured elytra shell with a centre seam and a
    #   small head.  The legs must remain CLEARLY OUTSIDE the shell and swing
    #   visibly: the first build tucked them under the body, which made a beetle
    #   look like it was gliding rather than walking (PO, 2026-07-28).
    dict(id="cr_beetles", seed=0x0C7A0102, legs=6, scale=1.06,
         body=((-0.28, 0.44, 1.00), (0.16, 0.34, 0.94), (0.52, 0.20, 0.82)),
         waist=0.86, leg_len=0.86, leg_thick=0.050, leg_splay=1.15, gait=0.62,
         knee=0.42, foot=-0.48,
         antenna=0.16, antenna_thick=0.024, gloss=0.42, elytra=1.0,
         palette=((8, 7, 8), (34, 28, 24), (74, 66, 52)),
         normal_amp=2.0, rough=(0.34, 0.16)),
    # Public 4: Пауки / Spiders — the unmistakable EIGHT-leg silhouette: two body blobs
    #   (cephalothorax + abdomen), no antennae, long widely splayed legs whose
    #   span dominates the tile.  Motion is stop-and-go at runtime; the atlas only
    #   supplies the leg poses.
    dict(id="cr_spiders", seed=0x0C7A0103, legs=8, scale=0.98,
         body=((-0.30, 0.26, 1.00), (0.16, 0.21, 0.92), (0.34, 0.09, 0.70)),
         waist=0.44, leg_len=0.96, leg_thick=0.032, leg_splay=1.34, gait=0.40,
         knee=0.46, foot=-0.52,
         antenna=0.0, antenna_thick=0.0, gloss=0.24, elytra=0.0,
         palette=((10, 9, 8), (46, 38, 30), (92, 80, 62)),
         normal_amp=1.2, rough=(0.68, 0.12)),
    # Public 5: Тараканы / Roaches — one elongated flattened oval, very long antennae
    #   leading the body, wide fast legs.  Dark and slightly glossy.
    dict(id="cr_roaches", seed=0x0C7A0104, legs=6, scale=0.92,
         body=((-0.44, 0.30, 0.96), (0.06, 0.29, 1.00), (0.46, 0.17, 0.78)),
         waist=0.78, leg_len=0.70, leg_thick=0.034, leg_splay=1.18, gait=0.48,
         knee=0.24, foot=-0.42,
         antenna=0.82, antenna_thick=0.022, gloss=0.52, elytra=0.35,
         palette=((16, 10, 6), (62, 38, 20), (116, 78, 40)),
         normal_amp=1.4, rough=(0.46, 0.14)),
    # Public 6: Мелкие насекомые / Tiny mixed insects — the identity ROW is the variety
    #   here: four visibly different small bodies at different scales, denser but
    #   still irregular at runtime.
    dict(id="cr_tiny", seed=0x0C7A0105, legs=6, scale=0.52,
         body=((-0.38, 0.22, 0.90), (0.06, 0.20, 0.88), (0.42, 0.15, 0.86)),
         waist=0.52, leg_len=0.54, leg_thick=0.032, leg_splay=1.00, gait=0.42,
         knee=0.28, foot=-0.38,
         antenna=0.34, antenna_thick=0.022, gloss=0.30, elytra=0.25,
         palette=((18, 14, 10), (58, 48, 34), (104, 92, 66)),
         normal_amp=1.0, rough=(0.62, 0.12), mixed=1.0),
    # Public 7: Редкие смешанные тропы / Sparse mixed routes — mixed species AND size
    #   classes on long isolated paths: the widest identity spread of all six.
    dict(id="cr_mixed", seed=0x0C7A0106, legs=6, scale=0.88,
         body=((-0.42, 0.28, 0.94), (0.06, 0.24, 0.92), (0.44, 0.16, 0.84)),
         waist=0.60, leg_len=0.74, leg_thick=0.034, leg_splay=1.16, gait=0.44,
         knee=0.32, foot=-0.44,
         antenna=0.50, antenna_thick=0.024, gloss=0.34, elytra=0.45,
         palette=((10, 9, 8), (44, 34, 24), (92, 76, 50)),
         normal_amp=1.3, rough=(0.58, 0.14), mixed=1.6),
    # Public 8: Головастики / Tadpoles — the accepted short former-snake silhouette is
    #   preserved as its own honest species: bulb head, short flexible tail.
    dict(id="cr_tadpoles", seed=0x0C7A0107, kind="tadpole", legs=0, scale=1.30,
         body=((-0.50, 0.13, 1.00), (0.00, 0.11, 1.00), (0.50, 0.10, 1.00)),
         waist=1.00, leg_len=0.0, leg_thick=0.0, leg_splay=0.0, gait=0.0,
         knee=0.0, foot=0.0, wave_amp=0.30, waves=1.6,
         antenna=0.0, antenna_thick=0.0, gloss=0.46, elytra=0.0,
         palette=((10, 12, 8), (40, 46, 26), (86, 92, 52)),
         normal_amp=1.5, rough=(0.42, 0.18)),
    # Public 9: Улитки / Snails — one round shell over a soft foot, eye stalks leading,
    #   and the slowest travel of the whole family.  No legs, no stepping.
    dict(id="cr_snails", seed=0x0C7A0108, kind="snail", legs=0, scale=0.96,
         body=((-0.30, 0.24, 1.00), (0.00, 0.22, 1.00), (0.36, 0.16, 1.00)),
         waist=1.00, leg_len=0.0, leg_thick=0.0, leg_splay=0.0, gait=0.0,
         knee=0.0, foot=0.0, shell=0.42,
         antenna=0.30, antenna_thick=0.020, gloss=0.58, elytra=0.0,
         palette=((22, 16, 10), (74, 56, 32), (132, 108, 70)),
         normal_amp=1.7, rough=(0.38, 0.20)),
    # Public 10: Змеи / Snakes — large broad-bodied serpents, with a long taper,
    # several natural colour families and imbricated scale relief.
    dict(id="cr_snakes", seed=0x0C7A0109, kind="snake", legs=0, scale=1.62,
         body=((-0.50, 0.19, 1.00), (0.00, 0.18, 1.00), (0.50, 0.12, 1.00)),
         waist=1.00, leg_len=0.0, leg_thick=0.0, leg_splay=0.0, gait=0.0,
         knee=0.0, foot=0.0, wave_amp=0.30, waves=1.45,
         antenna=0.0, antenna_thick=0.0, gloss=0.52, elytra=0.0,
         palette=((10, 15, 7), (64, 82, 30), (154, 130, 68)),
         normal_amp=2.2, rough=(0.38, 0.22), scales=1.0),
]


def _crawler_tile(v, ident, frame, rng):
    """Render ONE (identity, gait frame) tile: returns (alpha, height, tint) in
    [0,1] over a CRAWLER_TILE x CRAWLER_TILE grid.

    Forward is +y.  Everything is analytic: the body is a chain of ellipses joined
    by a waist capsule, the legs are two-segment polylines whose feet swing with
    the gait phase, and antennae lead the head.  Nothing here is traced from an
    image and nothing depends on time or OS randomness."""
    t = CRAWLER_TILE
    ax = (np.arange(t) - (t - 1) * 0.5) / CRAWLER_CONTENT_HALF
    px = ax[None, :] * np.ones((t, 1))
    py = -ax[:, None] * np.ones((1, t))          # +y up in the tile

    # ---- per-identity variation: size, elongation, leg length, palette point ----
    mixed = float(v.get("mixed", 0.0))
    # deterministic per-identity jitter (never OS randomness)
    ij = np.array([0.86, 1.00, 1.12, 0.94])[ident]
    if mixed > 0.0:
        # the "mixed" profiles spread their identities much further apart, which is
        # what makes them read as several species rather than one resized bug
        ij = np.array([0.62, 0.92, 1.24, 1.02])[ident]
    stretch = (1.0 + mixed * 0.10 * (ident - 1.5))
    sc = v["scale"] * ij
    legs = v["legs"]
    if mixed >= 1.5 and ident == 2:
        legs = 8                                  # one genuine spider in the mix
    if mixed > 0.0 and ident == 0:
        legs = 6

    seg = v["body"]
    body_r = [s[1] * sc for s in seg]
    body_y = [s[0] * sc * stretch for s in seg]
    body_w = [s[2] for s in seg]

    kind = v.get("kind", "insect")
    # the gait phase drives the body wave for legless kinds as well as the legs,
    # so it is resolved before either is drawn
    phase = 2.0 * np.pi * (frame / float(CRAWLER_GRID))

    # ---- body ------------------------------------------------------------------
    d = np.full((t, t), 1e6)
    if kind == "snake":
        # A serpent has no legs at all: the whole read is the SINUOUS BODY, so
        # the gait frames move a travelling wave along a long tapered chain.
        segs = 14
        amp = v["wave_amp"] * sc
        waves = v["waves"]
        prev = None
        for i in range(segs + 1):
            f = i / float(segs)
            yy = (0.95 - 1.90 * f) * sc * stretch
            xx = np.sin(6.2831853 * (waves * f) - phase) * amp * (0.35 + 0.65 * f)
            rr = body_r[0] * (1.0 - 0.62 * f) * 1.15
            if prev is not None:
                d = np.minimum(d, _cr_capsule(px, py, prev[0], prev[1], xx, yy,
                                              max(rr, 0.012)))
            prev = (xx, yy)
        # a slightly broader head at the leading end
        d = np.minimum(d, _cr_blob(px, py,
                                   np.sin(-phase) * amp * 0.35, 0.95 * sc * stretch,
                                   body_r[0] * 1.30, body_r[0] * 1.55))
    elif kind == "tadpole":
        # Preserve the old short sinuous profile as a tadpole: a rounded head and
        # a much shorter, quickly tapering tail.
        segs = 10
        amp = v["wave_amp"] * sc
        waves = v["waves"]
        prev = None
        for i in range(segs + 1):
            f = i / float(segs)
            yy = (0.95 - 1.90 * f) * sc * stretch
            xx = np.sin(6.2831853 * (waves * f) - phase) * amp * (0.35 + 0.65 * f)
            rr = body_r[0] * (1.0 - 0.62 * f) * 1.15
            if prev is not None:
                d = np.minimum(d, _cr_capsule(px, py, prev[0], prev[1], xx, yy,
                                              max(rr, 0.012)))
            prev = (xx, yy)
        d = np.minimum(d, _cr_blob(px, py,
                                   np.sin(-phase) * amp * 0.35, 0.95 * sc * stretch,
                                   body_r[0] * 1.30, body_r[0] * 1.55))
    elif kind == "snail":
        # A snail reads through ONE round shell plus a soft foot; the frames move
        # the foot and the eye stalks, never legs.
        # The foot is a long soft sole that extends WELL past the shell at both
        # ends, so the silhouette reads snail rather than pebble.
        foot_y = -0.05 * sc * stretch
        d = np.minimum(d, _cr_blob(px, py, 0.0, foot_y,
                                   body_r[0] * 0.86, body_r[0] * 2.45))
        # Shell: a distinct raised disc set BACK on the foot, with an offset inner
        # whorl so the spiral reads at a glance instead of a plain circle.
        shell_y = -0.30 * sc
        sr = v["shell"] * sc
        d = np.minimum(d, _cr_blob(px, py, 0.0, shell_y, sr, sr))
        # eye stalks lead the foot and sway with the frame
        sway = np.sin(phase) * 0.13 * sc
        for side in (-1.0, +1.0):
            hx = side * body_r[0] * 0.40
            hy = foot_y + body_r[0] * 1.85
            d = np.minimum(d, _cr_capsule(px, py, hx, hy,
                                          hx + side * 0.20 * sc + sway,
                                          hy + 0.52 * sc,
                                          v["antenna_thick"] * max(sc, 0.5) * 1.4))
            # a small knob eye at the tip
            d = np.minimum(d, _cr_blob(px, py,
                                       hx + side * 0.20 * sc + sway,
                                       hy + 0.52 * sc,
                                       0.045 * sc, 0.045 * sc))
    else:
        for (cy, r, w) in zip(body_y, body_r, body_w):
            d = np.minimum(d, _cr_blob(px, py, 0.0, cy, r * w, r))
        waist = v["waist"]
        for i in range(len(seg) - 1):
            link = min(body_r[i], body_r[i + 1]) * waist
            d = np.minimum(d, _cr_capsule(px, py, 0.0, body_y[i], 0.0, body_y[i + 1], link))
    body_d = d.copy()

    # ---- legs: gait-phased two-segment polylines --------------------------------
    if kind in ("tadpole", "snake", "snail"):
        legs = 0
    npair = legs // 2
    ll = v["leg_len"] * sc
    lt = v["leg_thick"] * max(sc, 0.4)
    splay = v["leg_splay"]
    thorax_y = body_y[1]
    span = (body_y[0], body_y[2])
    leg_d = np.full((t, t), 1e6)
    for pair in range(npair):
        f = pair / max(npair - 1.0, 1.0)
        ay_ = span[1] * (1.0 - f) + span[0] * f
        ar = body_r[1] * 0.75
        # alternating tripod / tetrapod gait: neighbouring pairs are in antiphase,
        # and left/right within a pair are in antiphase too
        for side in (-1.0, +1.0):
            ph = phase + np.pi * ((pair % 2) + (0.5 if side > 0 else 0.0)) * 1.0
            swing = np.sin(ph) * v["gait"] * sc
            knee_h = v.get("knee", 0.20)
            foot_h = v.get("foot", -0.34)
            kx = side * ar + side * ll * 0.52 * splay
            ky = ay_ + ll * knee_h + swing * 0.35
            fx = side * (ar + ll * splay)
            fy = ay_ + ll * foot_h + swing
            leg_d = np.minimum(leg_d, _cr_capsule(px, py, side * ar * 0.8, ay_,
                                                  kx, ky, lt * 1.15))
            leg_d = np.minimum(leg_d, _cr_capsule(px, py, kx, ky, fx, fy, lt))

    # ---- antennae ---------------------------------------------------------------
    ant_d = np.full((t, t), 1e6)
    if v["antenna"] > 0.0 and kind == "insect":
        al = v["antenna"] * sc
        at = v["antenna_thick"] * max(sc, 0.4)
        head_y = body_y[2]
        for side in (-1.0, +1.0):
            wag = np.sin(phase + (0.0 if side < 0 else np.pi * 0.5)) * 0.16 * al
            mx = side * (al * 0.32 + wag * 0.4)
            my = head_y + al * 0.55
            ex = side * (al * 0.78 + wag)
            ey = head_y + al * 1.05
            ant_d = np.minimum(ant_d, _cr_capsule(px, py, side * body_r[2] * 0.5,
                                                  head_y, mx, my, at * 1.2))
            ant_d = np.minimum(ant_d, _cr_capsule(px, py, mx, my, ex, ey, at))

    d = np.minimum(np.minimum(body_d, leg_d), ant_d)

    # ---- silhouette: analytic antialias over roughly one texel ------------------
    texel = 1.0 / CRAWLER_CONTENT_HALF
    alpha = 1.0 - smoothstep(-texel * 0.5, texel * 1.4, d)
    # hard-clip anything that would ever reach the gutter: the content box is the
    # contract the runtime tile clamp relies on
    box = (np.abs(px) < 0.985) & (np.abs(py) < 0.985)
    alpha = np.where(box, alpha, 0.0)

    # ---- height: the body is a rounded volume, legs are thin and low ------------
    body_h = np.clip(-body_d / max(body_r[1], 1e-3), 0.0, 1.0) ** 0.55
    leg_h = np.clip(-leg_d / max(lt * 2.0, 1e-3), 0.0, 1.0) * 0.42
    ant_h = np.clip(-ant_d / max(v["antenna_thick"] * 2.0, 1e-3), 0.0, 1.0) * 0.30
    height = np.clip(np.maximum(np.maximum(body_h, leg_h), ant_h), 0.0, 1.0)
    if v["elytra"] > 0.0:
        # a wing-case seam down the centre line of the shell: two raised halves
        seam = smoothstep(0.0, 0.055 * max(sc, 0.4), np.abs(px))
        height = height * (1.0 - v["elytra"] * 0.35 * (1.0 - seam) * body_h)
    if kind == "snail":
        # the shell's whorl: concentric height ridges around an off-centre eye,
        # which is what makes a snail read as a shell and not a bead
        sr = max(v["shell"] * sc, 1e-3)
        rr = np.hypot(px * 1.05, (py + 0.30 * sc) * 1.05) / sr
        whorl = 0.5 + 0.5 * np.cos(rr * 9.0 - 1.2)
        shell_m = np.clip(1.0 - rr, 0.0, 1.0)
        height = np.clip(height + 0.22 * whorl * shell_m, 0.0, 1.0)
    if kind == "snake":
        # Imbricated crescent scales.  Staggering alternate rows removes any
        # checkerboard read; the ridge enters both height/normal and albedo, so
        # scales remain legible at Balanced and gain real relief at Ultra.
        sr = (py / max(sc, 1e-3) + 1.0) * 11.0
        row = np.floor(sr)
        sx = (px / max(sc, 1e-3)) * 8.0 + 0.5 * np.mod(row, 2.0)
        sqx = np.mod(sx, 1.0) - 0.5
        sqy = (np.mod(sr, 1.0) - 0.5) * 0.76 + 0.16
        arc = np.abs(np.hypot(sqx, sqy) - 0.42)
        scale_ridge = 1.0 - smoothstep(0.035, 0.13, arc)
        scale_ridge *= np.clip(body_h * 1.35, 0.0, 1.0)
        height = np.clip(height + 0.20 * scale_ridge, 0.0, 1.0)

    # ---- tint field: per-identity material point on the profile palette --------
    grain = _norm01(seamless_noise(CRAWLER_TILE, rng, 1.2))
    tint = np.clip(0.30 + 0.42 * (ident / 3.0) + 0.22 * (grain - 0.5)
                   + 0.30 * v["gloss"] * body_h, 0.0, 1.0)
    if kind == "snake":
        tint = np.clip(tint + 0.18 * scale_ridge, 0.0, 1.0)
    return alpha, height, tint


def gen_crawler_variant(v):
    """Crawler layer: plane0 = sRGB creature material RGB + linear SILHOUETTE
    alpha, plane1 = tangent micro-normal XY + body height + roughness.

    The alpha channel is the creature's opacity mask; the RGB channels are valid
    everywhere in the tile (implicit edge dilation), so a filtered fetch near the
    silhouette can never blend in an undefined colour."""
    rng = np.random.default_rng(v["seed"])
    plane0 = np.zeros((N, N, 4), np.float64)
    plane1 = np.zeros((N, N, 4), np.float64)
    rbase, rgloss = v["rough"]
    for ident in range(CRAWLER_GRID):            # rows = stable body identities
        for frame in range(CRAWLER_GRID):        # cols = bounded gait sequence
            alpha, height, tint = _crawler_tile(v, ident, frame, rng)
            lin = np.clip(lerp_palette(v["palette"], tint), 0.0, 1.0)
            # Shell sheen.  Deliberately WEAK and lifted toward the profile's own
            # light palette stop, never toward white: the first build lifted
            # toward white at 0.45 and every body rendered with a blown-out
            # glowing centre that read as part of the texture rather than as a
            # creature lying on it (PO, 2026-07-28).
            hi = smoothstep(0.68, 1.0, height) * v["gloss"] * 0.16
            top = np.asarray(v["palette"][2], np.float64) / 255.0
            lin = np.clip(lin + hi[..., None] * (top[None, None, :] - lin), 0.0, 1.0)

            hs = height * v["normal_amp"]
            gx = 0.5 * (np.roll(hs, -1, axis=1) - np.roll(hs, 1, axis=1))
            gy = 0.5 * (np.roll(hs, -1, axis=0) - np.roll(hs, 1, axis=0))
            nrm = np.stack([-gx, -gy, np.ones_like(height)], axis=-1)
            nrm /= np.linalg.norm(nrm, axis=-1, keepdims=True) + 1e-9
            rough = np.clip(rbase - rgloss * v["gloss"] * height
                            + 0.10 * (tint - 0.5), 0.05, 1.0)

            y0 = ident * CRAWLER_TILE
            x0 = frame * CRAWLER_TILE
            sl = (slice(y0, y0 + CRAWLER_TILE), slice(x0, x0 + CRAWLER_TILE))
            plane0[sl][..., :3] = srgb_encode(lin)
            plane0[sl][..., 3] = alpha
            plane1[sl][..., 0] = nrm[..., 0] * 0.5 + 0.5
            plane1[sl][..., 1] = nrm[..., 1] * 0.5 + 0.5
            plane1[sl][..., 2] = height
            plane1[sl][..., 3] = rough
    return plane0, plane1


def box_down(a):
    n = a.shape[0]
    return a.reshape(n // 2, 2, n // 2, 2, a.shape[2]).mean(axis=(1, 3))


def mip_chain(plane0, plane1):
    """Yield (mip, plane_index, uint8 RGBA[dim,dim,4]) with normals renormalized per mip."""
    p0, p1 = plane0.copy(), plane1.copy()
    for mip in range(MIPS):
        for pi, p in ((0, p0), (1, p1)):
            yield mip, pi, np.round(np.clip(p, 0, 1) * 255.0).astype(np.uint8)
        if mip < MIPS - 1:
            p0 = box_down(p0)
            p1d = box_down(p1)
            nx = p1d[..., 0] * 2 - 1
            ny = p1d[..., 1] * 2 - 1
            nz = np.sqrt(np.clip(1 - nx * nx - ny * ny, 0, 1))
            ln = np.sqrt(nx * nx + ny * ny + nz * nz) + 1e-9
            p1d[..., 0] = (nx / ln) * 0.5 + 0.5
            p1d[..., 1] = (ny / ln) * 0.5 + 0.5
            p1 = p1d


# ---------------------------------------------------------------------------
# Per-family descriptor: family id, output path, generator and its variants.
# ---------------------------------------------------------------------------
FAMILIES = [
    dict(family_id="mold", out_name="mold_v1.avsm", gen=gen_variant, variants=MOLD_VARIANTS,
         plane0_semantics="sRGB RGB albedo + linear mask A",
         plane1_semantics="linear normalXY(0..1) + height + roughness"),
    dict(family_id="wall_water", out_name="wall_water_v1.avsm", gen=gen_ww_variant, variants=WW_VARIANTS,
         plane0_semantics="sRGB restrained tint + linear droplet/film support mask A",
         plane1_semantics="linear micro-normalXY(0..1) + thickness/height + roughness/gloss"),
    dict(family_id="greenery", out_name="greenery_v1.avsm", gen=gen_green_variant,
         variants=GREEN_VARIANTS,
         plane0_semantics="sRGB restrained profile albedo + linear growth/shape mask A",
         plane1_semantics="linear micro-normalXY(0..1) + root/height/thickness + roughness"),
    dict(family_id="cracks", out_name="cracks_v1.avsm", gen=gen_crack_variant,
         variants=CRACK_VARIANTS,
         plane0_semantics="sRGB cavity/rim material response + linear crack/rim mask A",
         plane1_semantics="linear tangent micro-normalXY(0..1) + correlated depth/chip height + roughness"),
    dict(family_id="brick", out_name="brick_v1.avsm", gen=gen_brick_variant,
         variants=BRICK_VARIANTS,
         plane0_semantics="sRGB fired-clay material + linear face-wear/chip-susceptibility mask A",
         plane1_semantics="linear tangent micro-normalXY(0..1) + micro height detail + roughness"),
    dict(family_id="crawlers", out_name="crawlers_v1.avsm", gen=gen_crawler_variant,
         variants=CRAWLER_VARIANTS,
         plane0_semantics="ATLAS 4 identities x 4 gait frames; sRGB creature material + linear silhouette alpha A",
         plane1_semantics="linear tangent micro-normalXY(0..1) + body height + roughness"),
]


def build_family(fam):
    variants = fam["variants"]
    layers = len(variants)
    pbytes = payload_bytes(layers)
    fbytes = pbytes + HEADER_BYTES
    layers0, layers1, layer_records = [], [], []
    for v in variants:
        p0, p1 = fam["gen"](v)
        layers0.append(p0)
        layers1.append(p1)
        h0 = hashlib.sha256(np.round(np.clip(p0, 0, 1) * 255).astype(np.uint8).tobytes()).hexdigest()
        h1 = hashlib.sha256(np.round(np.clip(p1, 0, 1) * 255).astype(np.uint8).tobytes()).hexdigest()
        # Families declare only the parameters their own generator uses; the
        # recipe records exactly those, so a family with a different parameter
        # vocabulary (Cracks carries grain/rim/depth instead of a mask mode)
        # stays fully provenanced without inventing empty fields.
        recipe = dict(builder="build_avfx_surface_material_assets.py",
                      builder_version=BUILDER_VERSION, seed=v["seed"],
                      palette=v["palette"], normal_amp=v["normal_amp"],
                      roughness=v["rough"],
                      noise="periodic FFT fractal (seamless, aniso-capable)")
        # `color_beta`/`color_amt` were mandatory here, which silently assumed
        # every family colours itself the same way.  Brick does not: it mottles a
        # body field and adds soot/efflorescence instead, so those two keys join
        # the optional set and the recipe stays a record of what was actually
        # used rather than a fixed schema families must pretend to satisfy.
        for _k in ("mask_mode", "beta", "scale", "coverage", "edge", "breakup",
                   "speck", "grain", "rim", "depth", "color_beta", "color_amt",
                   "aggregate", "pit", "mottle", "mottle_beta", "soot", "efflor",
                   "height_amt",
                   # Crawlers: the creature's own construction vocabulary
                   "legs", "body", "waist", "leg_len", "leg_thick", "leg_splay",
                   "gait", "knee", "foot", "antenna", "antenna_thick", "gloss",
                   "elytra", "mixed", "kind", "wave_amp", "waves", "shell"):
            if _k in v:
                recipe[_k] = v[_k]
        if "ax" in v and "ay" in v:
            recipe["aniso"] = [v["ax"], v["ay"]]
        layer_records.append(dict(
            id=v["id"], source_kind="project_generated",
            generation_recipe=recipe,
            author="Q2PRO-X project (procedural)", spdx_license="CC0-1.0",
            project_generated_ownership=True, input_hashes=[],
            transformations=["srgb_encode(plane0.rgb)", "gradient-normal(plane1.rg)",
                             "box-mip + per-mip normal renormalize"],
            channel_semantics=dict(plane0=fam["plane0_semantics"], plane1=fam["plane1_semantics"]),
            base_mip_sha256=dict(plane0=h0, plane1=h1)))

    # assemble payload: for mip, for plane, for layer  -> tight RGBA8
    mip_bytes = {}
    for li in range(layers):
        for mip, pi, arr in mip_chain(layers0[li], layers1[li]):
            mip_bytes[(mip, pi, li)] = arr.tobytes()
    parts = []
    for mip in range(MIPS):
        for pi in range(PLANES):
            for li in range(layers):
                parts.append(mip_bytes[(mip, pi, li)])
    payload = b"".join(parts)
    assert len(payload) == pbytes, (fam["family_id"], len(payload), pbytes)
    payload_sha = hashlib.sha256(payload).digest()

    header = struct.pack("<4sIIIIIIIIIIQ32s44s", MAGIC, VERSION, HEADER_BYTES, N, N,
                         layers, MIPS, PLANES, 0, PLANE0_FORMAT, PLANE1_FORMAT,
                         pbytes, payload_sha, b"\x00" * 44)
    assert len(header) == HEADER_BYTES, len(header)
    blob = header + payload
    assert len(blob) == fbytes, (fam["family_id"], len(blob), fbytes)

    out_path = os.path.join(ASSET_DIR, fam["out_name"])
    os.makedirs(ASSET_DIR, exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(blob)
    blob_sha = hashlib.sha256(blob).hexdigest()

    fam_manifest = dict(
        family_id=fam["family_id"],
        output=dict(path="baseq2/q2pro-x/avfx/surface_materials/" + fam["out_name"],
                    file_bytes=fbytes, file_sha256=blob_sha,
                    payload_bytes=pbytes, payload_sha256=payload_sha.hex(),
                    header=dict(magic="Q2SM", version=VERSION, header_bytes=HEADER_BYTES,
                                width=N, height=N, layers=layers, mip_count=MIPS,
                                plane_count=PLANES, flags=0,
                                plane0_format=PLANE0_FORMAT, plane1_format=PLANE1_FORMAT)),
        layers=layer_records)
    print(f"wrote {out_path} ({len(blob)} bytes, sha256 {blob_sha[:16]}…) "
          f"{layers} distinct layers, {MIPS} mips, {PLANES} planes")
    return fam_manifest


def build():
    families = [build_family(fam) for fam in FAMILIES]
    manifest = dict(
        schema="avfx_surface_materials.manifest", schema_version=2,
        builder=dict(command="python tools/build_avfx_surface_material_assets.py",
                     builder_version=BUILDER_VERSION,
                     tool_versions=dict(python=sys.version.split()[0], numpy=np.__version__)),
        families=families)
    os.makedirs(os.path.dirname(MANIFEST), exist_ok=True)
    with open(MANIFEST, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
    print(f"wrote {MANIFEST} ({len(families)} families)")


if __name__ == "__main__":
    build()
