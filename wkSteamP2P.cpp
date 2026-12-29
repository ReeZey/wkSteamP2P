// wkSteamP2P - WormKit module for Worms Armageddon 3.8.x
//
// Lets friends join your hosted game through Steam ("Join Game" in the friends
// list, or an overlay invite) without opening/forwarding any ports.
//
// How it works
//   HOST:   The module hooks listen()/closesocket() in WA.exe. When WA starts
//           hosting (Direct IP or WormNET) it publishes a Steam rich-presence
//           "connect" string:  wa://127.0.0.1:17099?<params> /wkargs steamp2p=<hostSteamID>
//           Incoming Steam P2P streams are bridged to the game's listening TCP
//           port on the loopback interface (each remote peer gets its own
//           127.0.0.x source address).
//   CLIENT: Steam launches WA with that connect string. WA's own wa:// handling
//           joins 127.0.0.1:17099, where this module listens and tunnels the TCP
//           stream to the host over Steam P2P (NAT traversal + Valve relay).
//           If WA is already running, the join request restarts WA with the
//           same arguments.
//
// Only the old ISteamNetworking (SteamNetworking005) API is used, because WA
// ships an old steam_api.dll. Interface vtable slots were verified against
// Proton's lsteamclient tables.

#define __USE_MINGW_ANSI_STDIO 1
#define FD_SETSIZE 256
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <map>
#include <vector>
#include <algorithm>

#define THISCALL __attribute__((thiscall))

static const int  kDefaultClientPort = 17099;
static const char kVersion[] = "0.1.0";

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static CRITICAL_SECTION g_logLock;
static FILE* g_log = NULL;
static char  g_dir[MAX_PATH];      // directory containing this DLL (game dir)
static HMODULE g_self = NULL;

