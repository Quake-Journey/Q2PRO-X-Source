# Third-party components

Q2PRO-X is based on Q2PRO and the Quake II GPL source release; the project is
GPL-2.0 (`LICENSE`). Upstream copyright headers in `src/` and `inc/` are kept.

## Built from source by Meson (pinned wraps in `subprojects/`)

| Component | Version | Licence | Pin |
|---|---|---|---|
| zlib-ng (zlib-compat) | 2.2.4 | zlib | `subprojects/zlib-ng.wrap` |
| libpng | 1.6.50 | libpng | `subprojects/libpng.wrap` |
| libjpeg-turbo | 3.1.0 | IJG / BSD-3-Clause | `subprojects/libjpeg-turbo.wrap` |
| curl | 8.15.0 | curl | `subprojects/libcurl.wrap` (+ `packagefiles/curl`) |
| OpenAL Soft (headers/link) | 1.23.1 | LGPL-2.0-or-later | `subprojects/openal-soft.wrap` |
| Khronos headers | as packaged | MIT / Apache-2.0 | `subprojects/packagefiles/khr-headers.tar.xz` |

## Prebuilt, from public upstream releases (fetched by URL + SHA-256)

| Component | Version | Licence | Use |
|---|---|---|---|
| FFmpeg shared build by Gyan Doshi | 8.1.1 | GPL-3.0 (full build) | headers/import libraries for online music; `avcodec-62`, `avformat-62`, `avutil-60`, `swresample-6`, `swscale-9` DLLs |
| LiveKit FFI (`livekit_ffi.dll`) from LiveKit C++ SDK 0.3.3 Windows release | livekit-ffi 0.12.52 | Apache-2.0 | voice chat runtime |

## Prebuilt by this project (build-deps release asset)

| Component | Source / recipe | Licence |
|---|---|---|
| LiveKit C++ SDK headers and `liblivekit.a`, `liblivekit_proto.a` | livekit/client-sdk-cpp `e69c646d355ce41de59c2aade09a70863699d3d2` (v0.3.3-10), submodule client-sdk-rust `5b1561be28f669a63ded36d8e3bab24b73471ba4`, plus `third_party/livekit/client-sdk-cpp-q2prox.patch` | Apache-2.0 |
| Abseil 20240116.2, Protobuf 25.3, spdlog 1.15.1 static libraries | fetched and built by `third_party/livekit/lk-sdk-build-CMakeLists.txt` | Apache-2.0, BSD-3-Clause, MIT |
| ANGLE `libEGL.dll`, `libGLESv2.dll`, Vulkan loader `vulkan-1.dll` | ANGLE `e29d9775429702f7170e14e90ce9cba79ff9311f` with `tools/patches/angle-input-layout-cache.patch`; GN args `is_debug=false is_component_build=false is_clang=false use_custom_libcxx=false angle_enable_d3d9=false angle_enable_d3d11=true angle_enable_vulkan=true angle_enable_gl=false symbol_level=0 enable_rust=false` (MSVC) | BSD-3-Clause; Vulkan loader Apache-2.0 |
| `d3dcompiler_47.dll` | Windows SDK 10.0.26100 redistributable, copied by the ANGLE build | Microsoft redistributable |
| OpenAL Soft `soft_oal.dll` | 1.23.1 wrap source: `cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DLIBTYPE=SHARED -DALSOFT_BUILD_ROUTER=ON -DALSOFT_UTILS=OFF -DALSOFT_EXAMPLES=OFF -DALSOFT_INSTALL=OFF -DALSOFT_EAX=ON -DALSOFT_EMBED_HRTF_DATA=ON`, target `soft_oal` | LGPL-2.0-or-later (source: the wrap URL) |

All of these are byte-identical to the files shipped with Q2PRO-X 1.6 HF5.

### Rebuilding the LiveKit static libraries

```text
git clone https://github.com/livekit/client-sdk-cpp.git deps/client-sdk-cpp
git -C deps/client-sdk-cpp checkout e69c646d355ce41de59c2aade09a70863699d3d2
git -C deps/client-sdk-cpp submodule update --init --recursive
git -C deps/client-sdk-cpp apply ../../third_party/livekit/client-sdk-cpp-q2prox.patch
mkdir deps/lk-sdk-build && copy third_party/livekit/lk-sdk-build-CMakeLists.txt deps/lk-sdk-build/CMakeLists.txt
cmake -S deps/lk-sdk-build -B deps/lk-sdk-build/build -G Ninja -DCMAKE_BUILD_TYPE=Release   (MinGW-w64 GCC 14 on PATH)
cmake --build deps/lk-sdk-build/build
dlltool -d deps/lk-sdk-build/livekit_ffi.def -l deps/lk-sdk-build/livekit_ffi.dll.a -D livekit_ffi.dll
```

The `.def` file is in the build-deps asset; Meson expects exactly the
`deps/client-sdk-cpp` and `deps/lk-sdk-build` layout above.

## Product assets (runtime-resources release asset)

The runtime-resources asset is a byte-exact copy of the client-owned runtime
data of the accepted HF5 distribution: AVFX textures and materials, surface
catalogues and thumbnails, contact-effect masks, Earth/Moon textures, AVFX and
hit sounds, the health-ambient and startup-intro PAKs (26 intro tracks), item
icons, generated font atlases and the weapon-menu renamer program (source in
`tools/weapon_menu_renamer/`).

The font atlases were generated from Iskra CYR (Tom Grace), Jost Medieval
(Gophmann A.L.) and SF UI Text (Apple); the font files themselves are marked
"All rights reserved" and are not included, nor are their atlas generators;
regenerating an atlas needs your own licensed copy of the font.

No separate licence or origin record exists in the source tree for some
ambient AVFX sound recordings and the Earth/Moon textures; they are included
exactly as distributed with the public client.
