#!/bin/sh
# Cross-compile the WormKit module (32-bit Windows DLL) with mingw-w64.
set -e
cd "$(dirname "$0")"
i686-w64-mingw32-g++ -O2 -Wall -shared -static -static-libgcc -static-libstdc++ \
  -o wkSteamP2P.dll wkSteamP2P.cpp -lws2_32 -Wl,--kill-at
i686-w64-mingw32-strip wkSteamP2P.dll
echo "built $(pwd)/wkSteamP2P.dll"
