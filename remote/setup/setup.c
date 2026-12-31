// RoninDesk Setup: puts the app on this PC, and replaces the versions that were
// still called Remote. Windows asks for permission before
// this program starts (see setup.manifest). The app itself is packed inside.
//
// Built with -DTRIAL it touches nothing but the folder in REMOTE_TRIAL and one
// registry key of its own, so that it can be tested without installing.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef TRIAL
#define ROOT HKEY_CURRENT_USER
#define KEYS L"SOFTWARE\\RemoteSetupTrial"
#else
#define ROOT HKEY_LOCAL_MACHINE
#define KEYS L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion"
#endif
#define SERVICE L"RemoteHost"
#define VERSION L"0.4.0"
#define GO 100

static wchar_t dir[MAX_PATH], exe[MAX_PATH + 16], menu[MAX_PATH + 16], desk[MAX_PATH + 16], why[600];
static wchar_t old_dir[MAX_PATH], old_exe[MAX_PATH + 16], old_menu[MAX_PATH + 16], data[MAX_PATH], old_data[MAX_PATH];
static int had_it, had_old, open_after = 1;
static HWND box;

static int find_places(void) {
    wchar_t apps[MAX_PATH], links[MAX_PATH], shared[MAX_PATH], top[MAX_PATH];
#ifdef TRIAL
    if (!GetEnvironmentVariableW(L"REMOTE_TRIAL", apps, 200)) return 0;
    wcscpy(links, apps);
    swprintf(shared, MAX_PATH, L"%ls\\data", apps);
    swprintf(top, MAX_PATH, L"%ls\\desktop", apps);
#else
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_PROGRAM_FILES, NULL, 0, apps)) || wcslen(apps) > 200) return 0;
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, links)) || wcslen(links) > 200) return 0;
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_COMMON_APPDATA, NULL, 0, shared)) || wcslen(shared) > 200) return 0;
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, top)) || wcslen(top) > 200) return 0;
#endif
    swprintf(dir, MAX_PATH, L"%ls\\RoninDesk", apps);
    swprintf(exe, MAX_PATH + 16, L"%ls\\ronindesk.exe", dir);
    swprintf(menu, MAX_PATH + 16, L"%ls\\RoninDesk.lnk", links);
    swprintf(desk, MAX_PATH + 16, L"%ls\\RoninDesk.lnk", top);
    swprintf(data, MAX_PATH, L"%ls\\RoninDesk", shared);
    swprintf(old_dir, MAX_PATH, L"%ls\\Remote", apps);
    swprintf(old_exe, MAX_PATH + 16, L"%ls\\remote.exe", old_dir);
    swprintf(old_menu, MAX_PATH + 16, L"%ls\\Remote.lnk", links);
    swprintf(old_data, MAX_PATH, L"%ls\\Remote", shared);
    return 1;
}

// Remembers which step failed and what Windows said about it.
static int failed(const wchar_t *step) {
    DWORD e = GetLastError();
    wchar_t said[400] = L"";
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, said, 400, NULL);
    swprintf(why, 600, L"%ls\n\nWindows says: %ls(error %lu)", step, said, e);
    return 0;
}

static int write_app(const wchar_t *to) {
    HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(10), (LPCWSTR)RT_RCDATA);
    HGLOBAL g = r ? LoadResource(NULL, r) : NULL;
    const void *p = g ? LockResource(g) : NULL;
    DWORD n = r ? SizeofResource(NULL, r) : 0, done = 0;
    if (!p || !n) return 0;
    HANDLE f = CreateFileW(to, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    int ok = WriteFile(f, p, n, &done, NULL) && done == n;
    DWORD e = GetLastError();
    CloseHandle(f);
    SetLastError(e);
    return ok;
}

static int make_link(const wchar_t *at) {
    IShellLinkW *s = NULL;
    IPersistFile *f = NULL;
    int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&s))) return 0;
    s->lpVtbl->SetPath(s, exe);
    s->lpVtbl->SetDescription(s, L"See and control your other PC");
    if (SUCCEEDED(s->lpVtbl->QueryInterface(s, &IID_IPersistFile, (void **)&f))) {
        ok = SUCCEEDED(f->lpVtbl->Save(f, at, TRUE));
        f->lpVtbl->Release(f);
    }
    s->lpVtbl->Release(s);
    return ok;
}

static int set(const wchar_t *key, const wchar_t *name, const wchar_t *text, DWORD number) {
    wchar_t full[200];
    HKEY k;
    swprintf(full, 200, L"%ls\\%ls", KEYS, key);
    LSTATUS e = RegCreateKeyExW(ROOT, full, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL);
    if (e == ERROR_SUCCESS) {
        e = text ? RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)text, (DWORD)((wcslen(text) + 1) * sizeof(wchar_t)))
                 : RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE *)&number, sizeof number);
        RegCloseKey(k);
    }
    SetLastError(e);
    return e == ERROR_SUCCESS;
}

