// Fake steam_api.dll for local testing of wkSteamP2P under Wine.
// Steam IDs are UDP port numbers on 127.0.0.1; "P2P" packets are UDP datagrams.
// Set FAKE_STEAM_ID=<port> in the environment of each test process.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <set>
#include <string>

#define TC __attribute__((thiscall))

struct Obj { void** vtbl; };
struct Pkt { uint64_t from; std::string data; };
struct CB  { int id; std::string data; };

static SOCKET g_sock = INVALID_SOCKET;
static uint64_t g_self = 0;
static std::deque<Pkt> g_pkts;
static std::set<uint64_t> g_accepted, g_requested;
static std::deque<CB> g_cbs;
static std::string g_cbCur;
static CRITICAL_SECTION g_cs;

static void Init()
{
    static bool done = false;
    if (done) return;
    done = true;
    InitializeCriticalSection(&g_cs);
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    char buf[32] = {0};
    GetEnvironmentVariableA("FAKE_STEAM_ID", buf, sizeof(buf));
    g_self = strtoull(buf, NULL, 10);
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int sz = 4 << 20;
    setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, (char*)&sz, sizeof(sz));
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((u_short)g_self);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(g_sock, (sockaddr*)&a, sizeof(a));
    u_long one = 1; ioctlsocket(g_sock, FIONBIO, &one);
    fprintf(stderr, "[fake_steam] id=%llu\n", (unsigned long long)g_self);
}

static void Poll()
{
    char buf[70000];
    for (;;) {
        int n = recv(g_sock, buf, sizeof(buf), 0);
        if (n < 8) break;
        Pkt p; memcpy(&p.from, buf, 8); p.data.assign(buf + 8, n - 8);
        EnterCriticalSection(&g_cs);
        if (!g_accepted.count(p.from) && !g_requested.count(p.from)) {
            g_requested.insert(p.from);
            CB cb; cb.id = 1202; cb.data.assign((char*)&p.from, 8);
            g_cbs.push_back(cb);
        }
        g_pkts.push_back(p);
        LeaveCriticalSection(&g_cs);
    }
}

static void TC Bad(void*) { fprintf(stderr, "[fake_steam] unexpected vtable call\n"); abort(); }

// --- networking
static uint8_t TC Net_Send(void*, uint64_t to, const void* d, uint32_t n, int type, int ch)
{
    if (type != 2 || ch != 0) fprintf(stderr, "[fake_steam] unexpected send type %d ch %d\n", type, ch);
    std::string b((char*)&g_self, 8); b.append((const char*)d, n);
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((u_short)to); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return sendto(g_sock, b.data(), (int)b.size(), 0, (sockaddr*)&a, sizeof(a)) == (int)b.size();
}
static std::deque<Pkt>::iterator FirstReady()
{
    for (std::deque<Pkt>::iterator it = g_pkts.begin(); it != g_pkts.end(); ++it)
        if (g_accepted.count(it->from)) return it;
    return g_pkts.end();
}
static uint8_t TC Net_IsAvail(void*, uint32_t* sz, int)
{
    Poll();
    EnterCriticalSection(&g_cs);
    std::deque<Pkt>::iterator it = FirstReady();
    bool ok = it != g_pkts.end();
    if (ok) *sz = (uint32_t)it->data.size();
    LeaveCriticalSection(&g_cs);
    return ok;
}
static uint8_t TC Net_Read(void*, void* dst, uint32_t cap, uint32_t* sz, uint64_t* from, int)
{
    EnterCriticalSection(&g_cs);
    std::deque<Pkt>::iterator it = FirstReady();
    bool ok = it != g_pkts.end() && it->data.size() <= cap;
    if (ok) { memcpy(dst, it->data.data(), it->data.size()); *sz = (uint32_t)it->data.size(); *from = it->from; g_pkts.erase(it); }
    LeaveCriticalSection(&g_cs);
    return ok;
}
static uint8_t TC Net_Accept(void*, uint64_t id) { EnterCriticalSection(&g_cs); g_accepted.insert(id); LeaveCriticalSection(&g_cs); return 1; }
static uint8_t TC Net_Close(void*, uint64_t) { return 1; }

// --- user
static uint8_t TC User_LoggedOn(void*) { return 1; }
static uint64_t* TC User_GetSteamID(void*, uint64_t* r) { *r = g_self; return r; }

// --- friends
static const char* TC Fr_Name(void*, uint64_t id) { static char b[32]; snprintf(b, 32, "user%llu", (unsigned long long)id); return b; }
static uint8_t TC Fr_SetRP(void*, const char* k, const char* v)
{
    fprintf(stderr, "[fake_steam] RP %s=%s\n", k, v);
    if (!strcmp(k, "connect")) {   // expose for the test harness
        char path[MAX_PATH]; snprintf(path, sizeof(path), "connect_%llu.txt", (unsigned long long)g_self);
        FILE* f = fopen(path, "w"); if (f) { fputs(v, f); fclose(f); }
    }
    return 1;
}
static void TC Fr_ClearRP(void*) { fprintf(stderr, "[fake_steam] RP cleared\n"); }

static void* g_netV[8], *g_userV[3], *g_frV[38];
static Obj g_net = { g_netV }, g_user = { g_userV }, g_fr = { g_frV };

static void SetupVtables()
{
    for (int i = 0; i < 8; ++i)  g_netV[i] = (void*)Bad;
    for (int i = 0; i < 3; ++i)  g_userV[i] = (void*)Bad;
    for (int i = 0; i < 38; ++i) g_frV[i] = (void*)Bad;
    g_netV[0] = (void*)Net_Send; g_netV[1] = (void*)Net_IsAvail; g_netV[2] = (void*)Net_Read;
    g_netV[3] = (void*)Net_Accept; g_netV[4] = (void*)Net_Close;
    g_userV[1] = (void*)User_LoggedOn; g_userV[2] = (void*)User_GetSteamID;
    g_frV[7] = (void*)Fr_Name; g_frV[36] = (void*)Fr_SetRP; g_frV[37] = (void*)Fr_ClearRP;
}

struct CallbackMsg { int32_t hUser; int32_t iCallback; uint8_t* pParam; int32_t cbParam; };

extern "C" {
__declspec(dllexport) void* SteamUser()       { Init(); SetupVtables(); return &g_user; }
__declspec(dllexport) void* SteamFriends()    { Init(); SetupVtables(); return &g_fr; }
__declspec(dllexport) void* SteamNetworking() { Init(); SetupVtables(); return &g_net; }
__declspec(dllexport) int32_t SteamAPI_GetHSteamPipe() { return 1; }
__declspec(dllexport) uint8_t Steam_BGetCallback(int32_t, CallbackMsg* m, int32_t*)
{
    Poll();
    EnterCriticalSection(&g_cs);
    bool ok = !g_cbs.empty();
    if (ok) {
        g_cbCur = g_cbs.front().data; m->iCallback = g_cbs.front().id; g_cbs.pop_front();
        m->hUser = 1; m->pParam = (uint8_t*)&g_cbCur[0]; m->cbParam = (int32_t)g_cbCur.size();
    }
    LeaveCriticalSection(&g_cs);
    return ok;
}
__declspec(dllexport) void Steam_FreeLastCallback(int32_t) {}
}