static void Log(const char* fmt, ...)
{
    EnterCriticalSection(&g_logLock);
    if (g_log) {
        SYSTEMTIME st; GetLocalTime(&st);
        fprintf(g_log, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    LeaveCriticalSection(&g_logLock);
}

// ---------------------------------------------------------------------------
// Minimal bindings for the old Steam interfaces (MSVC thiscall vtables)
// ---------------------------------------------------------------------------
namespace steam {

typedef void*   (__cdecl* PFN_Iface)();
typedef int32_t (__cdecl* PFN_Pipe)();
struct CallbackMsg { int32_t hUser; int32_t iCallback; uint8_t* pParam; int32_t cbParam; };
typedef uint8_t (__cdecl* PFN_BGetCallback)(int32_t pipe, CallbackMsg* msg, int32_t* ignored);
typedef void    (__cdecl* PFN_FreeLastCallback)(int32_t pipe);

static void*   user    = NULL;   // SteamUser016
static void*   friends = NULL;   // SteamFriends013
static void*   net     = NULL;   // SteamNetworking005
static int32_t pipe    = 0;
static PFN_BGetCallback     bgetCallback = NULL;
static PFN_FreeLastCallback freeLastCallback = NULL;
static uint64_t selfId = 0;
static bool ready = false;

// Fallback callback path (Steam emulators, or a steamclient without
// Steam_BGetCallback): register MSVC-layout CCallbackBase objects with
// steam_api and pump SteamAPI_RunCallbacks ourselves (WA never calls it).
typedef void (__cdecl* PFN_RegisterCallback)(void* cb, int iCallback);
typedef void (__cdecl* PFN_RunCallbacks)();
static PFN_RunCallbacks runCallbacks = NULL;
typedef void (*CallbackHandler)(int id, void* param);
static CallbackHandler handler = NULL;

struct CallbackObj {           // must match MSVC's CCallbackBase layout
    void**  vtbl;
    uint8_t flags;             // m_nCallbackFlags
    int32_t iCallback;         // m_iCallback
    int32_t myId;              // ours
    int32_t size;              // ours
};
// MSVC orders overloaded virtuals in reverse: Run(p, bIOFailure, hCall), Run(p), GetCallbackSizeBytes()
static void THISCALL CbRunResult(CallbackObj* self, void* p, bool, uint64_t) { if (handler) handler(self->myId, p); }
static void THISCALL CbRun(CallbackObj* self, void* p)                     { if (handler) handler(self->myId, p); }
static int  THISCALL CbSize(CallbackObj* self)                             { return self->size; }
static void* cbVtbl[3] = { (void*)CbRunResult, (void*)CbRun, (void*)CbSize };
static CallbackObj cbObjs[3];

template <class F> static F vf(void* obj, int idx) { return (F)((*(void***)obj)[idx]); }

// ISteamNetworking (SteamNetworking005)
enum { kSendUnreliable = 0, kSendUnreliableNoDelay = 1, kSendReliable = 2, kSendReliableWithBuffering = 3 };
static bool SendP2P(uint64_t to, const void* data, uint32_t len)
{ return vf<uint8_t (THISCALL*)(void*, uint64_t, const void*, uint32_t, int, int)>(net, 0)(net, to, data, len, kSendReliable, 0) != 0; }
static bool IsP2PAvailable(uint32_t* size)
{ return vf<uint8_t (THISCALL*)(void*, uint32_t*, int)>(net, 1)(net, size, 0) != 0; }
static bool ReadP2P(void* dst, uint32_t cap, uint32_t* size, uint64_t* from)
{ return vf<uint8_t (THISCALL*)(void*, void*, uint32_t, uint32_t*, uint64_t*, int)>(net, 2)(net, dst, cap, size, from, 0) != 0; }
static bool AcceptSession(uint64_t id)
{ return vf<uint8_t (THISCALL*)(void*, uint64_t)>(net, 3)(net, id) != 0; }
static bool CloseSession(uint64_t id)
{ return vf<uint8_t (THISCALL*)(void*, uint64_t)>(net, 4)(net, id) != 0; }

// ISteamUser (SteamUser016)
static bool LoggedOn()
{ return vf<uint8_t (THISCALL*)(void*)>(user, 1)(user) != 0; }
static uint64_t GetSteamID()
{ uint64_t r = 0; vf<uint64_t* (THISCALL*)(void*, uint64_t*)>(user, 2)(user, &r); return r; }

// ISteamFriends (SteamFriends013)
static const char* FriendName(uint64_t id)
{ const char* n = vf<const char* (THISCALL*)(void*, uint64_t)>(friends, 7)(friends, id); return n ? n : "?"; }
static bool SetRichPresence(const char* key, const char* value)
{ return vf<uint8_t (THISCALL*)(void*, const char*, const char*)>(friends, 36)(friends, key, value) != 0; }
static void ClearRichPresence()
{ vf<void (THISCALL*)(void*)>(friends, 37)(friends); }

// Callback ids / payloads
enum {
    kCB_GameRichPresenceJoinRequested = 337,   // k_iSteamFriendsCallbacks + 37
    kCB_P2PSessionRequest            = 1202,  // k_iSteamNetworkingCallbacks + 2
    kCB_P2PSessionConnectFail        = 1203,
};
#pragma pack(push, 8)
struct GameRichPresenceJoinRequested { uint64_t friendId; char connect[256]; };
struct P2PSessionRequest { uint64_t remote; };
struct P2PSessionConnectFail { uint64_t remote; uint8_t error; };
#pragma pack(pop)

static bool TryInit()
{
    HMODULE api = GetModuleHandleA("steam_api.dll");
    if (!api) return false;
    PFN_Iface fUser    = (PFN_Iface)GetProcAddress(api, "SteamUser");
    PFN_Iface fFriends = (PFN_Iface)GetProcAddress(api, "SteamFriends");
    PFN_Iface fNet     = (PFN_Iface)GetProcAddress(api, "SteamNetworking");
    PFN_Pipe  fPipe    = (PFN_Pipe)GetProcAddress(api, "SteamAPI_GetHSteamPipe");
    if (!fPipe) fPipe  = (PFN_Pipe)GetProcAddress(api, "GetHSteamPipe");
    if (!fUser || !fFriends || !fNet || !fPipe) return false;

    user = fUser(); friends = fFriends(); net = fNet();
    if (!user || !friends || !net) return false;
    pipe = fPipe();
    if (!pipe) return false;

    HMODULE sc = GetModuleHandleA("steamclient.dll");
    if (!sc) sc = GetModuleHandleA("lsteamclient.dll");
    if (sc) {
        bgetCallback     = (PFN_BGetCallback)GetProcAddress(sc, "Steam_BGetCallback");
        freeLastCallback = (PFN_FreeLastCallback)GetProcAddress(sc, "Steam_FreeLastCallback");
    }
    if (!LoggedOn()) return false;
    if (!bgetCallback || !freeLastCallback) {
        PFN_RegisterCallback reg = (PFN_RegisterCallback)GetProcAddress(api, "SteamAPI_RegisterCallback");
        runCallbacks = (PFN_RunCallbacks)GetProcAddress(api, "SteamAPI_RunCallbacks");
        if (!reg || !runCallbacks) { Log("no usable Steam callback mechanism"); return false; }
        const int ids[3]   = { kCB_P2PSessionRequest, kCB_P2PSessionConnectFail, kCB_GameRichPresenceJoinRequested };
        const int sizes[3] = { (int)sizeof(P2PSessionRequest), (int)sizeof(P2PSessionConnectFail), (int)sizeof(GameRichPresenceJoinRequested) };
        for (int i = 0; i < 3; ++i) {
            cbObjs[i].vtbl = cbVtbl; cbObjs[i].flags = 0; cbObjs[i].iCallback = ids[i];
            cbObjs[i].myId = ids[i]; cbObjs[i].size = sizes[i];
            reg(&cbObjs[i], ids[i]);
        }
        Log("using SteamAPI_RegisterCallback/RunCallbacks for callbacks");
    } else {
        Log("using steamclient Steam_BGetCallback for callbacks");
    }
    selfId = GetSteamID();
    ready = true;
    return true;
}

} // namespace steam

// ---------------------------------------------------------------------------
// Shared state set by the Winsock hooks (game thread) and read by the worker
// ---------------------------------------------------------------------------
static volatile LONG   g_hostPort   = 0;               // >0 while WA is hosting
static volatile LONG   g_hostAddr   = 0;               // listening address (network order), 0 = any
static volatile SOCKET g_listenSock = INVALID_SOCKET;

// Client mode (we were launched from a Steam join)
static uint64_t g_clientHost = 0;
static int      g_clientPort = kDefaultClientPort;

// ---------------------------------------------------------------------------
// IAT hooks on WA.exe: listen / closesocket
// ---------------------------------------------------------------------------
typedef int (WSAAPI* PFN_listen)(SOCKET, int);
typedef int (WSAAPI* PFN_closesocket)(SOCKET);
static PFN_listen      Real_listen = NULL;
static PFN_closesocket Real_closesocket = NULL;

static int WSAAPI Hook_listen(SOCKET s, int backlog)
{
    int r = Real_listen(s, backlog);
    if (r == 0) {
        sockaddr_in a; int len = sizeof(a);
        if (getsockname(s, (sockaddr*)&a, &len) == 0 && a.sin_family == AF_INET) {
            g_listenSock = s;
            InterlockedExchange(&g_hostAddr, (LONG)a.sin_addr.s_addr);
            InterlockedExchange(&g_hostPort, ntohs(a.sin_port));
            Log("WA is hosting on TCP port %d", ntohs(a.sin_port));
        }
    }
    return r;
}

static int WSAAPI Hook_closesocket(SOCKET s)
{
    if (s != INVALID_SOCKET && s == g_listenSock) {
        g_listenSock = INVALID_SOCKET;
        InterlockedExchange(&g_hostPort, 0);
        Log("WA stopped hosting");
    }
    return Real_closesocket(s);
}

// Patch one import (by ordinal or by name) of the given DLL in module `mod`.
static void* PatchImport(HMODULE mod, const char* dll, WORD ordinal, const char* name, void* hook)
{
    BYTE* base = (BYTE*)mod;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    IMAGE_NT_HEADERS* nt  = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return NULL;
    void* original = NULL;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp((const char*)(base + d->Name), dll) != 0) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA* iat   = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat) {
            bool match;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                match = IMAGE_ORDINAL(names->u1.Ordinal) == ordinal;
            else
                match = strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name, name) == 0;
            if (!match) continue;
            DWORD old;
            if (VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                if (!original) original = (void*)iat->u1.Function;
                iat->u1.Function = (DWORD_PTR)hook;
                VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
            }
        }
    }
    return original;
}

