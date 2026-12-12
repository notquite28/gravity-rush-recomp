# Third-party notices

This project is licensed `GPL-2.0-or-later` (see `LICENSE`). It bundles, derives from, or links the
components below. Each keeps its own copyright and licence.

## Android binaries: GPLv3

The Android build statically compiles `android_native_app_glue.c` (Android NDK) and links
`androidx.core` (Apache-2.0). Apache-2.0 is compatible with GPLv3 but not with GPLv2-only, so
**Android binaries (APK / `libgravityport.so`) are distributed under the terms of the GNU GPL
version 3** (using the "or later" option of this project's licence). Desktop builds may be used
under GPLv2-or-later.

## Vendored in this repository

| Component | Path | Licence |
|---|---|---|
| LibAtrac9 (Alex Barney) | `runtime/media/third_party/libatrac9/` | MIT (`LICENSE` in directory) |
| OpenH264 (Cisco) 2.7.0 decoder subset | `runtime/media/third_party/openh264/` | BSD-2-Clause (`LICENSE`); `msa_macros.h` MIT (Loongson). H.264 patent licensing is not granted for self-built binaries; consider platform codecs when redistributing builds. |
| stb_image, stb_truetype (Sean Barrett) | `runtime/media/third_party/stb/` | MIT or public domain (see file footers) |
| Gradle wrapper | `android/gradle/wrapper/`, `android/gradlew*` | Apache-2.0 (build tool only) |

## Fetched at build time (not in this repository)

| Component | Source | Licence |
|---|---|---|
| FAAD2 2.11.4 (AAC decoder; `tools/fetch_aac.ps1`) | https://github.com/FreewareAdvancedAudio/faad2 | GPL-2.0-or-later. "Code from FAAD2 is copyright (c) Nero AG, www.nero.com" |
| SDL2 2.32.x | https://libsdl.org | zlib |
| volk | https://github.com/zeux/volk | MIT |
| Vulkan-Headers | https://github.com/KhronosGroup/Vulkan-Headers | Apache-2.0 OR MIT |
| glslang (offline shader tool; embedded in the bootstrap) | https://github.com/KhronosGroup/glslang | BSD-3-Clause / Apache-2.0 (components) |
| Android NDK (`android_native_app_glue`) | Android Open Source Project | Apache-2.0 |
| androidx.core 1.15.0 | Google / AOSP | Apache-2.0 |
| Unicorn (test harness only, `recomp/test/`) | https://www.unicorn-engine.org | GPL-2.0-only (used as an external test dependency, not distributed) |
| libadrenotools (Android arm64) | https://github.com/bylaws/libadrenotools/tree/8fae8ce254dfc1344527e05301e43f37dea2df80 | BSD-2-Clause (APK asset `adrenotools-LICENSE.txt`) |
| liblinkernsbypass (Android arm64) | https://github.com/bylaws/liblinkernsbypass/tree/aa3975893d83ef1bc84c321ec60c65fbf1287887 | BSD-2-Clause (same APK asset) |

## Offline Android bootstrap toolchain

[`android/tools/bootstrap-termux.lock`](android/tools/bootstrap-termux.lock) pins the ARM64 Termux packages by SHA-256. The bootstrap changes ELF dependency names and removes RPATHs before packaging; [`android/tools/stage_bootstrap.py`](android/tools/stage_bootstrap.py) records those changes. Notices from the packages, the shared Termux license bundle, and the Android NDK ship under `assets/build-tool-licenses/`. Clang and LLD share the `libllvm` notice; the ncurses UI libraries share the `ncurses` notice.

Earlier candidates copied every native Python extension. The bootstrap builder does not use the optional DBM, GNU Readline, or LZMA extensions, so the updated kit omits them and their gdbm, Readline, and liblzma libraries.

| Shipped component | Source reference for the pinned version |
|---|---|
| GNU libiconv 1.19.1 | LGPL-2.1-or-later. The pinned `.deb` matches the [original ARM64 build checksum](https://github.com/termux/termux-packages/actions/runs/41349681907/artifacts/13099834555) and its [checkout's exact recipe](https://github.com/termux/termux-packages/tree/0991b1e382f80013f0497879aee231f4f54a522d/packages/libiconv). The bootstrap ships `libiconv.so`, not the GPL `iconv` utility. |
| Zstandard 1.6.0 | The pinned `.deb` matches the [ARM64 build checksum](https://github.com/termux/termux-packages/actions/runs/45296829972/artifacts/14875699471). The bundled `libzstd.so` uses the BSD option offered by the [upstream library](https://github.com/facebook/zstd/blob/v1.6.0/lib/zstd.h). The APK includes the [upstream BSD license](android/tools/licenses/zstd-LICENSE.txt) as well as the original Termux GPL-2.0 notice. |
| LLVM, Clang and LLD 21.1.8-3 | [Termux LLVM recipe and split-package scripts](https://github.com/termux/termux-packages/tree/afe7bbe773cc8275e2c1a180d566c5ccb46aa3d7/packages/libllvm) |
| Android NDK ARM64/API 29 C headers and link inputs | `assets/bootstrap-ndk.sha256` inventories the exact copied files. The Bionic link stubs come from the [NDK r27 sysroot snapshot](https://android.googlesource.com/platform/prebuilts/ndk/+/6ae10ff151dba9d750169fd63086e532f8261fe7); tagged [CRT](https://android.googlesource.com/platform/ndk/+/refs/tags/ndk-r27/ndk/crtobjectbuilder.py) and [Bionic header](https://android.googlesource.com/platform/bionic/+/refs/tags/ndk-r27/libc/Android.bp) build rules describe their sources. |
| NDK r27 Clang resource headers and compiler builtins | [LLVM source checkout](https://android.googlesource.com/toolchain/llvm-project/+/d8003a456d14a3deb8054cdaa529ffbf02d9b262) and [Android patches](https://android.googlesource.com/toolchain/llvm_android/+/5ab132bd1afa945695853fa093dfcc839e45f97c/patches/); primarily Apache-2.0 with LLVM exceptions. |
| NDK r30 `libc++_shared.so` | [Termux imports the ARM64 NDK binary](https://github.com/termux/termux-packages/blob/afe7bbe773cc8275e2c1a180d566c5ccb46aa3d7/packages/libc%2B%2B/build.sh). The APK includes the actual [libc++](android/tools/licenses/ndk-r30-libcxx-LICENSE.txt) and [libc++abi](android/tools/licenses/ndk-r30-libcxxabi-LICENSE.txt) license files from the [r30 LLVM source checkout](https://android.googlesource.com/toolchain/llvm-project/+/9f872551d3c681d06fd303b36f16ed5c274735eb). |

The trimmed kit contains 38 NDK headers and six linker inputs, all listed and hashed in the APK. The retained headers are Clang resource headers, Bionic C headers, and Bionic's cleaned Linux UAPI headers and two compatibility shims. It does not ship the NDK's unrelated graphics, media, or other-architecture headers. The two shims match tagged AOSP source. Google's r30 `libc++_shared.so` and the locked Termux copy have the same ELF build ID and identical code, read-only data, relocation data, and unwind sections; Termux strips the full binary.

For a binary release, offer the matching project source and build scripts, the checksum-pinned [FAAD2 archive](https://github.com/FreewareAdvancedAudio/faad2/archive/refs/tags/2.11.4.zip), and the verified libiconv upstream source and Termux build checkout beside the APK. Retain the copied NDK notices and provenance inventory; [Android SDK terms §§3.4–3.5](https://developer.android.com/studio/terms) distinguish the open-source components from the general SDK redistribution restriction.

## macOS bootstrap

The disk image contains the launcher, matched build recipe, and redistributable
Apple Silicon build tools. It does not include Apple’s Command Line Tools or SDK.
The bootstrap provides no game data, compiled game code, translated game
shaders, or Vita keys. At the user's request it downloads the pinned Vita3K
sources listed in `payload.json` and derives the import bundle locally.

`tools/provenance.json` in the app resources identifies the staged tool versions,
corresponding source locations, and the minimum supported macOS version.
Preserve `tools/licenses/` and make the matching source and build recipes
available alongside any public image. The matching project source archive
includes the checksum-pinned volk, Vulkan-Headers, and FAAD2 source archives.

## Derived data and attribution

* **Vita3K** (https://github.com/Vita3K/Vita3K, GPL-2.0-or-later, Copyright Vita3K team):
  `shadertool/usse_isa.py` (USSE instruction bit patterns and field names),
  `shadertool/consts.py` (USSE constant tables, originally reversed by motoharu),
  `shadertool/gxp.py` and `struct GxpHeader` in `runtime/gxm/gxm_internal.h` (GXP header field names),
  and NID name data ingested by `runtime/core/tools/gen_nids.py` / `meta/scripts/build_nid_db.py`.
* **vitasdk/vita-headers** (https://github.com/vitasdk/vita-headers, MIT, Copyright 2017 vitasdk):
  NID database used by `meta/scripts/build_nid_db.py` and `runtime/core/tools/gen_nids.py`
  to produce `meta/db.yml` and `runtime/core/nid_ids.h` / `nid_names.inc`.
* **VitaLoaderRedux** NID database: merged by `meta/scripts/build_nid_db.py`.

## Not included

This repository does not distribute Sony SDK headers, Vita firmware, game
dumps, game licenses, Vita keys, or prebuilt game code and translated shaders.
Users must make a dump from their own legally owned PS Vita copy where local law permits.
See [game inputs and distribution](README.md#game-inputs-and-distribution).
This project is not affiliated with or endorsed by Sony Interactive Entertainment.
