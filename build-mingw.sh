#!/bin/sh
# Builds chalkline-cam.dll for OBS 33 (Windows x64) with MinGW-w64, on macOS or Linux (used by Codemagic).
# Downloads the OBS 33.0.0 headers and the FFmpeg 8.1 dev build (the FFmpeg OBS 33 ships) into deps/.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
cd "$here"
CC=${CC:-x86_64-w64-mingw32-gcc}
DLLTOOL=${DLLTOOL:-x86_64-w64-mingw32-dlltool}
mkdir -p deps build

if [ ! -d deps/obs-src ]; then
  git clone -q --depth 1 --branch 33.0.0 --filter=blob:none --sparse https://github.com/obsproject/obs-studio.git deps/obs-src
  git -C deps/obs-src sparse-checkout set libobs
fi
cat > deps/obs-src/libobs/obsconfig.h <<'H'
#pragma once
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
#define OBS_DATA_PATH "../../data"
#define OBS_PLUGIN_PATH "../../obs-plugins/64bit"
#define OBS_PLUGIN_DESTINATION "obs-plugins/64bit"
#define OBS_INSTALL_PREFIX ""
H

if [ ! -d deps/ffmpeg ]; then
  curl -sSL -o deps/ff.zip https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/latest/ffmpeg-n8.1-latest-win64-gpl-shared-8.1.zip
  (cd deps && unzip -q ff.zip && mv ffmpeg-n8.1-*-win64-gpl-shared-8.1 ffmpeg)
fi

# Import library for obs.dll, from its export list (sdk/obs.def, read from OBS 33.0.0's obs.dll).
"$DLLTOOL" -d sdk/obs.def -D obs.dll -l build/libobs.a

"$CC" -O2 -Wall -Wno-unknown-pragmas -shared -o build/chalkline-cam.dll src/chalkline-cam.c \
  -D_WIN32_WINNT=0x0A00 -DNOMINMAX \
  -I deps/obs-src/libobs -I deps/ffmpeg/include \
  build/libobs.a -L deps/ffmpeg/lib -lavformat -lavcodec -lavutil -lws2_32 -liphlpapi \
  -static-libgcc -Wl,--no-insert-timestamp
echo "Built build/chalkline-cam.dll"
