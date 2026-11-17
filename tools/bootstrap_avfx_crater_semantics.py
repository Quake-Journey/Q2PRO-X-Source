#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ONE-TIME migration of legacy crater beauty references to semantic sidecars.

This tool mechanically freezes the legacy 2026-08-28 alpha/luminance
conversion into exact 256x256 coverage (L8) and height (L16) PNG files.  Its
output is bootstrap data, NOT artist-authored geometry.  Production build,
check and deploy paths must never import or invoke this module.

The default invocation is read-only and only reports the bytes it would write.
Creating files requires the explicit ``--write`` switch. Existing files are
never overwritten unless ``--force`` is also supplied.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
from io import BytesIO
from pathlib import Path

import numpy as np
from PIL import Image


ROOT = Path(__file__).resolve().parents[1]
SOURCE_DIR = ROOT / "tools" / "assets" / "avfx_contact_craters"
DEFAULT_OUTPUT_DIR = SOURCE_DIR / "semantic"
TILE = 256
GUTTER = 24


@dataclass(frozen=True)
class BootstrapSpec:
    slot: int
    name: str
    family: int
    source_name: str
    source_sha256: str
    aspect: float
    rotation: float
    depth: float


# Historical inputs copied from the final legacy procedural/reference bridge.
# They deliberately live only in this migration tool.
BOOTSTRAP_SPECS = (
    BootstrapSpec(6, "granular_ejecta_bowl", 1,
                  "family_1_granular_ejecta_bowl.png",
                  "57379610d09d420d7bcb7f5665a286e18ab211839d910b44336c8963e5c8b808",
                  1.08, 0.18, 0.62),
    BootstrapSpec(7, "deep_jagged_masonry", 4,
                  "family_4_deep_jagged_masonry.png",
                  "9631577fbf0c3fa4dd6925d09364d012ac11ec474534d86d850bf46efb4a2335",
                  1.14, -0.31, 0.84),
    BootstrapSpec(8, "polygonal_bfg_breach", 5,
                  "family_5_polygonal_bfg_breach.png",
                  "bfd9bd2e1bf340efdf7f25d6dd6f01307fa433a7f8192fd50077c9d93068be19",
                  1.10, 0.11, 1.00),
    BootstrapSpec(9, "brittle_surface_spall", 2,
                  "family_2_brittle_surface_spall.png",
                  "1da7c39e4ea1e00ca5c3ea4b871cc6894caeb60248f8d28af190b1e920987cc1",
                  1.24, 0.56, 0.58),
    BootstrapSpec(10, "compact_punched_slab", 3,
                  "family_3_compact_punched_slab.png",
                  "0ae00fe278a379e0b417e89d2c5e183741e8cbf64c117c5b9a154d8303dc8053",
                  0.94, -0.52, 0.66),
    BootstrapSpec(11, "compact_slab_rocket", 3,
                  "family_3_compact_punched_slab.png",
                  "0ae00fe278a379e0b417e89d2c5e183741e8cbf64c117c5b9a154d8303dc8053",
                  1.30, 0.74, 0.80),
    BootstrapSpec(12, "granular_bowl_rocket", 1,
                  "family_1_granular_ejecta_bowl.png",
                  "57379610d09d420d7bcb7f5665a286e18ab211839d910b44336c8963e5c8b808",
                  0.90, 0.39, 0.86),
    BootstrapSpec(13, "eroded_bfg_breach", 6,
                  "family_6_eroded_bfg_breach.png",
                  "69ccbaeb0695a005f46bf13377fbee443a11d045b80845dff39572f919174350",
                  1.28, -0.17, 0.98),
    BootstrapSpec(14, "eroded_bfg_breach_split", 6,
                  "family_6_eroded_bfg_breach.png",
                  "69ccbaeb0695a005f46bf13377fbee443a11d045b80845dff39572f919174350",
                  0.86, 0.68, 0.96),
)


