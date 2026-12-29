#!/bin/sh
# Local two-instance test of wkSteamP2P with the real WA.exe and the Goldberg
# Steam emulator (gbe_fork, https://github.com/Detanup01/gbe_fork).
#
#   GBE_DLL=/path/to/gbe/release/regular/x86/steam_api.dll ./run_gbe_test.sh
#
# Makes two FULL copies of the game (never symlinks: Wine can move a symlink's
# target, which once removed steam.dat from the real install), gives each its
# own emulated Steam account and its own Wine prefix (W:A refuses to run twice
# in one wineserver), then starts a Direct IP host and a joiner that uses the
# exact connect string Steam would pass.
set -e
: "${GBE_DLL:?set GBE_DLL to gbe_fork's 32-bit steam_api.dll}"
SRC=$(cd "$(dirname "$0")/.." && pwd)
GAME=$(cd "$SRC/.." && pwd)
OUT=${TEST_OUT:-/tmp/wkSteamP2P-gbe}
export WINEDEBUG=-all

mkdir -p "$OUT"
# registry: copy W:A options from the Proton prefix, force small window + no intro
PFXREG="$HOME/.local/share/Steam/steamapps/compatdata/217200/pfx/user.reg"
{
  printf 'REGEDIT4\n\n[HKEY_CURRENT_USER\\Software\\Team17SoftwareLTD\\WormsArmageddon\\Data]\n"FirstRun"=dword:00000001\n\n'
  printf '[HKEY_CURRENT_USER\\Software\\Team17SoftwareLTD\\WormsArmageddon\\Options]\n'
  [ -f "$PFXREG" ] && awk '/^\[Software\\\\Team17SoftwareLTD\\\\WormsArmageddon\\\\Options\]/{p=1;next} /^\[/{p=0} p && /^"/' "$PFXREG" |
    grep -vE '^"(WindowedMode|SkipIntro|DisplayXSize|DisplayYSize|Volume|LoadWormKitModules)"='
  printf '"WindowedMode"=dword:00000001\n"SkipIntro"=dword:00000001\n"DisplayXSize"=dword:00000280\n"DisplayYSize"=dword:000001e0\n"Volume"=dword:00000000\n"LoadWormKitModules"=dword:00000001\n'
} > "$OUT/wa.reg"

i=0
for n in host joiner; do
  i=$((i + 1))
  D="$OUT/$n"
  if [ ! -f "$D/WA.exe" ]; then
    mkdir -p "$D"
    cp -a "$GAME/." "$D/"
    rm -r -- "$D/wkSteamP2P-src"
  fi
  rm -f -- "$D/wkSteamP2P.log"
  cp "$GBE_DLL" "$D/steam_api.dll"
  cp "$SRC/wkSteamP2P.dll" "$D/"
  echo 217200 > "$D/steam_appid.txt"
  mkdir -p "$D/steam_settings"
  echo 217200 > "$D/steam_settings/steam_appid.txt"
  # interface versions WA's original steam_api.dll exposes
  printf 'SteamClient012\nSteamUser016\nSteamFriends013\nSteamUtils005\nSteamMatchMaking009\nSteamMatchMakingServers002\nSteamNetworking005\nSteamGameServer011\nSteamGameServerStats001\nSTEAMAPPS_INTERFACE_VERSION005\nSTEAMHTTP_INTERFACE_VERSION001\nSTEAMREMOTESTORAGE_INTERFACE_VERSION008\nSTEAMSCREENSHOTS_INTERFACE_VERSION001\nSTEAMUSERSTATS_INTERFACE_VERSION011\nSteamContentServer002\n' > "$D/steam_settings/steam_interfaces.txt"
  printf '[user::general]\naccount_name=P2P%s\naccount_steamid=7656119800000000%d\nlanguage=english\n[user::saves]\nlocal_save_path=./gse_saves\n' "$n" "$i" > "$D/steam_settings/configs.user.ini"
  printf '[main::connectivity]\ndisable_lan_only=0\ndisable_networking=0\nlisten_port=%d\noffline=0\n' $((47583 + i)) > "$D/steam_settings/configs.main.ini"
  echo 127.0.0.1 > "$D/steam_settings/custom_broadcasts.txt"
  export WINEPREFIX="$OUT/prefix_$n"
  [ -d "$WINEPREFIX" ] || { wineboot -i >/dev/null 2>&1; wine regedit /S "$(winepath -w "$OUT/wa.reg")"; }
done

cd "$OUT/host" && WINEPREFIX="$OUT/prefix_host" nohup wine WA.exe /wk /host > "$OUT/host.out" 2>&1 &
sleep 10
CONNECT=$(sed -n 's/.*rich presence connect="\(.*\)" (ok).*/\1/p' "$OUT/host/wkSteamP2P.log" | tail -1)
echo "host advertises: $CONNECT"
[ -n "$CONNECT" ] || { echo "host did not advertise a connect string"; exit 1; }
cd "$OUT/joiner" && WINEPREFIX="$OUT/prefix_joiner" nohup wine WA.exe /wk $CONNECT > "$OUT/joiner.out" 2>&1 &
sleep 20
echo "--- host log";   cat "$OUT/host/wkSteamP2P.log"
echo "--- joiner log"; cat "$OUT/joiner/wkSteamP2P.log"
echo "Both W:A windows stay open; close them when done."