static void InstallHooks()
{
    HMODULE exe = GetModuleHandleA(NULL);
    // Winsock 1.1 and 2 share the same ordinals for these two functions.
    void* l = PatchImport(exe, "WSOCK32.dll", 13, "listen", (void*)Hook_listen);
    void* c = PatchImport(exe, "WSOCK32.dll", 3, "closesocket", (void*)Hook_closesocket);
    void* l2 = PatchImport(exe, "WS2_32.dll", 13, "listen", (void*)Hook_listen);
    void* c2 = PatchImport(exe, "WS2_32.dll", 3, "closesocket", (void*)Hook_closesocket);
    Real_listen      = (PFN_listen)(l ? l : l2);
    Real_closesocket = (PFN_closesocket)(c ? c : c2);
    if (!Real_listen)      Real_listen = listen;
    if (!Real_closesocket) Real_closesocket = closesocket;
    Log("hooks: listen=%s closesocket=%s", (l || l2) ? "ok" : "MISSING", (c || c2) ? "ok" : "MISSING");
}

// ---------------------------------------------------------------------------
// Tunnel: TCP <-> Steam P2P
// ---------------------------------------------------------------------------
// Wire format on channel 0, reliable:  [u8 type|dirFlag][u32 connId][payload]
enum { MSG_OPEN = 1, MSG_DATA = 2, MSG_CLOSE = 3, MSG_FROM_HOST = 0x80 };

