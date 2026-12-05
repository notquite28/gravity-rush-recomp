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

| Shipped component | Source reference for the pinned version |
|---|---|
| GNU gdbm 1.26-1 (GPL-3.0) | [Termux recipe and patches](https://github.com/termux/termux-packages/tree/afe7bbe773cc8275e2c1a180d566c5ccb46aa3d7/packages/gdbm) |
| GNU Readline 8.3.6 (GPL-3.0) | [Termux recipe and patches](https://github.com/termux/termux-packages/tree/afe7bbe773cc8275e2c1a180d566c5ccb46aa3d7/packages/readline), including the six upstream patches listed in the recipe |
| GNU libiconv 1.19.1 (LGPL-2.1 / GPL-3.0) and XZ liblzma 5.8.5 (LGPL-2.1 / GPL-2.0 / GPL-3.0) | [libiconv recipe and patches](https://github.com/termux/termux-packages/tree/afe7bbe773cc8275e2c1a180d566c5ccb46aa3d7/packages/libiconv), [liblzma recipe and patches](https://github.com/termux/termux-packages/tree/afe7bbe773cc8275e2c1a180d566c5ccb46aa3d7/packages/liblzma) |
| Zstandard 1.6.0 | [Termux recipe](https://github.com/termux/termux-packages/tree/afe7bbe773cc8275e2c1a180d566c5ccb46aa3d7/packages/zstd) identifies GPL-2.0; [upstream](https://github.com/facebook/zstd/tree/v1.6.0) provides BSD and GPL license files. |
| LLVM, Clang and LLD 21.1.8-3 | [Termux LLVM recipe and split-package scripts](https://github.com/termux/termux-packages/tree/afe7bbe773cc8275e2c1a180d566c5ccb46aa3d7/packages/libllvm) |
| Android sysroot headers and API 29 link inputs, Clang resource headers and compiler builtins | Android NDK 27.0.12077973 ([r27c source tree](https://android.googlesource.com/platform/ndk/+/refs/tags/ndk-r27c/)). Its installed `clang_source_info.md` identifies [LLVM base `3c92011`](https://github.com/llvm/llvm-project/tree/3c92011b600bdf70424e2547594dd461fe411a41) and [Android patches `5ab132b`](https://android.googlesource.com/toolchain/llvm_android/+/5ab132bd1afa945695853fa093dfcc839e45f97c/patches/). Termux's packaged libc++ separately comes from NDK r30. |

Matching source recipes are leads, not a complete corresponding-source offer. Before distributing the APK, confirm the exact source and patches for the shipped binaries, provide durable corresponding-source access alongside them where required, and confirm the licenses for the exact NDK files copied into the APK under [Android SDK terms §§3.4–3.5](https://developer.android.com/studio/terms).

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

No Sony SDK headers, firmware, game binaries, shaders, assets, or decryption keys are included.
Users must supply their own legally obtained copy of the game. This project is not affiliated
with or endorsed by Sony Interactive Entertainment.
