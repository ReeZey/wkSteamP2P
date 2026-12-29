#!/bin/sh
# End-to-end tunnel test under Wine with a fake Steam layer. Usage: ./run_test.sh
set -e
cd "$(dirname "$0")"
CXX="i686-w64-mingw32-g++ -O2 -static -static-libgcc -static-libstdc++"
OUT=${TEST_OUT:-/tmp/wkSteamP2P-test}
rm -rf "$OUT"; mkdir -p "$OUT/host" "$OUT/client"
$CXX -shared -o "$OUT/steam_api.dll" fake_steam.cpp -lws2_32
printf 'LIBRARY steamclient\nEXPORTS\nSteam_BGetCallback=steam_api.Steam_BGetCallback\nSteam_FreeLastCallback=steam_api.Steam_FreeLastCallback\n' > "$OUT/steamclient.def"
echo 'void __stdcall DllMainCRTStartup(void){}' > "$OUT/empty.c"
i686-w64-mingw32-gcc -shared -nostdlib -o "$OUT/steamclient.dll" "$OUT/empty.c" "$OUT/steamclient.def" -Wl,-e,0
$CXX -o "$OUT/WA.exe" fake_wa.cpp -lws2_32
for d in host client; do cp "$OUT/steam_api.dll" "$OUT/steamclient.dll" "$OUT/WA.exe" ../wkSteamP2P.dll "$OUT/$d/"; done

export WINEPREFIX="$OUT/prefix" WINEDEBUG=-all
wineboot -i >/dev/null 2>&1 || true
(cd "$OUT/host" && FAKE_STEAM_ID=40001 wine WA.exe host > host.out 2>&1) &
HOSTPID=$!
sleep 3
CONNECT=$(cat "$OUT/host/connect_40001.txt")
echo "host advertised: $CONNECT"
cd "$OUT/client"
FAKE_STEAM_ID=40002 timeout 60 wine WA.exe $CONNECT > client.out 2>&1 || true
cat client.out
echo "--- host output";   cat "$OUT/host/host.out"
echo "--- host module log"; cat "$OUT/host/wkSteamP2P.log"
echo "--- client module log"; cat "$OUT/client/wkSteamP2P.log"
kill $HOSTPID 2>/dev/null || true
wineserver -k 2>/dev/null || true
grep -q PASS client.out
