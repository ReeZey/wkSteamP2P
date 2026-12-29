// Stand-in for WA.exe used to test wkSteamP2P.
//   WA.exe host            -> listens on TCP 17011 and echoes everything back
//   WA.exe wa://127.0.0.1:17099 /wkargs steamp2p=<hostid>
//                          -> connects to the module's local proxy, sends data,
//                             verifies the echo
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <vector>

static int Host()
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons(17011); a.sin_addr.s_addr = INADDR_ANY;
    if (bind(l, (sockaddr*)&a, sizeof(a)) != 0) { printf("host: bind failed\n"); return 1; }
    listen(l, 4);   // goes through the module's IAT hook
    printf("host: listening on 17011\n"); fflush(stdout);
    for (;;) {
        sockaddr_in peer; int len = sizeof(peer);
        SOCKET s = accept(l, (sockaddr*)&peer, &len);
        if (s == INVALID_SOCKET) break;
        printf("host: accepted connection from %s\n", inet_ntoa(peer.sin_addr)); fflush(stdout);
        char buf[8192]; int n; long total = 0;
        while ((n = recv(s, buf, sizeof(buf), 0)) > 0) {
            total += n;
            for (int off = 0; off < n;) { int m = send(s, buf + off, n - off, 0); if (m <= 0) break; off += m; }
        }
        printf("host: connection closed after %ld bytes\n", total); fflush(stdout);
        closesocket(s);
    }
    return 0;
}

static int Client()
{
    Sleep(1500);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons(17099); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (sockaddr*)&a, sizeof(a)) != 0) { printf("client: connect failed %d\n", WSAGetLastError()); return 1; }
    const int N = 300000;
    std::vector<char> out(N), in(N);
    for (int i = 0; i < N; ++i) out[i] = (char)(i * 7 + (i >> 9));
    DWORD t0 = GetTickCount();
    int sent = 0, got = 0;
    while (sent < N) { int m = send(s, &out[sent], (N - sent) < 5000 ? (N - sent) : 5000, 0); if (m <= 0) break; sent += m; }
    while (got < N) { int m = recv(s, &in[got], N - got, 0); if (m <= 0) break; got += m; }
    bool ok = got == N && memcmp(&out[0], &in[0], N) == 0;
    printf("client: sent %d, echoed %d in %lu ms -> %s\n", sent, got, GetTickCount() - t0, ok ? "PASS" : "FAIL");
    closesocket(s);
    Sleep(500);
    return ok ? 0 : 2;
}

int main(int argc, char** argv)
{
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    LoadLibraryA("steam_api.dll");
    LoadLibraryA("steamclient.dll");
    if (!LoadLibraryA("wkSteamP2P.dll")) { printf("cannot load wkSteamP2P.dll\n"); return 1; }
    if (argc > 1 && !strcmp(argv[1], "host")) return Host();
    int r = Client();
    ExitProcess(r);
}