struct Conn {
    uint64_t    peer;
    uint32_t    id;
    bool        hostSide;     // true: we are the host, socket goes to WA's listen port
    SOCKET      s;
    bool        connecting;
    bool        closing;      // remote closed, flush `out` then close
    std::string out;          // pending bytes for the local socket
};

typedef std::pair<uint64_t, uint64_t> ConnKey;
static ConnKey MakeKey(uint64_t peer, uint32_t id, bool hostSide) { return ConnKey(peer, ((uint64_t)hostSide << 32) | id); }
static std::map<ConnKey, Conn*> g_conns;
static std::map<uint64_t, int>  g_peerIndex;
static uint32_t g_nextClientConnId = 1;
static SOCKET   g_clientListener = INVALID_SOCKET;

static void SetNonBlocking(SOCKET s)
{
    u_long one = 1; ioctlsocket(s, FIONBIO, &one);
    int nd = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nd, sizeof(nd));
}

static void SendMsg(uint64_t peer, uint8_t type, bool fromHost, uint32_t id, const char* data, uint32_t n)
{
    static std::vector<char> buf;
    buf.resize(5 + n);
    buf[0] = (char)(type | (fromHost ? MSG_FROM_HOST : 0));
    memcpy(&buf[1], &id, 4);
    if (n) memcpy(&buf[5], data, n);
    if (!steam::SendP2P(peer, buf.data(), (uint32_t)buf.size()))
        Log("SendP2PPacket failed (peer %llu, type %d, %u bytes)", (unsigned long long)peer, type, n);
}

static void DestroyConn(Conn* c, bool notifyRemote)
{
    if (notifyRemote) SendMsg(c->peer, MSG_CLOSE, c->hostSide, c->id, NULL, 0);
    if (c->s != INVALID_SOCKET) closesocket(c->s);
    g_conns.erase(MakeKey(c->peer, c->id, c->hostSide));
    Log("connection %u %s peer %llu closed", c->id, c->hostSide ? "from" : "to", (unsigned long long)c->peer);
    delete c;
}

static void CloseAllForPeer(uint64_t peer)
{
    std::vector<Conn*> v;
    for (std::map<ConnKey, Conn*>::iterator it = g_conns.begin(); it != g_conns.end(); ++it)
        if (it->second->peer == peer) v.push_back(it->second);
    for (size_t i = 0; i < v.size(); ++i) DestroyConn(v[i], false);
}

