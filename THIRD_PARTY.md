# Third-party code and licensing

NFSCVita's own code, and the code it keeps from UG1VITA (NDRWhun, github.com/NDRWhun/UG1VITA), are licensed under
the MIT License ([LICENSE](LICENSE)). The parts below come from other
projects and keep their own terms.

## pefile

`tools/recompiler/disasm/pefile.py` and `tools/recompiler/disasm/ordlookup/`, from the pefile project (Ero Carrera,
version 2018.8.8), MIT License. The license text is in `tools/recompiler/disasm/LICENSE.pefile`.

## NFSUG2_VITA

`src/platform/shadercomp.cpp`, `include/platform/shadercomp.h` and `tools/shadercomp_list.cmake` (the on-Vita Cg
compile mode), and `src/platform/sampler.cpp` / `include/platform/sampler.h` (sampling profiler), from NFSUG2_VITA
by danos-x5 (github.com/danos-x5/NFSUG2_VITA), MIT License. Also based on it: `tools/vita/livearea_art.py`, the
Vita control layout (`src/nfsc/pad.cpp`) and the audio bank translation design (`tools/recompiler/bankcode.py`,
`src/nfsc/bankcode.cpp`). The launcher and settings screen (`src/launcher/`, `src/platform/cfgfile.cpp`,
`src/platform/textfile.cpp`, `src/platform/settings_table.cpp` and their headers) are adapted from its launcher; its
font atlas is made from Noto Sans, SIL Open Font License 1.1 (`src/launcher/fonts/OFL.txt`). The native VP6 movie
decoder `src/nfsc/vp6native.cpp` / `.h`, `tools/vita/build_ffmpeg_vp6.py` and the FFmpeg patches in
`tools/vita/ffmpeg-patches/` (LGPL, see FFmpeg below) come from it as well, and so does the hardware movie
player for the .mp4 copies: `src/platform/video.cpp`, `src/platform/mp4.cpp`, `include/platform/video.h` and
`include/platform/mp4.h` (MIT).

## FFmpeg

The movie decoder for the game's .vp6 files (`src/nfsc/movies.cpp`) links libavcodec and libavutil from FFmpeg 7.1.2
(https://ffmpeg.org/releases/ffmpeg-7.1.2.tar.xz), under the GNU Lesser General Public License, version 2.1 or later.
The build uses no GPL or nonfree options: `tools/vita/build_ffmpeg_vp6.py` downloads that release, checks its SHA-256,
applies NFSUG2_VITA's changes to it (the patches in `tools/vita/ffmpeg-patches/`, also LGPL 2.1 or later) and builds
only the VP6 decoders as a static library. The port is open source and built from these scripts, so anyone can
rebuild it with their own copy of FFmpeg: replace the library in `build-ffmpeg-vp6/install` (or point
`NFSU_FFMPEG_DIR` at it) and build again. FFmpeg's license texts are in its source release.

The movie converter `tools/movies/convert_movies.ps1` (run on the player's PC) downloads a Windows build of FFmpeg
7.1.1 by Gyan Doshi (https://github.com/GyanD/codexffmpeg, GPL 3, with x264) and checks its SHA-256; the port does not
include or redistribute it.

## nfs-carbon-mac

Carbon's addresses and data layouts used in `src/lib/winapi/d3dx9_fx.cpp` (fx_2_0 effect layout),
`src/nfsc/pad.cpp` (controller binding table), `src/nfsc/fe_prompts.cpp` (console button prompts, its fe_pad.h)
and `src/nfsc/main.cpp`, from nfs-carbon-mac by vasist15-source
(github.com/vasist15-source/nfs-carbon-mac), MIT License.

## NFS-XtendedInput

The console button prompt handling in `src/nfsc/fe_prompts.cpp` (which objects carry which prompt set, the icon
names) follows XtendedInput by xan1242 (Berkay Yigit) (github.com/xan1242/NFS-XtendedInput), MIT License, as
nfs-carbon-mac applies it. Its icon art (by Aero_, no stated licence) is not part of this port: the player fetches
it from XtendedInput's release with `tools/prompts/get_button_icons.ps1`.

## NFSCarbon.WidescreenFix

The widescreen values and patch sites in `src/nfsc/widescreen.cpp` and `tools/recompiler/generate.py`
(WIDESCREEN_PATCHES) follow ThirteenAG's NFSCarbon.WidescreenFix (github.com/ThirteenAG/WidescreenFixesPack),
MIT License, as nfs-carbon-mac's core.nfsc applies it.

## Capstone

The recompiler disassembles with Capstone (BSD 3-Clause License), version pinned in
`tools/recompiler/requirements.txt`. It is not part of the repository: pip or `tools/recompiler/bootstrap.py`
installs it into `.pydeps/`.

## Updater: package head template and install steps

`src/launcher/head_template.h` holds the package-head template from [SKGleba/VitaDeploy](https://github.com/SKGleba/VitaDeploy)
(MIT License, copyright 2021 skgleba), taken from vitacompanion's copy; `src/launcher/promote.cpp` follows the head.bin
preparation of vitacompanion's `promote.c` (MIT License, copyright 2019 devnoname120). The SHA-1, SHA-256, inflate and
ZIP code is our own.

## GitHub root certificates

`src/launcher/github_roots.h` embeds two public CA root certificates (USERTrust RSA Certification Authority, ISRG Root
X1) so the Vita can check GitHub's HTTPS certificates for the update check.

## LLVM compiler-rt

The optional profile-guided build links compiler-rt's profile runtime (Apache License 2.0 with LLVM Exceptions). It
is not part of the repository: `cmake/pgo-runtime.cmake` downloads it for the compiler's version.

## Need for Speed Carbon

Game code, binaries and assets are the property of Electronic Arts Inc. and its licensors and are not part of this
repository. Users supply their own copy of the game; the code generated from its executable and audio banks
(`src/nfsc/generated/`) is not tracked. The icon and LiveArea images in `sce_sys/` and `assets/logo.png` are plain
text drawn by `tools/vita/plain_art.py`; images made from the game's own art (`tools/vita/livearea_art.py`, into
`sce_sys/game/`) are not tracked; the release VPK carries them, as NFSUG2_VITA's does.

## Need for Speed Underground

`src/nfsu/` (not built) and `assets/glyphs.bin` / `assets/icons/` come from UG1VITA.
