#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Deterministic builder for the Q2PRO-X 1.6 Player Contact Effects atlases.

Three project-generated RGBA PNG atlases (no network, fixed inputs and seeds —
the same bytes every time):

  blood_masks.png       4x4 grid of irregular blood / wound / stain masks
  impact_masks.png      4x4 grid of weapon impact marks: enum-ordered base
                        tiles plus authored explosive-family variants
  vapor_noise.png       2x2 grid of vapor residue and smoke noise

Explosive impact tiles have a stricter semantic packing contract:
    R = signed height, 0.5 is the intact receiver plane
    G = bounded micro / occlusion, 0.5 is neutral
    B = soot / roughness, 0.0 is neutral
    A = coverage
Every zero-alpha texel is exactly (0.5, 0.5, 0.0, 0.0) before quantization.

Production outputs default to baseq2/q2pro-x/data/contact_fx/.  `--output-dir`
exists only for isolated deterministic build/check staging.

Provenance: blood and vapor pixels are generated here from seeded noise and
closed-form shapes.  Explosive crater A/R channels are loaded without any
transform from per-slot semantic sidecars under tools/assets.  Production
builds never read the legacy beauty references or infer height from RGB.

Run: python tools/build_avfx_contact_assets.py [--check-only]
                                      [--output-dir PATH]
