# wkSteamP2P — Steam P2P joining for Worms Armageddon 3.8

A WormKit module that lets Steam friends join your W:A game **without opening or forwarding ports**.
Traffic goes through Steam's peer-to-peer networking, which does NAT traversal and falls back to Valve's relays.

## Install (every player)

1. Copy `wkSteamP2P.dll` into the Worms Armageddon folder, next to `WA.exe`.
2. In W:A, open **Options → Advanced** and turn on **Load WormKit modules**. You can also run `Tweaks/LoadWormKitModules_Enabled.reg`.
3. Start the game **through Steam**.

## Play

**Host:** host a game as usual (Direct IP or WormNET). The module tells Steam you're hosting.
- Friends can right-click you in the Steam friends list and choose **Join Game**. You can also invite them from the overlay (Shift+Tab → Friends → Invite to Game).
- If your game uses a custom scheme, password or Game ID, type `/url` once in the host screen. The module picks those parameters up from the clipboard and passes them to joiners.

**Joiner:** click **Join Game** or accept the invite.
- If W:A isn't running, Steam starts it and it connects automatically.
- If W:A is already running, it asks you, then restarts and connects.

## How it works

- **Host:** the module hooks `listen()` and `closesocket()` in WA.exe to notice when hosting starts and stops. While you host, it sets the Steam rich-presence `connect` string to
  `wa://127.0.0.1:17099?<params> /wkargs steamp2p=<host SteamID>`.
  Each incoming Steam P2P stream gets bridged to WA's listening port on loopback. Every remote player gets their own source address (127.0.0.2, 127.0.0.3, …).
- **Joiner:** Steam launches W:A with that string. W:A's built-in `wa://` support joins `127.0.0.1:17099`. The module listens there and sends the TCP stream to the host over Steam P2P.
- The module uses the old `ISteamNetworking` (SteamNetworking005) API, because W:A ships an old `steam_api.dll`. The module calls Steam callbacks itself through `steamclient.dll` (`Steam_BGetCallback`), since W:A never calls `SteamAPI_RunCallbacks`.

The log is written to `wkSteamP2P.log` next to `WA.exe`.

## Build

Needs mingw-w64 (`i686-w64-mingw32-g++`):

```bash
./build.sh
```

Tests:
- `test/run_test.sh` runs a quick tunnel test under Wine. It uses a fake Steam layer and a stand-in WA.exe that echoes data.
- `test/run_gbe_test.sh` runs two copies of the **real** WA.exe on one machine, using the Goldberg emulator ([gbe_fork](https://github.com/Detanup01/gbe_fork)). One copy hosts and the other joins through Steam P2P. Set `GBE_DLL` to gbe_fork's `release/regular/x86/steam_api.dll`.

## Limitations / notes

- Both players need the module. Players without it can still join the normal way, with a forwarded port.
- Joiners use local port 17099. It has to be free on the joiner's machine.
- Only TCP game traffic is tunneled. That covers W:A online play; LAN broadcast discovery isn't affected.
