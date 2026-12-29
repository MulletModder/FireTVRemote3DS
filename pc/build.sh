#!/bin/sh
# Builds "Fire TV Remote.exe" with the free MinGW-w64 compiler.
set -e
cd "$(dirname "$0")"
x86_64-w64-mingw32-windres remote.rc -O coff -o /tmp/remote.res
x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -Wall -Wextra -Wno-cast-function-type -Wno-missing-field-initializers -municode -mwindows \
  remote.cpp /tmp/remote.res -o "${OUT:-../Fire TV Remote.exe}" -static -s \
  -lwinhttp -lopengl32 -lwinmm -lws2_32 -liphlpapi -lbcrypt -lcrypt32 -lgdiplus -lgdi32 -ldwmapi -lole32 -lshell32 -ladvapi32 -lwmcodecdspuuid -lmfuuid -luuid