// Host: a remote player opened a stream -> connect to WA's listening port.
static void HostOpen(uint64_t peer, uint32_t id)
{
    int port = (int)g_hostPort;
    if (!port) {
        Log("OPEN from %llu but we are not hosting", (unsigned long long)peer);
        SendMsg(peer, MSG_CLOSE, true, id, NULL, 0);
        return;
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { SendMsg(peer, MSG_CLOSE, true, id, NULL, 0); return; }
    SetNonBlocking(s);

    uint32_t listenAddr = (uint32_t)g_hostAddr;
    sockaddr_in dst; memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((u_short)port);
    dst.sin_addr.s_addr = listenAddr ? listenAddr : htonl(INADDR_LOOPBACK);

    // Give each remote player a distinct loopback source address so WA does
    // not see every joiner as the same IP.
    if (!listenAddr || (ntohl(listenAddr) >> 24) == 127) {
        std::map<uint64_t, int>::iterator pi = g_peerIndex.find(peer);
        int idx = (pi == g_peerIndex.end()) ? (g_peerIndex[peer] = (int)g_peerIndex.size()) : pi->second;
        sockaddr_in src; memset(&src, 0, sizeof(src));
        src.sin_family = AF_INET;
        src.sin_addr.s_addr = htonl(0x7F000000u | (uint32_t)(2 + idx % 250));
        if (bind(s, (sockaddr*)&src, sizeof(src)) != 0)
            Log("bind to loopback alias failed (%d), using default source", WSAGetLastError());
    }

    if (connect(s, (sockaddr*)&dst, sizeof(dst)) != 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
        Log("local connect to WA failed (%d)", WSAGetLastError());
        closesocket(s);
        SendMsg(peer, MSG_CLOSE, true, id, NULL, 0);
        return;
    }
    Conn* c = new Conn();
    c->peer = peer; c->id = id; c->hostSide = true; c->s = s; c->connecting = true; c->closing = false;
    g_conns[MakeKey(peer, id, true)] = c;
    Log("player %s (%llu) connected, bridging to WA port %d", steam::FriendName(peer), (unsigned long long)peer, port);
}

static void HandlePacket(uint64_t from, const char* p, uint32_t n)
{
    if (n < 5) return;
    uint8_t type = (uint8_t)p[0];
    bool fromHost = (type & MSG_FROM_HOST) != 0;
    type &= ~MSG_FROM_HOST;
    uint32_t id; memcpy(&id, p + 1, 4);
    const char* data = p + 5; uint32_t len = n - 5;
    bool hostSide = !fromHost;   // message from a client targets our host-side conn

    if (type == MSG_OPEN) {
        if (fromHost) return;
        if (g_conns.count(MakeKey(from, id, true))) return;
        HostOpen(from, id);
        return;
    }
    std::map<ConnKey, Conn*>::iterator it = g_conns.find(MakeKey(from, id, hostSide));
    if (it == g_conns.end()) return;
    Conn* c = it->second;
    if (type == MSG_DATA) {
        c->out.append(data, len);
    } else if (type == MSG_CLOSE) {
        c->closing = true;
    }
}

static void ClientAccept()
{
    for (;;) {
        SOCKET s = accept(g_clientListener, NULL, NULL);
        if (s == INVALID_SOCKET) break;
        SetNonBlocking(s);
        Conn* c = new Conn();
        c->peer = g_clientHost; c->id = g_nextClientConnId++; c->hostSide = false;
        c->s = s; c->connecting = false; c->closing = false;
        g_conns[MakeKey(c->peer, c->id, false)] = c;
        SendMsg(c->peer, MSG_OPEN, false, c->id, NULL, 0);
        Log("WA connected to local proxy; opening Steam stream %u to host %s (%llu)",
            c->id, steam::FriendName(c->peer), (unsigned long long)c->peer);
    }
}

static bool StartClientListener()
{
    g_clientListener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_clientListener == INVALID_SOCKET) return false;
    BOOL excl = TRUE;
    setsockopt(g_clientListener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&excl, sizeof(excl));
    sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)g_clientPort);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // The previous WA instance may still be shutting down after a restart-to-join.
    for (int tries = 0; ; ++tries) {
        if (bind(g_clientListener, (sockaddr*)&a, sizeof(a)) == 0) break;
        if (tries >= 50) {
            Log("cannot bind 127.0.0.1:%d (%d)", g_clientPort, WSAGetLastError());
            closesocket(g_clientListener); g_clientListener = INVALID_SOCKET;
            return false;
        }
        Sleep(200);
    }
    listen(g_clientListener, 8);
    u_long one = 1; ioctlsocket(g_clientListener, FIONBIO, &one);
    Log("client proxy listening on 127.0.0.1:%d for host %llu", g_clientPort, (unsigned long long)g_clientHost);
    return true;
}