def smoothstep(edge0: float, edge1: float, value: np.ndarray) -> np.ndarray:
    t = np.clip((value - edge0) / (edge1 - edge0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def verify_source(spec: BootstrapSpec) -> Path:
    path = SOURCE_DIR / spec.source_name
    if not path.is_file():
        raise RuntimeError(f"missing legacy source: {path}")
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != spec.source_sha256:
        raise RuntimeError(
            f"legacy source hash mismatch: {spec.source_name}: {digest}")
    return path


def transform_fields(spec: BootstrapSpec,
                     fields: tuple[np.ndarray, ...]) -> list[np.ndarray]:
    family_span = {1: 174, 2: 164, 3: 158, 4: 190, 5: 204, 6: 202}[spec.family]
    height, width = fields[0].shape
    aspect_x = np.sqrt(spec.aspect)
    aspect_y = 1.0 / aspect_x
    ca, sa = abs(np.cos(spec.rotation)), abs(np.sin(spec.rotation))
    shaped_w = width * aspect_x
    shaped_h = height * aspect_y
    rotated_w = shaped_w * ca + shaped_h * sa
    rotated_h = shaped_w * sa + shaped_h * ca
    scale = family_span / max(rotated_w, rotated_h, 1.0)
    target_w = max(1, int(round(shaped_w * scale)))
    target_h = max(1, int(round(shaped_h * scale)))

    result: list[np.ndarray] = []
    for field in fields:
        image = Image.fromarray(np.asarray(field, dtype=np.float32), mode="F")
        image = image.resize((target_w, target_h), Image.Resampling.LANCZOS)
        image = image.rotate(np.degrees(spec.rotation),
                             resample=Image.Resampling.BICUBIC,
                             expand=True, fillcolor=0.0)
        if image.width > TILE - 2 * GUTTER or image.height > TILE - 2 * GUTTER:
            raise RuntimeError(
                f"slot {spec.slot}: legacy transform exceeds {GUTTER}px gutter")
        canvas = np.zeros((TILE, TILE), dtype=np.float64)
        x0 = (TILE - image.width) // 2
        y0 = (TILE - image.height) // 2
        canvas[y0:y0 + image.height, x0:x0 + image.width] = np.asarray(
            image, dtype=np.float64)
        result.append(canvas)
    return result


def freeze_legacy_semantics(spec: BootstrapSpec) -> tuple[np.ndarray, np.ndarray]:
    source = Image.open(verify_source(spec)).convert("RGBA")
    data = np.asarray(source, dtype=np.float64) / 255.0
    alpha = data[..., 3]
    visible = alpha > 0.0
    if not np.any(visible):
        raise RuntimeError(f"empty legacy source: {spec.source_name}")
    ys, xs = np.nonzero(visible)
    y0, y1 = int(ys.min()), int(ys.max()) + 1
    x0, x1 = int(xs.min()), int(xs.max()) + 1
    alpha = alpha[y0:y1, x0:x1]
    srgb = data[y0:y1, x0:x1, :3]

    linear = np.where(srgb <= 0.04045, srgb / 12.92,
                      np.power((srgb + 0.055) / 1.055, 2.4))
    luma = (linear[..., 0] * 0.2126 + linear[..., 1] * 0.7152
            + linear[..., 2] * 0.0722)
    sample = luma[alpha >= (16.0 / 255.0)]
    if sample.size < 64:
        raise RuntimeError(f"slot {spec.slot}: too little legacy support")
    lo, split_luma, hi = np.quantile(sample, (0.04, 0.58, 0.97))
    if hi - lo < 1.0e-4:
        raise RuntimeError(f"slot {spec.slot}: no legacy luminance range")
    tone = np.clip((luma - lo) / (hi - lo), 0.0, 1.0)
    split = float(np.clip((split_luma - lo) / (hi - lo), 0.35, 0.72))
    deep_floor = float(np.clip(0.34 - 0.24 * spec.depth, 0.075, 0.22))
    raised_peak = float(np.clip(0.58 + 0.10 * spec.depth, 0.60, 0.70))
    lower = np.power(np.clip(tone / max(split, 1.0e-5), 0.0, 1.0), 0.82)
    upper = np.power(np.clip((tone - split) / max(1.0 - split, 1.0e-5),
                             0.0, 1.0), 1.20)
    height = np.where(tone <= split,
                      deep_floor + (0.5 - deep_floor) * lower,
                      0.5 + (raised_peak - 0.5) * upper)
    height = 0.5 + (height - 0.5) * smoothstep(0.01, 0.30, alpha)

    transformed_alpha, transformed_delta = transform_fields(
        spec, (alpha, alpha * (height - 0.5)))
    coverage = np.clip(transformed_alpha, 0.0, 1.0)
    covered = coverage > (0.5 / 255.0)
    transformed_height = np.full((TILE, TILE), 0.5, dtype=np.float64)
    transformed_height[covered] = 0.5 + (
        transformed_delta[covered] / np.maximum(coverage[covered], 1.0e-6))
    transformed_height = np.clip(transformed_height, deep_floor, raised_peak)
    coverage[~covered] = 0.0

    coverage_u8 = np.uint8(np.clip(coverage, 0.0, 1.0) * 255.0 + 0.5)
    height_u16 = np.uint16(
        np.clip(transformed_height, 0.0, 1.0) * 65535.0 + 0.5)
    height_u16[coverage_u8 == 0] = np.uint16(32768)
    return coverage_u8, height_u16


def png_bytes(array: np.ndarray, mode: str) -> bytes:
    stream = BytesIO()
    image = Image.fromarray(array)
    if image.mode != mode:
        raise RuntimeError(f"unexpected bootstrap image mode {image.mode}, expected {mode}")
    image.save(stream, format="PNG", optimize=False, compress_level=9)
    return stream.getvalue()


def output_names(spec: BootstrapSpec) -> tuple[str, str]:
    stem = f"slot_{spec.slot:02d}_{spec.name}"
    return f"{stem}_coverage.png", f"{stem}_height.png"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, default=DEFAULT_OUTPUT_DIR)
    parser.add_argument("--write", action="store_true",
                        help="write the generated bootstrap sidecars")
    parser.add_argument("--force", action="store_true",
                        help="allow replacement of existing sidecars; requires --write")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    if args.force and not args.write:
        raise SystemExit("--force requires --write")
    output_dir = args.output_dir.resolve()
    products: list[tuple[Path, bytes]] = []
    for spec in BOOTSTRAP_SPECS:
        coverage, height = freeze_legacy_semantics(spec)
        coverage_name, height_name = output_names(spec)
        products.append((output_dir / coverage_name,
                         png_bytes(coverage, "L")))
        products.append((output_dir / height_name,
                         png_bytes(height, "I;16")))

    if args.write:
        output_dir.mkdir(parents=True, exist_ok=True)
        existing = [path for path, _ in products if path.exists()]
        if existing and not args.force:
            joined = "\n  ".join(str(path) for path in existing)
            raise SystemExit(f"refusing to overwrite existing sidecars:\n  {joined}")
        for path, payload in products:
            path.write_bytes(payload)

    action = "WROTE" if args.write else "DRY-RUN"
    for path, payload in products:
        print(f"{action} {path.name} sha256={hashlib.sha256(payload).hexdigest()}")
    print("BOOTSTRAP OUTPUT IS MECHANICALLY MIGRATED, NOT ARTIST-AUTHORED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
