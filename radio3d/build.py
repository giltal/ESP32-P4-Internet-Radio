#!/usr/bin/env python3
"""python radio3d/build.py -> build/radio3d/radio3d.papp

Needs an ESP32_P4_Launcher checkout (the PAPP SDK) and an ESP32_P4_3D_Engine checkout (e3d),
next to this repository or in the PAPP_LAUNCHER / E3D_ENGINE environment variables.
Run it with the ESP-IDF Python (it finds the riscv32-esp-elf toolchain under ~/.espressif).
"""
import glob
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROJECTS = os.path.dirname(ROOT)
LAUNCHER = os.environ.get("PAPP_LAUNCHER", os.path.join(PROJECTS, "ESP32_P4_Launcher"))
ENGINE = os.environ.get("E3D_ENGINE", os.path.join(PROJECTS, "ESP32_P4_3D_Engine"))
sys.path.insert(0, os.path.join(LAUNCHER, "papp-sdk", "tools"))
sys.path.insert(0, os.path.join(ENGINE, "examples", "papp"))
import papp_build  # noqa: E402
import papp_common  # noqa: E402  (the e3d engine's sources and SIMD flags)

NAME = "radio3d"
TP = os.path.join(HERE, "third_party")
APP_SOURCES = ["main.c", "scene.c", "font.c", "player.c", "net.c", "stations.c", "nowplaying.c", "weather.c", "files.c"]

sources = [os.path.join(HERE, s) for s in APP_SOURCES]
sources.append(os.path.join(HERE, "gen", "fonts.c"))
sources.append(os.path.join(TP, "cjson", "cJSON.c"))
helix = sorted(glob.glob(os.path.join(TP, "helix_aac", "*.c")))
sources += helix
sources += papp_common.engine_sources()

per_file = papp_common.engine_cflags()
# e3d takes spare internal SRAM for its triangle lists while more than E3D_SRAM_RESERVE is free and
# keeps it; the default 40 KB leaves too little for Wi-Fi buffers plus a second TLS session (song
# titles, weather search) next to the stream's own, and the stream stalls
for f in papp_common.engine_sources():
    if os.path.basename(f) == "e3d_render.c":
        per_file[f] = per_file.get(f, []) + ["-DE3D_SRAM_RESERVE=(96*1024)"]
for f in helix:                      # Helix picks its portable C path for ESP targets
    per_file[f] = ["-DESP_PLATFORM", "-DUSE_DEFAULT_STDLIB", "-Wno-unused-but-set-variable", "-Wno-unused-variable"]

papp_build.build(NAME, sources, libc=True,
                 includes=[HERE, os.path.join(TP, "minimp3"), os.path.join(TP, "helix_aac"), os.path.join(TP, "cjson"),
                           os.path.join(ENGINE, "e3d", "include"), os.path.join(ENGINE, "e3d", "src")],
                 app_cflags=["-O2"], per_file_cflags=per_file,
                 out_dir=os.path.join(ROOT, "build", NAME), icon_dir=HERE, version_dir=HERE)