// ---------------------------------------------------------------------------
// Rich presence (advertise "Join Game" to friends while hosting)
// ---------------------------------------------------------------------------
static std::string g_urlParams;          // "?gameid=..&scheme=.." captured from /url
static int  g_presencePort = -1;
static std::string g_presenceParams;
static DWORD g_clipSeq = 0;

static void CaptureUrlFromClipboard()
{
    DWORD seq = GetClipboardSequenceNumber();
    if (seq == g_clipSeq) return;
    g_clipSeq = seq;
    if (!OpenClipboard(NULL)) return;
    std::string text;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const wchar_t* w = (const wchar_t*)GlobalLock(h);
        if (w) {
            int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
            if (n > 0) { text.resize(n); WideCharToMultiByte(CP_UTF8, 0, w, -1, &text[0], n, NULL, NULL); text.resize(n - 1); }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    if (text.compare(0, 5, "wa://") != 0) return;
    size_t q = text.find('?');
    std::string params = (q == std::string::npos) ? std::string() : text.substr(q);
    size_t end = params.find_first_of(" \t\r\n\"");
    if (end != std::string::npos) params.resize(end);
    if (params != g_urlParams) {
        g_urlParams = params;
        Log("captured game parameters from /url: %s", params.empty() ? "(none)" : params.c_str());
    }
}

static void UpdatePresence()
{
    int port = (int)g_hostPort;
    if (port) CaptureUrlFromClipboard();
    if (port == g_presencePort && g_urlParams == g_presenceParams) return;
    g_presencePort = port;
    g_presenceParams = g_urlParams;
    if (port) {
        char connect[256];
        snprintf(connect, sizeof(connect), "wa://127.0.0.1:%d%s /wkargs steamp2p=%llu",
                 kDefaultClientPort, g_urlParams.c_str(), (unsigned long long)steam::selfId);
        steam::SetRichPresence("status", "Hosting a game (join via Steam)");
        bool ok = steam::SetRichPresence("connect", connect);
        Log("rich presence connect=\"%s\" (%s)", connect, ok ? "ok" : "FAILED");
    } else {
        steam::ClearRichPresence();
        Log("rich presence cleared");
    }
}

// ---------------------------------------------------------------------------
// Restart-to-join (when a Steam join arrives while WA is already running)
// ---------------------------------------------------------------------------
static DWORD WINAPI JoinPromptThread(LPVOID param)
{
    std::string* args = (std::string*)param;
    std::string msg = "Join the Steam game you were invited to?\n\n"
                      "Worms Armageddon will restart and connect automatically.";
    if (MessageBoxA(NULL, msg.c_str(), "wkSteamP2P", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES) {
        char dll[MAX_PATH];
        GetModuleFileNameA(g_self, dll, MAX_PATH);
        char cmd[1024];
        snprintf(cmd, sizeof(cmd), "rundll32.exe \"%s\",WkRelaunch %lu %s", dll, GetCurrentProcessId(), args->c_str());
        STARTUPINFOA si; memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
        PROCESS_INFORMATION pi;
        if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, g_dir, &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
            Log("restarting W:A to join: %s", args->c_str());
            ExitProcess(0);
        }
        Log("failed to start relauncher (%lu)", GetLastError());
    }
    delete args;
    return 0;
}

// rundll32 entry point: wait for the old WA process to exit, then start WA again.
extern "C" __declspec(dllexport) void CALLBACK WkRelaunch(HWND, HINSTANCE, LPSTR cmdLine, int)
{
    char* rest = NULL;
    DWORD pid = strtoul(cmdLine, &rest, 10);
    while (rest && *rest == ' ') ++rest;
    if (pid) {
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (h) { WaitForSingleObject(h, 20000); CloseHandle(h); }
    }
    char dll[MAX_PATH], dir[MAX_PATH];
    GetModuleFileNameA(g_self, dll, MAX_PATH);
    strcpy(dir, dll);
    char* slash = strrchr(dir, '\\'); if (slash) *slash = 0;
    if (!GetEnvironmentVariableA("SteamAppId", NULL, 0)) SetEnvironmentVariableA("SteamAppId", "217200");
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "\"%s\\WA.exe\" %s", dir, rest ? rest : "");
    STARTUPINFOA si; memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
}

