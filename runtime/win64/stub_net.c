/* Network off: WinHTTP, Winsock and IP Helper. WSAStartup succeeds (the game
 * expects Winsock to exist), but no socket can be opened and no name resolves,
 * so every online feature reports "offline" through its own error path. */
#include "win64_shim.h"

#define WSAENETDOWN   10050
#define WSAHOST_NOT_FOUND 11001
#define INVALID_SOCKET ((uint64_t)~0ull)
#define SOCKET_ERROR  (-1)
static int g_wsa_err;

static int w64_WSAStartup(uint16_t ver, void *data) {
    if (data) { memset(data, 0, 408); ((uint16_t *)data)[0] = ver; ((uint16_t *)data)[1] = 0x0202; }
    return 0;
}
static int w64_WSACleanup(void) { return 0; }
static int w64_WSAGetLastError(void) { return g_wsa_err; }
static uint64_t w64_socket(int af, int type, int proto) { (void)af; (void)type; (void)proto; g_wsa_err = WSAENETDOWN; return INVALID_SOCKET; }
static uint64_t w64_WSASocketW(int af, int type, int proto, void *pi, unsigned g, DWORD fl) {
    (void)af; (void)type; (void)proto; (void)pi; (void)g; (void)fl; g_wsa_err = WSAENETDOWN; return INVALID_SOCKET; }
static int w64_sockfail(void) { g_wsa_err = WSAENETDOWN; return SOCKET_ERROR; }
static int w64_getaddrinfo(const char *n, const char *s, const void *h, void **res) {
    (void)n; (void)s; (void)h; if (res) *res = NULL; return WSAHOST_NOT_FOUND; }
static void w64_freeaddrinfo(void *ai) { (void)ai; }
static void *w64_gethostbyname(const char *n) { (void)n; g_wsa_err = WSAHOST_NOT_FOUND; return NULL; }
static int w64_gethostname(char *buf, int len) { if (buf && len > 8) { strcpy(buf, "android"); return 0; } return w64_sockfail(); }
static uint16_t w64_htons(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static uint32_t w64_htonl(uint32_t v) { return __builtin_bswap32(v); }
static int w64___WSAFDIsSet(uint64_t s, void *set) { (void)s; (void)set; return 0; }
static const char *w64_inet_ntoa(uint32_t a) { (void)a; return "0.0.0.0"; }
static const char *w64_inet_ntop(int af, const void *src, char *dst, size_t n) { (void)af; (void)src; if (dst && n) dst[0] = 0; return NULL; }
static int w64_inet_pton(int af, const char *src, void *dst) { (void)af; (void)src; (void)dst; return 0; }

/* WinHTTP: no session. */
#define ERROR_WINHTTP_INTERNAL_ERROR 12004
static HANDLE w64_WinHttpOpen(LPCWSTR a, DWORD t, LPCWSTR p, LPCWSTR b, DWORD f) {
    (void)a; (void)t; (void)p; (void)b; (void)f; W64_ONCE("WinHttpOpen -> NULL (offline)");
    w64_set_last_error(ERROR_WINHTTP_INTERNAL_ERROR); return NULL; }
static HANDLE w64_WinHttpNull(void) { w64_set_last_error(ERROR_WINHTTP_INTERNAL_ERROR); return NULL; }
static BOOL w64_WinHttpFalse(void) { w64_set_last_error(ERROR_WINHTTP_INTERNAL_ERROR); return FALSE; }
static BOOL w64_WinHttpCloseHandle(HANDLE h) { (void)h; return TRUE; }
static void *w64_WinHttpSetStatusCallback(HANDLE h, void *cb, DWORD f, ULONG_PTR r) { (void)h; (void)cb; (void)f; (void)r; return NULL; }

/* IP Helper: no adapters. */
static DWORD w64_GetAdaptersAddresses(DWORD fam, DWORD fl, void *r, void *a, DWORD *sz) {
    (void)fam; (void)fl; (void)r; (void)a; if (sz) *sz = 0; return ERROR_NO_DATA; }
static DWORD w64_GetIpForwardTable(void *t, DWORD *sz, BOOL o) { (void)t; (void)o; if (sz) *sz = 0; return ERROR_NO_DATA; }

#define F(dll, name, fn) { dll, name, (W64Fn)fn }
const W64Shim w64_net_shims[] = {
    W64_SHIM("WS2_32.dll", WSAStartup), W64_SHIM("WS2_32.dll", WSACleanup), W64_SHIM("WS2_32.dll", WSAGetLastError),
    W64_SHIM("WS2_32.dll", socket), W64_SHIM("WS2_32.dll", WSASocketW),
    W64_SHIM("WS2_32.dll", getaddrinfo), W64_SHIM("WS2_32.dll", freeaddrinfo), W64_SHIM("WS2_32.dll", gethostbyname),
    W64_SHIM("WS2_32.dll", gethostname), W64_SHIM("WS2_32.dll", htons), F("WS2_32.dll", "ntohs", w64_htons),
    W64_SHIM("WS2_32.dll", htonl), F("WS2_32.dll", "ntohl", w64_htonl), W64_SHIM("WS2_32.dll", __WSAFDIsSet),
    W64_SHIM("WS2_32.dll", inet_ntoa), W64_SHIM("WS2_32.dll", inet_ntop), W64_SHIM("WS2_32.dll", inet_pton),
    F("WS2_32.dll", "connect", w64_sockfail), F("WS2_32.dll", "bind", w64_sockfail), F("WS2_32.dll", "listen", w64_sockfail),
    F("WS2_32.dll", "accept", w64_sockfail), F("WS2_32.dll", "send", w64_sockfail), F("WS2_32.dll", "sendto", w64_sockfail),
    F("WS2_32.dll", "recv", w64_sockfail), F("WS2_32.dll", "recvfrom", w64_sockfail), F("WS2_32.dll", "select", w64_sockfail),
    F("WS2_32.dll", "WSAPoll", w64_sockfail), F("WS2_32.dll", "setsockopt", w64_sockfail), F("WS2_32.dll", "ioctlsocket", w64_sockfail),
    F("WS2_32.dll", "getsockname", w64_sockfail), F("WS2_32.dll", "shutdown", w64_sockfail), F("WS2_32.dll", "closesocket", w64_sockfail),
    W64_SHIM("WINHTTP.dll", WinHttpOpen), F("WINHTTP.dll", "WinHttpConnect", w64_WinHttpNull),
    F("WINHTTP.dll", "WinHttpOpenRequest", w64_WinHttpNull), F("WINHTTP.dll", "WinHttpSendRequest", w64_WinHttpFalse),
    F("WINHTTP.dll", "WinHttpReceiveResponse", w64_WinHttpFalse), F("WINHTTP.dll", "WinHttpQueryHeaders", w64_WinHttpFalse),
    F("WINHTTP.dll", "WinHttpAddRequestHeaders", w64_WinHttpFalse), F("WINHTTP.dll", "WinHttpQueryDataAvailable", w64_WinHttpFalse),
    F("WINHTTP.dll", "WinHttpReadData", w64_WinHttpFalse), W64_SHIM("WINHTTP.dll", WinHttpCloseHandle),
    W64_SHIM("WINHTTP.dll", WinHttpSetStatusCallback),
    W64_SHIM("IPHLPAPI.DLL", GetAdaptersAddresses), W64_SHIM("IPHLPAPI.DLL", GetIpForwardTable),
    { NULL, NULL, NULL }
};
