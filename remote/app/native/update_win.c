// Fetches a newer RoninDesk from its own page on GitHub and starts its
// installer, but only when the file is exactly the one GitHub lists.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>
#include <stdint.h>
#include <string.h>

#define MAX_SETUP (200u << 20)

static volatile LONG g_part;        // thousandths of the download done

typedef struct { HINTERNET net, site, ask; } Call;

static void hang_up(Call *c) {
    if (c->ask) WinHttpCloseHandle(c->ask);
    if (c->site) WinHttpCloseHandle(c->site);
    if (c->net) WinHttpCloseHandle(c->net);
    memset(c, 0, sizeof *c);
}

// Asks for an https page, following redirects that stay on https.
static int call(Call *c, const wchar_t *host, const wchar_t *path) {
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP, code = 0, n = sizeof code;
    memset(c, 0, sizeof *c);
    c->net = WinHttpOpen(L"RoninDesk", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!c->net) return 0;
    WinHttpSetTimeouts(c->net, 8000, 8000, 15000, 15000);
    WinHttpSetOption(c->net, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
    c->site = WinHttpConnect(c->net, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (c->site) c->ask = WinHttpOpenRequest(c->site, L"GET", path, NULL, NULL, NULL, WINHTTP_FLAG_SECURE);
    if (c->ask && WinHttpSendRequest(c->ask, NULL, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(c->ask, NULL) &&
        WinHttpQueryHeaders(c->ask, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &code, &n, NULL) && code == 200) return 1;
    hang_up(c);
    return 0;
}

static int widen(const uint8_t *s, size_t len, wchar_t *out, int cap) {
    if (len == 0 || len >= (size_t)cap) return 0;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)len, out, cap - 1);
    out[n > 0 ? n : 0] = 0;
    return n > 0;
}

// Reads a small page. Returns its size, or -1.
int64_t up_read(const uint8_t *host, size_t host_len, const uint8_t *path, size_t path_len, uint8_t *out, size_t cap) {
    wchar_t h[128], p[512];
    Call c;
    size_t at = 0;
    DWORD n = 0;
    if (!widen(host, host_len, h, 128) || !widen(path, path_len, p, 512) || !call(&c, h, p)) return -1;
    while (at < cap && WinHttpReadData(c.ask, out + at, (DWORD)(cap - at > 65536 ? 65536 : cap - at), &n) && n) at += n;
    hang_up(&c);
    return at > 0 && at < cap ? (int64_t)at : -1;
}

int64_t up_part(void) { return g_part; }

// A folder nobody else has put anything in, because installers load files that
// lie next to them.
static int fresh_folder(wchar_t *out) {
    wchar_t temp[MAX_PATH];
    uint8_t r[8];
    DWORD n = GetTempPathW(MAX_PATH, temp);
    if (!n || n > MAX_PATH - 80 || BCryptGenRandom(NULL, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return 0;
    wsprintfW(out, L"%sRoninDesk-%02x%02x%02x%02x%02x%02x%02x%02x", temp, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    return CreateDirectoryW(out, NULL);
}

// Downloads the installer and starts it. `want` is its SHA-256 and `size` its
// length. With `run` 0 it only checks. 1 = started, 0 = not allowed by the
// person, -1 = no connection, -2 = not the file it should be.
int64_t up_install(const uint8_t *path, size_t path_len, const uint8_t *want, size_t want_len, uint64_t size, uint32_t run) {
    static uint8_t buf[65536];
    wchar_t p[512], dir[MAX_PATH], file[MAX_PATH + 24];
    uint8_t got[32];
    BCRYPT_HASH_HANDLE hash = NULL;
    Call c;
    uint64_t at = 0;
    DWORD n = 0, wrote = 0;
    int64_t result = -1;
    InterlockedExchange(&g_part, 0);
    if (want_len != 32 || size == 0 || size > MAX_SETUP || !widen(path, path_len, p, 512)) return -2;
    if (!fresh_folder(dir)) return -1;
    wsprintfW(file, L"%s\\RoninDesk Setup.exe", dir);
    HANDLE f = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) { RemoveDirectoryW(dir); return -1; }
    if (call(&c, L"github.com", p)) {
        int ok = 1;
        while (ok && WinHttpReadData(c.ask, buf, sizeof buf, &n) && n) {
            at += n;
            ok = at <= size && WriteFile(f, buf, n, &wrote, NULL) && wrote == n;
            InterlockedExchange(&g_part, (LONG)(at * 1000 / size));
        }
        hang_up(&c);
        result = at == size && ok ? -2 : -1;
    }
    CloseHandle(f);
    // From here on nobody can change the file: it is checked and started while
    // this handle keeps it locked.
    f = result == -2 ? CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE;
    if (f != INVALID_HANDLE_VALUE) {
        int ok = BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, NULL, 0, NULL, 0, 0) == 0;
        for (at = 0; ok && ReadFile(f, buf, sizeof buf, &n, NULL) && n; at += n) ok = BCryptHashData(hash, buf, n, 0) == 0;
        if (ok) ok = BCryptFinishHash(hash, got, sizeof got, 0) == 0 && at == size && memcmp(got, want, 32) == 0;
        if (hash) BCryptDestroyHash(hash);
        if (ok && !run) result = 1;
        if (ok && run) {
            SHELLEXECUTEINFOW e = {0};
            e.cbSize = sizeof e;
            e.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
            e.lpFile = file;
            e.lpParameters = L"/update";
            e.lpDirectory = dir;
            e.nShow = SW_SHOWNORMAL;
            result = ShellExecuteExW(&e) ? 1 : 0;
        }
        CloseHandle(f);
    }
    // A started installer keeps its file; Windows clears the folder some day.
    if (DeleteFileW(file)) RemoveDirectoryW(dir);
    return result;
}
