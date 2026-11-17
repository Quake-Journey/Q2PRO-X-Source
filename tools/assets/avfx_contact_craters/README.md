# AVFX contact crater semantic assets

The six `family_*.png` files in this directory are legacy beauty references and
provenance inputs for the one-time migration tool only. Production build,
check and deploy paths do not read them. They contain baked RGB colour and
lighting, so they are not signed-height sources.

Production inputs live under `semantic/`. Every explosive slot 6..14 owns two
separate, exact 256x256 files:

- `*_coverage.png`: PNG `L`, one authoritative runtime A byte per texel;
- `*_height.png`: PNG `I;16`, one authoritative unsigned signed-height value
  per texel, where 32768 is the intact receiver plane.

Their names and SHA-256 digests are explicit fields of
`IMPACT_FAMILY_SPECS` in `tools/build_avfx_contact_assets.py`. Missing files,
wrong dimensions/modes, a hash mismatch, non-neutral height outside coverage,
coverage entering the 24-pixel safety border, or a sidecar name escaping the
`semantic/` directory are production errors. Each PNG is decoded from the same
in-memory payload whose SHA-256 was verified. The builder performs no crop,
resize, rotation, luma analysis or RGB-to-height conversion. Runtime A is the
exact L8 sidecar byte. Runtime R is the single declared quantization of L16:

```
R8 = (height16 * 255 + 32767) // 65535
```

G/B are bounded deterministic service channels derived after A/R have been
loaded; they cannot modify A/R.

| Family | File | SHA-256 |
| --- | --- | --- |
| 1 granular ejecta bowl | `family_1_granular_ejecta_bowl.png` | `57379610d09d420d7bcb7f5665a286e18ab211839d910b44336c8963e5c8b808` |
| 2 brittle surface spall | `family_2_brittle_surface_spall.png` | `1da7c39e4ea1e00ca5c3ea4b871cc6894caeb60248f8d28af190b1e920987cc1` |
| 3 compact punched slab | `family_3_compact_punched_slab.png` | `0ae00fe278a379e0b417e89d2c5e183741e8cbf64c117c5b9a154d8303dc8053` |
| 4 deep jagged masonry | `family_4_deep_jagged_masonry.png` | `9631577fbf0c3fa4dd6925d09364d012ac11ec474534d86d850bf46efb4a2335` |
| 5 polygonal BFG breach | `family_5_polygonal_bfg_breach.png` | `bfd9bd2e1bf340efdf7f25d6dd6f01307fa433a7f8192fd50077c9d93068be19` |
| 6 eroded BFG breach | `family_6_eroded_bfg_breach.png` | `69ccbaeb0695a005f46bf13377fbee443a11d045b80845dff39572f919174350` |

The legacy beauty files remain byte-for-byte hashed provenance. Current
semantic sidecars were mechanically frozen from the last legacy transform by:

```
python -B tools/bootstrap_avfx_crater_semantics.py --write
```

That script is deliberately separate, defaults to a read-only dry run, refuses
to overwrite without `--force`, and labels its output as bootstrap data rather
than artist-authored geometry. It is not imported or invoked by production
build/check/deploy. Slots 6/12, 10/11 and 13/14 retain shared legacy family
lineage; separate sidecar files and runtime selection do not imply independently
authored visual designs.

The 4x4 runtime atlas is currently sampled without hardware mipmaps because
coarse 2-D atlas mips would blend neighbouring slots. The independent byte
contract is:

```
python -B tools/check_pce_crater_reference_contract.py
python -B tools/build_avfx_contact_assets.py --check-only
```