// ---------------------------------------------------------------------------
// Steam callbacks
// ---------------------------------------------------------------------------
static void HandleCallback(int id, void* param)
{
    switch (id) {
    case steam::kCB_P2PSessionRequest: {
        steam::P2PSessionRequest* r = (steam::P2PSessionRequest*)param;
        bool ok = steam::AcceptSession(r->remote);
        Log("P2P session request from %s (%llu): %s", steam::FriendName(r->remote),
            (unsigned long long)r->remote, ok ? "accepted" : "accept failed");
        break;
    }
    case steam::kCB_P2PSessionConnectFail: {
        steam::P2PSessionConnectFail* f = (steam::P2PSessionConnectFail*)param;
        Log("P2P session with %llu failed (error %d)", (unsigned long long)f->remote, f->error);
        CloseAllForPeer(f->remote);
        steam::CloseSession(f->remote);
        break;
    }
    case steam::kCB_GameRichPresenceJoinRequested: {
        steam::GameRichPresenceJoinRequested* j = (steam::GameRichPresenceJoinRequested*)param;
        char connect[257]; memcpy(connect, j->connect, 256); connect[256] = 0;
        Log("join request via Steam: %s", connect);
        if (strstr(connect, "steamp2p=")) {
            HANDLE t = CreateThread(NULL, 0, JoinPromptThread, new std::string(connect), 0, NULL);
            if (t) CloseHandle(t);
        }
        break;
    }
    }
}

static void PumpCallbacks()
{
    if (steam::runCallbacks) { steam::runCallbacks(); return; }
    steam::CallbackMsg m; int32_t ignored = 0;
    while (steam::bgetCallback(steam::pipe, &m, &ignored)) {
        HandleCallback(m.iCallback, m.pParam);
        steam::freeLastCallback(steam::pipe);
    }
}

// ---------------------------------------------------------------------------
// Worker thread
// ---------------------------------------------------------------------------
static void ParseCommandLine()
{
    const char* cl = GetCommandLineA();
    const char* p = strstr(cl, "steamp2p=");
    if (!p) return;
    g_clientHost = strtoull(p + 9, NULL, 10);
    const char* w = strstr(cl, "wa://127.0.0.1:");
    if (w) {
        int port = atoi(w + 15);
        if (port > 0 && port < 65536) g_clientPort = port;
    }
}