// Asks a running copy of the app to finish, and the always-on part to stop.
static SC_HANDLE pause_old(SC_HANDLE m) {
#ifdef TRIAL
    (void)m;
    return NULL;
#else
    HWND h = FindWindowW(L"RemoteTray", NULL);
    if (h) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
        PostMessageW(h, WM_APP + 4, 0, 0);
        if (p) { WaitForSingleObject(p, 10000); CloseHandle(p); }
    }
    SC_HANDLE s = m ? OpenServiceW(m, SERVICE, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG) : NULL;
    SERVICE_STATUS st;
    if (!s) return NULL;
    ControlService(s, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 100 && QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED; i++) Sleep(100);
    return s;
#endif
}

// Removes what the versions called Remote left. Only their own files are
// touched, and a folder only goes when it is empty.
static void remove_old(void) {
    wchar_t t[MAX_PATH + 40], full[200];
    HKEY k;
    if (GetFileAttributesW(old_exe) != INVALID_FILE_ATTRIBUTES && !DeleteFileW(old_exe)) {
        swprintf(t, MAX_PATH + 40, L"%ls\\old-remote-%lu.exe", dir, GetTickCount());
        if (MoveFileW(old_exe, t)) MoveFileExW(t, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
    }
    RemoveDirectoryW(old_dir);
    DeleteFileW(old_menu);
    swprintf(full, 200, L"%ls\\Run", KEYS);
    if (RegOpenKeyExW(ROOT, full, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) { RegDeleteValueW(k, L"Remote"); RegCloseKey(k); }
    swprintf(full, 200, L"%ls\\Uninstall\\Remote", KEYS);
    RegDeleteKeyW(ROOT, full);
}

// Keys and paired PCs move along, so nothing has to be paired again.
static int move_data(void) {
    if (GetFileAttributesW(old_data) == INVALID_FILE_ATTRIBUTES || GetFileAttributesW(data) != INVALID_FILE_ATTRIBUTES) return 1;
    for (int i = 0; i < 20; i++) {
        if (MoveFileW(old_data, data)) return 1;
        Sleep(250);
    }
    return 0;
}

static int install(void) {
    wchar_t old[MAX_PATH + 40], t[MAX_PATH + 40];
    if (!CreateDirectoryW(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return failed(L"The folder in Program Files could not be made.");
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), s = pause_old(m);
    // A copy still in use cannot be replaced, but it can be renamed.
    swprintf(old, MAX_PATH + 40, L"%ls\\old-%lu.exe", dir, GetTickCount());
    int moved = MoveFileW(exe, old), ok = write_app(exe);
    if (!ok) {
        failed(L"The app could not be written to Program Files.");
        DeleteFileW(exe);
        if (moved) MoveFileW(old, exe);
    } else if (moved && !DeleteFileW(old)) MoveFileExW(old, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
    int brought = ok ? move_data() : 1;
    if (!brought) failed(L"Your paired PCs could not be moved over from the old version.");
    if (s) {
        swprintf(t, MAX_PATH + 40, L"\"%ls\" --service", exe);
        if (ok) ChangeServiceConfigW(s, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, t, NULL, NULL, NULL, NULL, NULL, L"RoninDesk");
        StartServiceW(s, 0, NULL);
        CloseServiceHandle(s);
    }
    if (m) CloseServiceHandle(m);
    if (!ok || !brought) return 0;
    if (!make_link(menu)) return failed(L"The Start menu entry could not be made.");
    if (!make_link(desk)) return failed(L"The desktop shortcut could not be made.");
    SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, desk, NULL);
    swprintf(t, MAX_PATH + 40, L"\"%ls\" --tray", exe);
    if (!set(L"Run", L"RoninDesk", t, 0)) return failed(L"RoninDesk could not be set to start with Windows.");
    swprintf(t, MAX_PATH + 40, L"\"%ls\" --uninstall", exe);
    if (!set(L"Uninstall\\RoninDesk", L"DisplayName", L"RoninDesk", 0) || !set(L"Uninstall\\RoninDesk", L"UninstallString", t, 0) ||
        !set(L"Uninstall\\RoninDesk", L"Publisher", L"RoninDesk", 0) ||
        !set(L"Uninstall\\RoninDesk", L"DisplayVersion", VERSION, 0) || !set(L"Uninstall\\RoninDesk", L"DisplayIcon", exe, 0) ||
        !set(L"Uninstall\\RoninDesk", L"InstallLocation", dir, 0) || !set(L"Uninstall\\RoninDesk", L"NoModify", NULL, 1) ||
        !set(L"Uninstall\\RoninDesk", L"NoRepair", NULL, 1) || !set(L"Uninstall\\RoninDesk", L"EstimatedSize", NULL, 9000))
        return failed(L"RoninDesk could not be added to the list of installed apps.");
    remove_old();
    return 1;
}

// ---- the pages -------------------------------------------------------------

static int quick;     // started by the app's own Update button: nothing to ask

static void page(HWND h, int which);

static DWORD WINAPI work(void *unused) {
    (void)unused;
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int ok = install();
    if (SUCCEEDED(com)) CoUninitialize();
    Sleep(600);  // long enough to see that something happened
    page(box, ok ? 3 : 4);
    return 0;
}

static HRESULT CALLBACK on_page(HWND h, UINT what, WPARAM w, LPARAM l, LONG_PTR which) {
    (void)l;
    if (which == 1 && what == TDN_BUTTON_CLICKED && w == GO) { page(h, 2); return S_FALSE; }
    if (which == 2 && (what == TDN_NAVIGATED || (quick && what == TDN_CREATED))) {
        SendMessageW(h, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
        SendMessageW(h, TDM_ENABLE_BUTTON, IDCANCEL, FALSE);
        box = h;
        HANDLE t = CreateThread(NULL, 0, work, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    if (which == 2 && what == TDN_BUTTON_CLICKED) return S_FALSE;
    if (which == 3 && what == TDN_NAVIGATED && quick) PostMessageW(h, TDM_CLICK_BUTTON, IDOK, 0);
    if (which == 3 && what == TDN_VERIFICATION_CLICKED) open_after = (int)w;
    return S_OK;
}

static void fill(TASKDIALOGCONFIG *c, int which) {
    static const TASKDIALOG_BUTTON start[] = { { GO, L"Install" } }, again[] = { { GO, L"Update" } }, end[] = { { IDOK, L"Finish" } };
    memset(c, 0, sizeof *c);
    c->cbSize = sizeof *c;
    c->hInstance = GetModuleHandleW(NULL);
    c->pszWindowTitle = L"RoninDesk Setup";
    c->dwFlags = TDF_USE_HICON_MAIN | TDF_CAN_BE_MINIMIZED;
    c->hMainIcon = (HICON)LoadImageW(c->hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED);
    c->cxWidth = 240;
    c->pfCallback = on_page;
    c->lpCallbackData = which;
    if (which == 1) {
        c->pszMainInstruction = had_it ? L"Update RoninDesk on this PC?" : L"Install RoninDesk on this PC?";
        c->pszContent = had_it ? L"The new version replaces the old one. Your paired PCs and settings stay."
                               : had_old ? L"It replaces Remote, the old name of this app. Your paired PCs and settings stay."
                               : L"It goes into Program Files, with a shortcut on the desktop and in the Start menu. It starts with Windows and needs 9 MB.";
        c->pButtons = had_it ? again : start;
        c->cButtons = 1;
        c->nDefaultButton = GO;
        c->dwCommonButtons = TDCBF_CANCEL_BUTTON;
        c->dwFlags |= TDF_ALLOW_DIALOG_CANCELLATION;
    } else if (which == 2) {
        c->pszMainInstruction = had_it ? L"Updating RoninDesk..." : L"Installing RoninDesk...";
        c->dwFlags |= TDF_SHOW_MARQUEE_PROGRESS_BAR;
        c->dwCommonButtons = TDCBF_CANCEL_BUTTON;
    } else if (which == 3) {
        c->pszMainInstruction = L"RoninDesk is installed";
        c->pszContent = L"Open it from the desktop, the Start menu, or its icon next to the clock.";
        c->pszVerificationText = L"Open RoninDesk now";
        c->dwFlags |= TDF_VERIFICATION_FLAG_CHECKED | TDF_ALLOW_DIALOG_CANCELLATION;
        c->pButtons = end;
        c->cButtons = 1;
    } else {
        c->pszMainInstruction = L"RoninDesk could not be installed";
        c->pszContent = why;
        c->dwFlags |= TDF_ALLOW_DIALOG_CANCELLATION;
        c->dwCommonButtons = TDCBF_CLOSE_BUTTON;
    }
}

static void page(HWND h, int which) {
    TASKDIALOGCONFIG c;
    fill(&c, which);
    SendMessageW(h, TDM_NAVIGATE_PAGE, 0, (LPARAM)&c);
}

int WINAPI wWinMain(HINSTANCE me, HINSTANCE before, wchar_t *args, int show) {
    TASKDIALOGCONFIG c;
    int pressed = 0;
    (void)me; (void)before; (void)show;
    if (!find_places()) return 1;
    had_it = GetFileAttributesW(exe) != INVALID_FILE_ATTRIBUTES;
    had_old = GetFileAttributesW(old_exe) != INVALID_FILE_ATTRIBUTES;
    quick = had_it && wcsstr(args, L"/update") != NULL;
    fill(&c, quick ? 2 : 1);
    if (FAILED(TaskDialogIndirect(&c, &pressed, NULL, NULL))) return 1;
    if (pressed != IDOK || !open_after) return 0;
#ifndef TRIAL
    // Through Explorer, so that the app does not keep administrator rights.
    wchar_t t[MAX_PATH + 20];
    swprintf(t, MAX_PATH + 20, L"\"%ls\"", exe);
    ShellExecuteW(NULL, L"open", L"explorer.exe", t, NULL, SW_SHOWNORMAL);
#endif
    return 0;
}