"""

import argparse
import hashlib
from io import BytesIO
import os
import sys
from dataclasses import dataclass

import numpy as np

try:
    from PIL import Image
except ImportError:  # pragma: no cover - environment guard
    print("AVFX CONTACT ASSETS: RED - Pillow is required", file=sys.stderr)
    raise SystemExit(1)

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(REPO, "baseq2", "q2pro-x", "data", "contact_fx")
IMPACT_SEMANTIC_DIR = os.path.join(REPO, "tools", "assets",
                                   "avfx_contact_craters", "semantic")

TILE = 256          # every atlas tile is 256x256
BLOOD_GRID = 4      # 4x4 -> 1024x1024
IMPACT_GRID = 4     # 4x4 -> 1024x1024
VAPOR_GRID = 2      # 2x2 -> 512x512
IMPACT_GUTTER = 24


# ---------------------------------------------------------------------------
# Deterministic noise helpers
# ---------------------------------------------------------------------------

def rng(seed):
    return np.random.default_rng(seed)


def value_noise(seed, size, cells):
    """Seamless-enough smooth value noise on a size x size grid."""
    r = rng(seed)
    grid = r.random((cells + 1, cells + 1)).astype(np.float64)
    grid[-1, :] = grid[0, :]
    grid[:, -1] = grid[:, 0]
    ys = np.linspace(0.0, cells, size, endpoint=False)
    xs = np.linspace(0.0, cells, size, endpoint=False)
    y0 = np.floor(ys).astype(int)
    x0 = np.floor(xs).astype(int)
    fy = (ys - y0)[:, None]
    fx = (xs - x0)[None, :]
    fy = fy * fy * (3.0 - 2.0 * fy)
    fx = fx * fx * (3.0 - 2.0 * fx)
    a = grid[np.ix_(y0, x0)]
    b = grid[np.ix_(y0, x0 + 1)]
    c = grid[np.ix_(y0 + 1, x0)]
    d = grid[np.ix_(y0 + 1, x0 + 1)]
    return (a * (1 - fx) * (1 - fy) + b * fx * (1 - fy)
            + c * (1 - fx) * fy + d * fx * fy)


def fbm(seed, size, cells, octaves=4):
    total = np.zeros((size, size))
    amp = 1.0
    norm = 0.0
    for o in range(octaves):
        total += amp * value_noise(seed + o * 977, size, cells * (2 ** o))
        norm += amp
        amp *= 0.5
    return total / norm


def radial(size):
    ax = np.linspace(-1.0, 1.0, size)
    yy, xx = np.meshgrid(ax, ax, indexing="ij")
    return np.sqrt(xx * xx + yy * yy), xx, yy


def smoothstep(edge0, edge1, x):
    t = np.clip((x - edge0) / (edge1 - edge0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def pack(mask, height, micro, rough):
    rgba = np.zeros(mask.shape + (4,), dtype=np.float64)
    rgba[..., 0] = np.clip(height, 0.0, 1.0)
    rgba[..., 1] = np.clip(micro, 0.0, 1.0)
    rgba[..., 2] = np.clip(rough, 0.0, 1.0)
    rgba[..., 3] = np.clip(mask, 0.0, 1.0)
    return rgba


# ---------------------------------------------------------------------------
# Blood tiles
# ---------------------------------------------------------------------------

def blood_tile(index):
    """One blood sheet mask.

    Sixteen tiles across four archetypes, because a single archetype - a round
    core with satellites - reads as the same stamp repeated across the floor no
    matter how it is scaled or rotated.  A real spatter is sometimes a pool,
    sometimes thrown and directional, sometimes a torn multi-lobe smear and
    sometimes little more than scatter.
    """
    size = TILE
    r, xx, yy = radial(size)
    rr = rng(2000 + index * 97)
    kind = index % 4
    n = fbm(1000 + index * 31, size, 3, 5)
    fine = fbm(1500 + index * 19, size, 11, 4)

    if kind == 0:
        # Pool: broad, slightly off-round, with a heavy body.
        edge = 0.58 + 0.34 * (n - 0.5)
        mask = smoothstep(edge + 0.14, edge - 0.14, r)
    elif kind == 1:
        # Thrown: a leading lobe with a tail of stretched droplets behind it.
        ang = rr.uniform(0.0, 2.0 * np.pi)
        dx, dy = np.cos(ang), np.sin(ang)
        along = xx * dx + yy * dy
        across = -xx * dy + yy * dx
        stretch = np.sqrt((along / 1.0) ** 2 + (across / 0.46) ** 2)
        edge = 0.52 + 0.30 * (n - 0.5)
        mask = smoothstep(edge + 0.16, edge - 0.18, stretch)
        head = np.sqrt((along - 0.30) ** 2 + across ** 2)
        mask = np.maximum(mask, smoothstep(0.30, 0.10, head))
        for _ in range(7):
            k = rr.uniform(-0.95, -0.25)
            off = rr.uniform(-0.18, 0.18)
            cx, cy = dx * k - dy * off, dy * k + dx * off
            rad = rr.uniform(0.03, 0.10)
            d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
            mask = np.maximum(mask, smoothstep(rad, rad * 0.35, d))
    elif kind == 2:
        # Torn smear: several overlapping lobes, no single centre.
        mask = np.zeros((size, size))
        for _ in range(4):
            cx, cy = rr.uniform(-0.34, 0.34, 2)
            rad = rr.uniform(0.28, 0.52)
            ell = rr.uniform(0.55, 1.6)
            ang = rr.uniform(0.0, np.pi)
            ax = (xx - cx) * np.cos(ang) + (yy - cy) * np.sin(ang)
            ay = -(xx - cx) * np.sin(ang) + (yy - cy) * np.cos(ang)
            d = np.sqrt((ax / ell) ** 2 + ay ** 2) / rad
            mask = np.maximum(mask, smoothstep(1.0 + 0.30 * (n - 0.5), 0.55, d))
    else:
        # Scatter: small core, many independent drops - what a glancing hit
        # actually leaves.
        edge = 0.30 + 0.20 * (n - 0.5)
        mask = smoothstep(edge + 0.12, edge - 0.14, r)
        for _ in range(16):
            cx, cy = rr.uniform(-0.92, 0.92, 2)
            rad = rr.uniform(0.025, 0.11)
            ell = rr.uniform(0.6, 1.8)
            d = np.sqrt(((xx - cx) / ell) ** 2 + (yy - cy) ** 2)
            mask = np.maximum(mask, smoothstep(rad, rad * 0.35, d))

    # Every archetype gets a few satellites and a torn boundary.
    for _ in range(3 + index % 5):
        cx, cy = rr.uniform(-0.9, 0.9, 2)
        rad = rr.uniform(0.03, 0.12)
        d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
        mask = np.maximum(mask, smoothstep(rad, rad * 0.4, d))
    mask *= 0.86 + 0.14 * fine
    mask = np.clip(mask, 0.0, 1.0) * smoothstep(1.02, 0.86, r)

    # r = body density: thick and dark in the middle, thin at the rim.
    height = np.clip(0.25 + 0.75 * fbm(3000 + index * 17, size, 6, 4), 0.0, 1.0)
    micro = fbm(4000 + index * 13, size, 10, 3)
    rough = 0.30 + 0.55 * fbm(5000 + index * 7, size, 5, 3)
    return pack(mask, height * (0.35 + 0.65 * mask), micro, rough)


# ---------------------------------------------------------------------------
# Impact tiles, one per r_avfx_contact_decal_style_t
# ---------------------------------------------------------------------------

def seg_distance(xx, yy, x0, y0, x1, y1):
    """Distance from every texel to one line segment, vectorised."""
    dx, dy = x1 - x0, y1 - y0
    l2 = dx * dx + dy * dy + 1e-9
    tt = np.clip(((xx - x0) * dx + (yy - y0) * dy) / l2, 0.0, 1.0)
    px, py = x0 + tt * dx, y0 + tt * dy
    return np.sqrt((xx - px) ** 2 + (yy - py) ** 2)


def crack_field(seed, xx, yy, count, start_r, end_r, width, jitter):
    """Cracks radiating from the impact point.

    A crack is what actually tells the eye that something hard was broken: a
    disc of soot alone reads as a sticker.  Each crack is a many-segment
    polyline with small per-segment angular jitter, thinning to nothing at its
    tip, and each may fork once - long straight sticks read as drawn-on legs,
    not as fracture.
    """
    rr = rng(seed)
    field = np.zeros(xx.shape)
    if count <= 0:
        return field

    def run(x0, y0, ang, radius, reach, w0, segments, depth):
        nonlocal field
        for s in range(segments):
            ang += rr.uniform(-jitter, jitter) * 0.45
            radius += reach * rr.uniform(0.55, 1.35)
            x1 = np.cos(ang) * radius
            y1 = np.sin(ang) * radius
            frac = s / float(segments)
            w = w0 * (1.0 - 0.85 * frac) * rr.uniform(0.8, 1.2)
            w = max(w, 0.0016)
            d = seg_distance(xx, yy, x0, y0, x1, y1)
            field = np.maximum(field, smoothstep(w, w * 0.1, d)
                               * (1.0 - 0.35 * frac))
            if depth and s == segments // 2 and rr.random() < 0.7:
                run(x1, y1, ang + rr.choice([-1.0, 1.0]) * rr.uniform(0.5, 1.0),
                    radius, reach * 0.7, w * 0.7, max(2, segments // 2), False)
            x0, y0 = x1, y1

    base = rr.uniform(0.0, 2.0 * np.pi)
    segments = 8
    for i in range(count):
        ang = base + (2.0 * np.pi * i) / count + rr.uniform(-0.30, 0.30)
        run(np.cos(ang) * start_r, np.sin(ang) * start_r, ang, start_r,
            (end_r - start_r) / segments, width, segments, True)
    return field


def spall_field(seed, xx, yy, count, ring_r, size_lo, size_hi):
    """Chips knocked out around the rim: irregular, never a ring of dots."""
    rr = rng(seed)
    field = np.zeros(xx.shape)
    for _ in range(count):
        ang = rr.uniform(0.0, 2.0 * np.pi)
        rad = ring_r * rr.uniform(0.75, 1.5)
        cx, cy = np.cos(ang) * rad, np.sin(ang) * rad
        s = rr.uniform(size_lo, size_hi)
        d = np.sqrt(((xx - cx) / s) ** 2 + ((yy - cy) / (s * rr.uniform(0.5, 1.4))) ** 2)
        field = np.maximum(field, smoothstep(1.0, 0.25, d))
    return field


def crater(seed, core_r, rim_r, cracks, crack_reach, soot=0.0,
           chips=0, stretch=1.0, warp=0.0):
    """One damage tile.

    alpha = coverage, r = DEPTH (0 at the bottom of the hole and inside the
    cracks, 1 on the raised chipped rim), g = micro detail, b = dust/roughness.
    The shader carves the surface from that depth field, so the art must be a
    height map and not a picture of a dark blob.
    """
    size = TILE
    r, xx, yy = radial(size)
    n = fbm(seed, size, 5, 4)
    fine = fbm(seed + 101, size, 17, 3)

    sx = xx / max(0.15, stretch)
    rs = np.sqrt(sx * sx + yy * yy)
    rs = rs / np.maximum(0.25, 1.0 + warp * (n - 0.5))

    hole = smoothstep(core_r, core_r * 0.25, rs)
    rim = np.clip(smoothstep(rim_r, core_r * 0.95, rs) - hole, 0.0, 1.0)
    cracks_f = crack_field(seed + 7, sx, yy, cracks, core_r * 0.9,
                           crack_reach, 0.0075, 0.85)
    chip_f = spall_field(seed + 23, sx, yy, chips, rim_r * 1.15,
                         0.03, 0.085) if chips else np.zeros((size, size))
    soot_f = (smoothstep(crack_reach * 1.25, crack_reach * 0.15, rs)
              * (0.55 + 0.45 * n) * soot)

    mask = np.clip(np.maximum.reduce([hole, rim * 0.95, cracks_f * 0.60,
                                      chip_f * 0.78, soot_f]), 0.0, 1.0)
    mask *= smoothstep(1.02, 0.84, r)

    # This is geometric height, not baked lighting.  Keep the broken rim
    # modest and let the shader derive one lit wall and one shadow wall from
    # the gradient.  Pre-baking a pale lip around every crack produced the
    # user's bright white plastic fringe on dark walls.
    height = 0.42 + 0.12 * fine
    height = height * (1.0 - soot_f * 0.45)
    height = height + rim * (0.20 + 0.12 * n) + chip_f * 0.10
    height = height - hole * 0.88 - cracks_f * 0.34
    height = np.clip(height, 0.0, 1.0)

    micro = fine
    rough = np.clip(0.35 + 0.45 * fine + 0.25 * rim, 0.0, 1.0)
    return pack(mask, height, micro, rough)


def impact_puncture(seed):
    return crater(seed, 0.11, 0.20, cracks=6, crack_reach=0.62,
                  soot=0.28, chips=5)


def impact_cluster(seed, pellets, spread, radius):
    """ONE pellet hole.

    The server sends a temp entity per pellet, so the pattern on the wall is
    made of separate marks and its spread is the real spread of the shot.  A
    pre-drawn pattern stamped at each pellet gave every shot the same dense
    cluster at every range.  `pellets` and `spread` now only shape how ragged a
    single hole is: a heavier pellet tears more.
    """
    return crater(seed, 0.10 + 0.02 * (pellets > 12), 0.19 + 0.04 * (pellets > 12),
                  cracks=5 if pellets <= 12 else 7,
                  crack_reach=0.58 + 0.10 * (pellets > 12),
                  soot=0.30, chips=4 + (2 if pellets > 12 else 0),
                  warp=0.30 + float(spread) * 0.2)


def impact_plasma(seed, scale):
    """Energy burn: a glazed core, a cooled rim and short heat cracks."""
    return crater(seed, 0.16 * scale, 0.34 * scale, cracks=5,
                  crack_reach=0.55 * scale, soot=0.55, chips=3, warp=0.35)


def impact_rail_groove(seed):
    """A long gouge with cracks running along its own axis."""
    return crater(seed, 0.14, 0.30, cracks=7, crack_reach=0.85, soot=0.40,
                  chips=6, stretch=2.6, warp=0.25)


@dataclass(frozen=True)
class ImpactFamilySpec:
    """Fail-closed production manifest for one explosive semantic slot.

    Coverage and height are independent, exact 256x256 sidecars. `lineage`
    records bootstrap provenance only; it does not claim an independently
    authored visual design.
    """

    slot: int
    name: str
    family: int
    lineage: str
    coverage_name: str
    coverage_sha256: str
    height_name: str
    height_sha256: str


IMPACT_FAMILY_SPECS = (
    ImpactFamilySpec(6, "granular_ejecta_bowl", 1, "legacy-family-1-bootstrap",
                     "slot_06_granular_ejecta_bowl_coverage.png",
                     "ec91a9cea460c441d835bf96a382f28996b9d70e23b4d08e1e57a8ec3900c9bc",
                     "slot_06_granular_ejecta_bowl_height.png",
                     "f1aad7bef31ee5e0a0961b893e9bb5180141a59a50bde06ca9ec82650e098629"),
    ImpactFamilySpec(7, "deep_jagged_masonry", 4, "legacy-family-4-bootstrap",
                     "slot_07_deep_jagged_masonry_coverage.png",
                     "2552579ff8934b15a6176e198337b131007a8afdcd3734878797ea5a84c82797",
                     "slot_07_deep_jagged_masonry_height.png",
                     "0cc627a778ed5125b00f62aa76edb70543b04a3a189dfb1a133c38f45294f492"),
    ImpactFamilySpec(8, "polygonal_bfg_breach", 5, "legacy-family-5-bootstrap",
                     "slot_08_polygonal_bfg_breach_coverage.png",
                     "849187108193542b711e1f5e1e16208f898f64707da6dc2166a564ca85b6dec3",
                     "slot_08_polygonal_bfg_breach_height.png",
                     "6877a56f2fb557fd30905943520f201a4ea9b18b7fdaabeab02301df715d1453"),
    ImpactFamilySpec(9, "brittle_surface_spall", 2, "legacy-family-2-bootstrap",
                     "slot_09_brittle_surface_spall_coverage.png",
                     "c4c4629b51bab0ee486fcfecaec62558cb593cc13a33562d5598a919add50c09",
                     "slot_09_brittle_surface_spall_height.png",
                     "b1401eb1412b8c0cbd2344c4428c496c3111a52115ead5d2ae8eee5de5700a28"),
    ImpactFamilySpec(10, "compact_punched_slab", 3, "legacy-family-3-bootstrap",
                     "slot_10_compact_punched_slab_coverage.png",
                     "23b2c962380768be484659ff46f5fc59e50767662d2e2a654337df99b0b33f59",
                     "slot_10_compact_punched_slab_height.png",
                     "bc858fe06770f17708b28643847409ad3c0e89e6ae9664961d968d513de3c16f"),
    ImpactFamilySpec(11, "compact_slab_rocket", 3, "legacy-family-3-bootstrap",
                     "slot_11_compact_slab_rocket_coverage.png",
                     "a9d19e9024e28fd9a6e9b5f9f76452596ec68e112a5f8a7c921cbc70e0d1d250",
                     "slot_11_compact_slab_rocket_height.png",
                     "9054bd0e5e785673873007f1f2b840517b3298d7895d6e08a532248ff05de5ac"),
    ImpactFamilySpec(12, "granular_bowl_rocket", 1, "legacy-family-1-bootstrap",
                     "slot_12_granular_bowl_rocket_coverage.png",
                     "da4f0991e0daf9cc9681a74cf3b8e50f84ea1ef884adf182faae216f4222be07",
                     "slot_12_granular_bowl_rocket_height.png",
                     "17a74cafd0abc53d8d6f6b0e334fffd03a65c4257b15bdd6b759eba47417e8fc"),
    ImpactFamilySpec(13, "eroded_bfg_breach", 6, "legacy-family-6-bootstrap",
                     "slot_13_eroded_bfg_breach_coverage.png",
                     "d8b4eb7ea9cd45067a06619f76ea9bfd995813da624b97882cad4898f78d9dbf",
                     "slot_13_eroded_bfg_breach_height.png",
                     "b215b0381c7bc8534296f1990e1429c0a2f3afadd199aaa76dfef7fd033dcbc2"),
    ImpactFamilySpec(14, "eroded_bfg_breach_split", 6, "legacy-family-6-bootstrap",
                     "slot_14_eroded_bfg_breach_split_coverage.png",
                     "da7109d5b304ac4dadd271c23c9e29f2429f586b94bd124b4658107db7b3bd50",
                     "slot_14_eroded_bfg_breach_split_height.png",
                     "5844645a5c02c1d3abe9cc4d73bb5787281a99e8527e0c3dcfc8efd90f26b921"),
)

IMPACT_SPEC_BY_SLOT = {spec.slot: spec for spec in IMPACT_FAMILY_SPECS}
IMPACT_HEIGHT_NEUTRAL_U16 = 32768


def _pack_impact(coverage, height, micro, soot):
    """Pack one impact tile with an exact neutral zero-alpha exterior."""
    coverage = np.clip(coverage, 0.0, 1.0)
    coverage[coverage <= (0.5 / 255.0)] = 0.0
    rgba = np.empty(coverage.shape + (4,), dtype=np.float64)
    rgba[..., 0] = 0.5
    rgba[..., 1] = 0.5
    rgba[..., 2] = 0.0
    rgba[..., 3] = coverage
    inside = coverage > 0.0
    rgba[..., 0][inside] = np.clip(height[inside], 0.0, 1.0)
    rgba[..., 1][inside] = np.clip(micro[inside], 0.28, 0.72)
    rgba[..., 2][inside] = np.clip(soot[inside], 0.0, 0.72)
    return rgba


def _read_verified_semantic_payload(name, expected_sha256, label):
    if (not isinstance(name, str) or not name or os.path.isabs(name)
            or os.path.basename(name) != name or name in (".", "..")):
        raise ValueError(f"invalid crater semantic {label} name: {name!r}")
    semantic_root = os.path.realpath(IMPACT_SEMANTIC_DIR)
    path = os.path.realpath(os.path.join(semantic_root, name))
    if os.path.dirname(path) != semantic_root:
        raise ValueError(f"crater semantic {label} escapes semantic root: {name}")
    if not os.path.isfile(path):
        raise ValueError(f"missing crater semantic {label}: {path}")
    with open(path, "rb") as semantic_file:
        payload = semantic_file.read()
    digest = hashlib.sha256(payload).hexdigest()
    if digest != expected_sha256:
        raise ValueError(f"crater semantic {label} hash mismatch: "
                         f"{name}: {digest}")
    return payload


def read_impact_semantic_sidecars(spec):
    """Load exact production A/R sources and enforce their disk contract."""
    coverage_payload = _read_verified_semantic_payload(
        spec.coverage_name, spec.coverage_sha256, "coverage")
    height_payload = _read_verified_semantic_payload(
        spec.height_name, spec.height_sha256, "height")

    with Image.open(BytesIO(coverage_payload)) as coverage_image:
        coverage_image.load()
        if coverage_image.size != (TILE, TILE) or coverage_image.mode != "L":
            raise ValueError(f"slot {spec.slot}: coverage must be exact "
                             f"{TILE}x{TILE} L8, got "
                             f"{coverage_image.size} {coverage_image.mode}")
        coverage_u8 = np.array(coverage_image, dtype=np.uint8, copy=True)

    with Image.open(BytesIO(height_payload)) as height_image:
        height_image.load()
        if height_image.size != (TILE, TILE) or height_image.mode != "I;16":
            raise ValueError(f"slot {spec.slot}: height must be exact "
                             f"{TILE}x{TILE} L16, got "
                             f"{height_image.size} {height_image.mode}")
        height_u16 = np.array(height_image, dtype=np.uint16, copy=True)

    if not np.any(coverage_u8):
        raise ValueError(f"slot {spec.slot}: empty semantic coverage")
    border = np.zeros((TILE, TILE), dtype=bool)
    border[:IMPACT_GUTTER, :] = True
    border[-IMPACT_GUTTER:, :] = True
    border[:, :IMPACT_GUTTER] = True
    border[:, -IMPACT_GUTTER:] = True
    if np.any(coverage_u8[border]):
        raise ValueError(f"slot {spec.slot}: semantic coverage enters the "
                         f"{IMPACT_GUTTER}px safety border")
    if np.any(height_u16[coverage_u8 == 0] != IMPACT_HEIGHT_NEUTRAL_U16):
        raise ValueError(f"slot {spec.slot}: zero-coverage height is not neutral")
    return coverage_u8, height_u16


def height_u16_to_runtime_u8(height_u16):
    """One declared U16-to-R8 quantizer; no tone mapping or inferred depth."""
    wide = np.asarray(height_u16, dtype=np.uint32)
    return ((wide * 255 + 32767) // 65535).astype(np.uint8)


def _impact_service_channels(coverage_u8, height_u8):
    """Derive bounded G/B only; this function has no write access to A/R."""
    covered = coverage_u8 > 0
    height = height_u8.astype(np.float64) / 255.0
    padded = np.pad(height, 1, mode="edge")
    local_mean = (
        padded[1:-1, 1:-1] + padded[:-2, 1:-1]
        + padded[2:, 1:-1] + padded[1:-1, :-2]
        + padded[1:-1, 2:]
    ) / 5.0
    local_detail = height - local_mean
    micro = np.clip(0.5 + local_detail * 0.70, 0.32, 0.68)
    recession = np.clip((0.5 - height) * 2.0, 0.0, 1.0)
    soot = np.clip(0.025 + recession * 0.14
                   + np.abs(local_detail) * 0.18, 0.0, 0.30)
    micro[~covered] = 0.5
    soot[~covered] = 0.0
    return micro, soot


def load_impact_semantic_source(spec):
    """Decode immutable sidecars without RGB inference, resize or rotation."""
    coverage_u8, height_u16 = read_impact_semantic_sidecars(spec)
    height_u8 = height_u16_to_runtime_u8(height_u16)
    micro, soot = _impact_service_channels(coverage_u8, height_u8)
    coverage = coverage_u8.astype(np.float64) / 255.0
    height = height_u8.astype(np.float64) / 255.0
    return coverage, height, micro, soot


def build_impact_family(spec):
    """Pack exact sidecar A/R plus deterministic service-only G/B."""
    coverage, height, micro, soot = load_impact_semantic_source(spec)
    return _pack_impact(coverage, height, micro, soot)


# The first R_AVFX_CONTACT_DECAL_COUNT entries MUST match the enum order in
# inc/refresh/refresh.h.  Remaining slots are seed-selected family variants.
IMPACT_TILES = [
    ("puncture",       lambda: impact_puncture(6100)),
    ("cluster",        lambda: impact_cluster(6200, 9, 0.30, 0.075)),
    ("cluster_heavy",  lambda: impact_cluster(6300, 16, 0.40, 0.095)),
    ("plasma",         lambda: impact_plasma(6400, 1.0)),
    ("plasma_pock",    lambda: impact_plasma(6500, 0.62)),
    ("rail_groove",    lambda: impact_rail_groove(6600)),
    ("blast_soot",     lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[6])),
    ("scorch",         lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[7])),
    ("energy_scorch",  lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[8])),
    # Spare cells are independent per-slot semantic files. Some retain a shared
    # bootstrap lineage, recorded honestly in IMPACT_FAMILY_SPECS; runtime
    # selection does not imply independently authored visual designs.
    ("blast_soot_v2",  lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[9])),
    ("blast_soot_v3",  lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[10])),
    ("scorch_v2",      lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[11])),
    ("scorch_v3",      lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[12])),
    ("energy_scorch_v2", lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[13])),
    ("energy_scorch_v3", lambda: build_impact_family(IMPACT_SPEC_BY_SLOT[14])),
]


# ---------------------------------------------------------------------------
# Vapor tiles
# ---------------------------------------------------------------------------

def vapor_tile(index):
    size = TILE
    r, _, _ = radial(size)
    n = fbm(7100 + index * 53, size, 3, 5)
    m = fbm(7200 + index * 29, size, 7, 4)
    edge = 0.72 + 0.26 * (n - 0.5)
    mask = smoothstep(edge + 0.24, edge - 0.34, r) * (0.55 + 0.55 * m)
    mask = np.clip(mask, 0.0, 1.0) * smoothstep(1.02, 0.80, r)
    return pack(mask, 0.35 + 0.6 * m, n, 0.6 + 0.3 * m)


# ---------------------------------------------------------------------------
# Assembly
# ---------------------------------------------------------------------------

def assemble(tiles, grid):
    size = TILE * grid
    atlas = np.zeros((size, size, 4), dtype=np.float64)
    for i, tile in enumerate(tiles):
        gx = i % grid
        gy = i // grid
        atlas[gy * TILE:(gy + 1) * TILE, gx * TILE:(gx + 1) * TILE] = tile
    return (np.clip(atlas, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)


def write_png(path, data):
    img = Image.fromarray(data, mode="RGBA")
    img.save(path, format="PNG", optimize=True)


def _impact_semantic_metrics(spec, tile):
    """Check packed A/R against immutable sidecar bytes."""
    if tile.shape != (TILE, TILE, 4) or not np.isfinite(tile).all():
        raise ValueError(f"slot {spec.slot}: invalid tile shape/data")
    coverage_u8, height_u16 = read_impact_semantic_sidecars(spec)
    expected_height_u8 = height_u16_to_runtime_u8(height_u16)
    tile_u8 = (np.clip(tile, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)
    alpha = tile[..., 3]
    covered = coverage_u8 > 0
    outside = ~covered
    neutral = np.array([0.5, 0.5, 0.0])
    outside_error = (float(np.max(np.abs(tile[..., :3][outside] - neutral)))
                     if np.any(outside) else 1.0)

    border = np.zeros(alpha.shape, dtype=bool)
    border[:IMPACT_GUTTER, :] = True
    border[-IMPACT_GUTTER:, :] = True
    border[:, :IMPACT_GUTTER] = True
    border[:, -IMPACT_GUTTER:] = True
    alpha_error = int(np.max(np.abs(
        tile_u8[..., 3].astype(np.int16) - coverage_u8.astype(np.int16))))
    height_error = int(np.max(np.abs(
        tile_u8[..., 0].astype(np.int16)
        - expected_height_u8.astype(np.int16))))
    heights = tile[..., 0][covered]
    channel_g = tile[..., 1][covered]
    channel_b = tile[..., 2][covered]
    return {
        "outside_error": outside_error,
        "gutter_alpha": float(np.max(alpha[border])),
        "alpha_error": alpha_error,
        "height_error": height_error,
        "height_min": float(np.min(heights)) if heights.size else 0.5,
        "height_max": float(np.max(heights)) if heights.size else 0.5,
        "g_min": float(np.min(channel_g)) if channel_g.size else 0.0,
        "g_max": float(np.max(channel_g)) if channel_g.size else 1.0,
        "b_max": float(np.max(channel_b)) if channel_b.size else 1.0,
        "coverage": float(np.mean(covered)),
    }


def validate_impact_families():
    """Fail closed on manifest/sidecar drift and any packed A/R mutation."""
    failures = []
    metrics = []
    expected_slots = list(range(6, 15))
    actual_slots = [spec.slot for spec in IMPACT_FAMILY_SPECS]
    if actual_slots != expected_slots:
        failures.append(f"explosive slots are {actual_slots}, expected "
                        f"{expected_slots}")
    if {spec.family for spec in IMPACT_FAMILY_SPECS} != set(range(1, 7)):
        failures.append("slots 6..14 do not cover all six crater families")
    weapon_family_sets = {
        "grenade": {IMPACT_SPEC_BY_SLOT[slot].family for slot in (6, 9, 10)},
        "rocket": {IMPACT_SPEC_BY_SLOT[slot].family for slot in (7, 11, 12)},
        "bfg": {IMPACT_SPEC_BY_SLOT[slot].family for slot in (8, 13, 14)},
    }
    expected_weapon_families = {
        "grenade": {1, 2, 3}, "rocket": {1, 3, 4}, "bfg": {5, 6},
    }
    for weapon, expected in expected_weapon_families.items():
        if weapon_family_sets[weapon] != expected:
            failures.append(f"{weapon} topology families are "
                            f"{sorted(weapon_family_sets[weapon])}, expected "
                            f"{sorted(expected)}")

    coverage_names = set()
    height_names = set()
    for spec in IMPACT_FAMILY_SPECS:
        if spec.coverage_name in coverage_names:
            failures.append(f"slot {spec.slot}: duplicate coverage sidecar name")
        if spec.height_name in height_names:
            failures.append(f"slot {spec.slot}: duplicate height sidecar name")
        coverage_names.add(spec.coverage_name)
        height_names.add(spec.height_name)
        for label, digest in (("coverage", spec.coverage_sha256),
                              ("height", spec.height_sha256)):
            if len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
                failures.append(f"slot {spec.slot}: invalid {label} SHA-256")

        tile_a = build_impact_family(spec)
        tile_b = build_impact_family(spec)
        if not np.array_equal(tile_a, tile_b):
            failures.append(f"slot {spec.slot}: nondeterministic family build")
        metric = _impact_semantic_metrics(spec, tile_a)
        metrics.append((spec, metric))

        if metric["outside_error"] > 1e-12:
            failures.append(f"slot {spec.slot}: zero-alpha RGB is not neutral")
        if metric["gutter_alpha"] > 1e-12:
            failures.append(f"slot {spec.slot}: {IMPACT_GUTTER}px gutter is not empty")
        if metric["alpha_error"] != 0 or metric["height_error"] != 0:
            failures.append(f"slot {spec.slot}: packed A/R changed sidecar bytes "
                            f"({metric['alpha_error']}/"
                            f"{metric['height_error']})")
        if metric["g_min"] < 0.28 or metric["g_max"] > 0.72:
            failures.append(f"slot {spec.slot}: G micro/occlusion is unbounded")
        if metric["b_max"] > 0.72:
            failures.append(f"slot {spec.slot}: B soot/roughness is unbounded")
    return failures, metrics

def build():
    blood = [blood_tile(i) for i in range(BLOOD_GRID * BLOOD_GRID)]
    impacts = [fn() for _, fn in IMPACT_TILES]
    # Unused atlas slots stay fully transparent: a style id that does not exist
    # can never accidentally sample another style's art.
    blank = np.zeros((TILE, TILE, 4), dtype=np.float64)
    blank[..., 0] = 0.5
    blank[..., 1] = 0.5
    while len(impacts) < IMPACT_GRID * IMPACT_GRID:
        impacts.append(blank)
    vapors = [vapor_tile(i) for i in range(VAPOR_GRID * VAPOR_GRID)]

    return {
        "blood_masks.png": assemble(blood, BLOOD_GRID),
        "impact_masks.png": assemble(impacts, IMPACT_GRID),
        "vapor_noise.png": assemble(vapors, VAPOR_GRID),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check-only", action="store_true",
                        help="validate semantic gates and compare output bytes")
    parser.add_argument("--output-dir", default=OUT_DIR,
                        help="output/verification directory (default: runtime assets)")
    args = parser.parse_args()
    check_only = args.check_only
    output_dir = os.path.abspath(args.output_dir)
    if not check_only:
        os.makedirs(output_dir, exist_ok=True)

    try:
        semantic_failures, semantic_metrics = validate_impact_families()
    except (OSError, ValueError) as error:
        print(f"AVFX CONTACT ASSETS: RED - {error}")
        return 1
    for spec, metric in semantic_metrics:
        print(f"  impact[{spec.slot:02d}] family={spec.family} "
              f"lineage={spec.lineage} "
              f"depth={metric['height_min']:.3f}.."
              f"{metric['height_max']:.3f} "
              f"coverage={metric['coverage']:.3f}")
    if semantic_failures:
        for failure in semantic_failures:
            print(f"AVFX CONTACT ASSETS: RED - {failure}")
        print("AVFX CONTACT ASSETS: RED")
        return 1

    atlases = build()
    failures = 0

    for name, data in atlases.items():
        path = os.path.join(output_dir, name)
        if check_only:
            if not os.path.exists(path):
                print(f"AVFX CONTACT ASSETS: RED - missing {name}")
                failures += 1
                continue
            existing = np.array(Image.open(path).convert("RGBA"))
            if existing.shape != data.shape or not np.array_equal(existing, data):
                print(f"AVFX CONTACT ASSETS: RED - {name} is not the "
                      f"deterministic build output")
                failures += 1
            else:
                print(f"  {name:<24} {existing.shape[1]}x{existing.shape[0]} OK")
            continue
        write_png(path, data)
        with open(path, "rb") as fh:
            digest = hashlib.sha256(fh.read()).hexdigest()
        print(f"  {name:<24} {data.shape[1]}x{data.shape[0]} "
              f"sha256={digest}")

    if check_only:
        if failures:
            print("AVFX CONTACT ASSETS: RED")
            return 1
        print("AVFX CONTACT ASSETS: GREEN")
        return 0
    print(f"AVFX CONTACT ASSETS: wrote {len(atlases)} atlases to {output_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