static void PumpNetwork()
{
    // Steam -> local
    static std::vector<char> buf(1 << 20);
    uint32_t size;
    while (steam::IsP2PAvailable(&size)) {
        if (size > buf.size()) buf.resize(size);
        uint32_t got = 0; uint64_t from = 0;
        if (!steam::ReadP2P(buf.data(), (uint32_t)buf.size(), &got, &from)) break;
        HandlePacket(from, buf.data(), got);
    }

    // local sockets
    fd_set rd, wr, ex;
    FD_ZERO(&rd); FD_ZERO(&wr); FD_ZERO(&ex);
    int count = 0;
    if (g_clientListener != INVALID_SOCKET) { FD_SET(g_clientListener, &rd); ++count; }
    std::vector<Conn*> conns;
    for (std::map<ConnKey, Conn*>::iterator it = g_conns.begin(); it != g_conns.end(); ++it) {
        Conn* c = it->second;
        if (count >= FD_SETSIZE - 1) break;
        conns.push_back(c);
        if (c->connecting) { FD_SET(c->s, &wr); FD_SET(c->s, &ex); }
        else {
            if (!c->closing) FD_SET(c->s, &rd);
            if (!c->out.empty()) FD_SET(c->s, &wr);
        }
        ++count;
    }
    timeval tv = { 0, 2000 };
    if (count == 0) { Sleep(2); return; }
    if (select(0, &rd, &wr, &ex, &tv) <= 0) return;

    if (g_clientListener != INVALID_SOCKET && FD_ISSET(g_clientListener, &rd)) ClientAccept();

    static char rbuf[16384];
    for (size_t i = 0; i < conns.size(); ++i) {
        Conn* c = conns[i];
        if (c->connecting) {
            if (FD_ISSET(c->s, &ex)) { Log("connect to WA port failed"); DestroyConn(c, true); continue; }
            if (FD_ISSET(c->s, &wr)) c->connecting = false;
            else continue;
        }
        if (FD_ISSET(c->s, &rd)) {
            int n = recv(c->s, rbuf, sizeof(rbuf), 0);
            if (n > 0) SendMsg(c->peer, MSG_DATA, c->hostSide, c->id, rbuf, (uint32_t)n);
            else if (n == 0 || WSAGetLastError() != WSAEWOULDBLOCK) { DestroyConn(c, true); continue; }
        }
    }
    // flush pending output / finish remote closes (conns may have changed above)
    std::vector<Conn*> done;
    for (std::map<ConnKey, Conn*>::iterator it = g_conns.begin(); it != g_conns.end(); ++it) {
        Conn* c = it->second;
        if (c->connecting) continue;
        while (!c->out.empty()) {
            int n = send(c->s, c->out.data(), (int)std::min<size_t>(c->out.size(), 65536), 0);
            if (n > 0) c->out.erase(0, n);
            else { if (WSAGetLastError() != WSAEWOULDBLOCK) { c->closing = true; c->out.clear(); } break; }
        }
        if (c->closing && c->out.empty()) done.push_back(c);
    }
    for (size_t i = 0; i < done.size(); ++i) DestroyConn(done[i], false);
}

static DWORD WINAPI Worker(LPVOID)
{
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    ParseCommandLine();
    if (g_clientHost) StartClientListener();   // listen early: WA may connect right away

    steam::handler = HandleCallback;
    Log("waiting for Steam...");
    DWORD start = GetTickCount();
    bool warned = false;
    while (!steam::TryInit()) {
        if (!warned && GetTickCount() - start > 30000) {
            Log("Steam API still unavailable after 30s (is W:A running through Steam?)");
            warned = true;
        }
        Sleep(250);
    }
    Log("Steam ready, local SteamID %llu (%s)", (unsigned long long)steam::selfId, steam::FriendName(steam::selfId));
    if (g_clientHost)
        Log("client mode: joining %s via Steam P2P", steam::FriendName(g_clientHost));

    DWORD lastPresence = 0;
    for (;;) {
        PumpCallbacks();
        PumpNetwork();
        DWORD now = GetTickCount();
        if (now - lastPresence > 500) { UpdatePresence(); lastPresence = now; }
    }
    return 0;
}

// ---------------------------------------------------------------------------
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    g_self = inst;
    DisableThreadLibraryCalls(inst);

    // Only activate inside WA.exe (rundll32 also loads us for WkRelaunch).
    char exe[MAX_PATH];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    const char* base = strrchr(exe, '\\'); base = base ? base + 1 : exe;
    if (_stricmp(base, "WA.exe") != 0) return TRUE;

    GetModuleFileNameA(inst, g_dir, MAX_PATH);
    char* slash = strrchr(g_dir, '\\'); if (slash) *slash = 0;

    InitializeCriticalSection(&g_logLock);
    char logPath[MAX_PATH + 32];
    snprintf(logPath, sizeof(logPath), "%s\\wkSteamP2P.log", g_dir);
    g_log = fopen(logPath, "w");
    Log("wkSteamP2P %s loaded", kVersion);

    InstallHooks();
    HANDLE t = CreateThread(NULL, 0, Worker, NULL, 0, NULL);
    if (t) CloseHandle(t);
    return TRUE;
}
