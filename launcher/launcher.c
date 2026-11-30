/* FW_Coop_Launcher.exe - starts Fire Warrior for co-op (host or join) with the co-op proxy.
 * Settings: <game>\coop.ini [coop] (level, mode, debug) and the game's fw.config.xml
 * (mMPPlayerName, mWindowed). It must sit in the game folder, next to FireWarrior.exe. */
#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const g_levels[21] = {
    "L00  Basic Training", "L01_a  The Drop", "L01_b", "L02", "L03_a", "L03_b", "L04",
    "L05_a", "L05_b", "L06", "L07", "L08", "L09", "L10", "L11", "L12", "L13", "L14",
    "L15_a", "L15_b", "L16  The Face of Chaos" };
/* coop.ini difficulty (host decides): NPC damage on players and NPC health, see npc_sync.inc */
static const char *const g_diff[5] = { "Easy", "Normal", "Hard", "Very hard", "Insane" };
static const char *const g_diff_key[5] = { "easy", "normal", "hard", "veryhard", "insane" };

enum { ID_HOST = 100, ID_JOIN, ID_IP, ID_ROOM, ID_NAME, ID_LEVEL, ID_DIFF, ID_MODE, ID_WINDOWED, ID_DEBUG,
       ID_START, ID_LOCAL, ID_STATUS };
static char g_dir[MAX_PATH], g_ini[MAX_PATH], g_cfg[MAX_PATH], g_exe[MAX_PATH];
static HWND g_wnd;
static HFONT g_font;

static void status(const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt); _vsnprintf(b, sizeof(b) - 1, fmt, a); va_end(a);
    b[sizeof(b) - 1] = 0;
    SetDlgItemTextA(g_wnd, ID_STATUS, b);
}

/* ---------------------------------------------------------------- fw.config.xml */
static char *read_all(const char *p, DWORD *n)
{
    HANDLE h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    char *b;
    DWORD got = 0;
    *n = 0;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    *n = GetFileSize(h, NULL);
    b = (char *)malloc(*n + 1);
    if (b && (!ReadFile(h, b, *n, &got, NULL) || got != *n)) { free(b); b = NULL; }
    CloseHandle(h);
    if (b) b[*n] = 0;
    return b;
}
static int xml_get(const char *tag, char *out, int cap)
{
    DWORD n;
    char *b = read_all(g_cfg, &n), open_[64], *s, *e;
    out[0] = 0;
    if (!b) return 0;
    sprintf(open_, "<%s>", tag);
    s = strstr(b, open_);
    if (s) {
        s += strlen(open_);
        e = strchr(s, '<');
        if (e && e - s < cap) { memcpy(out, s, e - s); out[e - s] = 0; }
    }
    free(b);
    return out[0] != 0;
}
static int xml_set(const char *tag, const char *val)
{
    DWORD n, put = 0;
    char *b = read_all(g_cfg, &n), open_[64], *s, *e, *o;
    HANDLE h;
    int ok;
    if (!b) return 0;
    sprintf(open_, "<%s>", tag);
    s = strstr(b, open_);
    if (!s || !(e = strchr(s + strlen(open_), '<'))) { free(b); return 0; }
    s += strlen(open_);
    o = (char *)malloc(n + strlen(val) + 1);
    memcpy(o, b, s - b);
    strcpy(o + (s - b), val);
    strcat(o + (s - b), e);
    h = CreateFileA(g_cfg, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    ok = h != INVALID_HANDLE_VALUE && WriteFile(h, o, (DWORD)strlen(o), &put, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    free(o); free(b);
    return ok;
}

/* ---------------------------------------------------------------- UI */
static HWND add(const char *cls, const char *text, DWORD style, int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowExA(!strcmp(cls, "EDIT") ? WS_EX_CLIENTEDGE : 0, cls, text, WS_CHILD | WS_VISIBLE | style,
                             x, y, w, h, g_wnd, (HMENU)(INT_PTR)id, GetModuleHandleA(NULL), NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return c;
}
static void update_enabled(void)
{
    int host = IsDlgButtonChecked(g_wnd, ID_HOST) == BST_CHECKED;
    EnableWindow(GetDlgItem(g_wnd, ID_IP), !host);
    EnableWindow(GetDlgItem(g_wnd, ID_ROOM), host);
    EnableWindow(GetDlgItem(g_wnd, ID_LEVEL), host);
    EnableWindow(GetDlgItem(g_wnd, ID_DIFF), host);
    SetDlgItemTextA(g_wnd, ID_START, host ? "Host game" : "Join game");
}
static void load_settings(void)
{
    char v[128];
    int i;
    GetPrivateProfileStringA("launcher", "role", "host", v, sizeof(v), g_ini);
    CheckRadioButton(g_wnd, ID_HOST, ID_JOIN, _stricmp(v, "join") ? ID_HOST : ID_JOIN);
    GetPrivateProfileStringA("launcher", "host_ip", "127.0.0.1", v, sizeof(v), g_ini);
    SetDlgItemTextA(g_wnd, ID_IP, v);
    GetPrivateProfileStringA("launcher", "room", "Fire Warrior Co-op", v, sizeof(v), g_ini);
    SetDlgItemTextA(g_wnd, ID_ROOM, v);
    if (!xml_get("mMPPlayerName", v, sizeof(v))) strcpy(v, "Player");
    SetDlgItemTextA(g_wnd, ID_NAME, v);
    GetPrivateProfileStringA("coop", "level", "L01_a", v, sizeof(v), g_ini);
    SendDlgItemMessageA(g_wnd, ID_LEVEL, CB_SETCURSEL, 1, 0);
    for (i = 0; i < 21; i++) {
        size_t n = strlen(v);
        if (n && !_strnicmp(g_levels[i], v, n) && (g_levels[i][n] == 0 || g_levels[i][n] == ' '))
            SendDlgItemMessageA(g_wnd, ID_LEVEL, CB_SETCURSEL, i, 0);
    }
    GetPrivateProfileStringA("coop", "difficulty", "normal", v, sizeof(v), g_ini);
    SendDlgItemMessageA(g_wnd, ID_DIFF, CB_SETCURSEL, 1, 0);
    for (i = 0; i < 5; i++) if (!_stricmp(v, g_diff_key[i])) SendDlgItemMessageA(g_wnd, ID_DIFF, CB_SETCURSEL, i, 0);
    GetPrivateProfileStringA("coop", "mode", "coop", v, sizeof(v), g_ini);
    SendDlgItemMessageA(g_wnd, ID_MODE, CB_SETCURSEL, _stricmp(v, "versus") ? 0 : 1, 0);
    xml_get("mWindowed", v, sizeof(v));
    CheckDlgButton(g_wnd, ID_WINDOWED, !_stricmp(v, "true") ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(g_wnd, ID_DEBUG, GetPrivateProfileIntA("coop", "debug", 0, g_ini) ? BST_CHECKED : BST_UNCHECKED);
    update_enabled();
}
static int save_settings(void)
{
    char v[128], esc[256], *q = esc, *p;
    int i, dbg = IsDlgButtonChecked(g_wnd, ID_DEBUG) == BST_CHECKED;
    WritePrivateProfileStringA("launcher", "role", IsDlgButtonChecked(g_wnd, ID_HOST) == BST_CHECKED ? "host" : "join", g_ini);
    GetDlgItemTextA(g_wnd, ID_IP, v, sizeof(v));
    WritePrivateProfileStringA("launcher", "host_ip", v, g_ini);
    GetDlgItemTextA(g_wnd, ID_ROOM, v, sizeof(v));
    WritePrivateProfileStringA("launcher", "room", v, g_ini);
    i = (int)SendDlgItemMessageA(g_wnd, ID_LEVEL, CB_GETCURSEL, 0, 0);
    if (i < 0 || i > 20) i = 1;
    strcpy(v, g_levels[i]);
    if ((p = strchr(v, ' ')) != NULL) *p = 0;
    WritePrivateProfileStringA("coop", "level", v, g_ini);
    i = (int)SendDlgItemMessageA(g_wnd, ID_DIFF, CB_GETCURSEL, 0, 0);
    if (i < 0 || i > 4) i = 1;
    WritePrivateProfileStringA("coop", "difficulty", g_diff_key[i], g_ini);
    WritePrivateProfileStringA("coop", "npc_damage", NULL, g_ini);     /* old manual override */
    WritePrivateProfileStringA("coop", "npc_health", NULL, g_ini);
    WritePrivateProfileStringA("coop", "mode", SendDlgItemMessageA(g_wnd, ID_MODE, CB_GETCURSEL, 0, 0) == 1 ? "versus" : "coop", g_ini);
    WritePrivateProfileStringA("coop", "debug", dbg ? "1" : "0", g_ini);
    WritePrivateProfileStringA("coop", "trace", dbg ? "1" : "0", g_ini);
    WritePrivateProfileStringA("coop", "console", dbg ? "1" : "0", g_ini);
    WritePrivateProfileStringA("coop", "snapshot_secs", dbg ? "5" : "0", g_ini);
    GetDlgItemTextA(g_wnd, ID_NAME, v, sizeof(v));
    for (p = v; *p && q < esc + sizeof(esc) - 6; p++) {
        if (*p == '&') { strcpy(q, "&amp;"); q += 5; }
        else if (*p == '<') { strcpy(q, "&lt;"); q += 4; }
        else if (*p == '>') { strcpy(q, "&gt;"); q += 4; }
        else *q++ = *p;
    }
    *q = 0;
    if (!esc[0]) strcpy(esc, "Player");
    if (!xml_set("mMPPlayerName", esc) ||
        !xml_set("mWindowed", IsDlgButtonChecked(g_wnd, ID_WINDOWED) == BST_CHECKED ? "true" : "false")) {
        status("Could not update %s (run the game's FWPCConfig.exe once first).", g_cfg);
        return 0;
    }
    return 1;
}
static int start_game(const char *args)
{
    char cmd[1024];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    _snprintf(cmd, sizeof(cmd) - 1, "\"%s\" %s", g_exe, args);
    cmd[sizeof(cmd) - 1] = 0;
    if (!CreateProcessA(g_exe, cmd, NULL, NULL, FALSE, 0, NULL, g_dir, &si, &pi)) {
        status("Could not start %s (error %lu).", g_exe, GetLastError());
        return 0;
    }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 1;
}
static void room_arg(char *out, int cap)
{
    char room[96], *p;
    GetDlgItemTextA(g_wnd, ID_ROOM, room, sizeof(room));
    for (p = room; *p; p++) if (*p == '"') *p = '\'';
    if (!room[0]) strcpy(room, "Fire Warrior Co-op");
    _snprintf(out, cap - 1, "-host -room \"%s\" -port 6500", room);
    out[cap - 1] = 0;
}
static void on_start(int local_test)
{
    char args[256], ip[64];
    if (!save_settings()) return;
    if (local_test) {
        room_arg(args, sizeof(args));
        if (!start_game(args)) return;
        Sleep(4000);
        if (!start_game("-client 127.0.0.1 -port 3658")) return;
        status("Started a host and a client on this PC. Host: Launch from the Ready Room.");
        return;
    }
    if (IsDlgButtonChecked(g_wnd, ID_HOST) == BST_CHECKED) {
        room_arg(args, sizeof(args));
        if (start_game(args)) status("Host started. Pick the level in Game Setup, then Launch. Friends join your IP (UDP 3658, 6500, 6510).");
    } else {
        GetDlgItemTextA(g_wnd, ID_IP, ip, sizeof(ip));
        if (!ip[0] || strchr(ip, ' ') || strchr(ip, '"')) { status("Enter the host's IP address."); return; }
        _snprintf(args, sizeof(args) - 1, "-client %s -port 3658", ip);
        args[sizeof(args) - 1] = 0;
        if (start_game(args)) status("Joining %s ...", ip);
    }
}

static LRESULT CALLBACK wnd_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_CREATE: {
        int y = 12, i;
        HWND cb;
        g_wnd = w;
        add("BUTTON", "Host a game", BS_AUTORADIOBUTTON | WS_GROUP, 16, y, 130, 22, ID_HOST);
        add("BUTTON", "Join a game", BS_AUTORADIOBUTTON, 160, y, 130, 22, ID_JOIN);
        y += 34;
        add("STATIC", "Host IP (join):", 0, 16, y + 3, 120, 20, 0);
        add("EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, 140, y, 230, 24, ID_IP);
        y += 32;
        add("STATIC", "Server name:", 0, 16, y + 3, 120, 20, 0);
        add("EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, 140, y, 230, 24, ID_ROOM);
        y += 32;
        add("STATIC", "Player name:", 0, 16, y + 3, 120, 20, 0);
        add("EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, 140, y, 230, 24, ID_NAME);
        y += 32;
        add("STATIC", "Start level:", 0, 16, y + 3, 120, 20, 0);
        cb = add("COMBOBOX", "", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 140, y, 230, 400, ID_LEVEL);
        for (i = 0; i < 21; i++) SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)g_levels[i]);
        y += 32;
        add("STATIC", "Difficulty (host):", 0, 16, y + 3, 120, 20, 0);
        cb = add("COMBOBOX", "", CBS_DROPDOWNLIST | WS_TABSTOP, 140, y, 230, 200, ID_DIFF);
        for (i = 0; i < 5; i++) SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)g_diff[i]);
        y += 32;
        add("STATIC", "Mode:", 0, 16, y + 3, 120, 20, 0);
        cb = add("COMBOBOX", "", CBS_DROPDOWNLIST | WS_TABSTOP, 140, y, 230, 200, ID_MODE);
        SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)"Co-op campaign");
        SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)"Versus (stock multiplayer)");
        y += 34;
        add("BUTTON", "Windowed", BS_AUTOCHECKBOX | WS_TABSTOP, 16, y, 120, 22, ID_WINDOWED);
        add("BUTTON", "Debug logging", BS_AUTOCHECKBOX | WS_TABSTOP, 160, y, 160, 22, ID_DEBUG);
        y += 36;
        add("BUTTON", "Host game", BS_DEFPUSHBUTTON | WS_TABSTOP, 16, y, 170, 32, ID_START);
        add("BUTTON", "Test on this PC (2 copies)", WS_TABSTOP, 200, y, 170, 32, ID_LOCAL);
        y += 42;
        add("STATIC", "", SS_LEFT, 16, y, 354, 40, ID_STATUS);
        load_settings();
        if (GetFileAttributesA(g_exe) == INVALID_FILE_ATTRIBUTES) status("FireWarrior.exe not found: put the launcher in the game folder.");
        else if (GetFileAttributesA(g_cfg) == INVALID_FILE_ATTRIBUTES) status("fw.config.xml not found: run FWPCConfig.exe once.");
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_HOST: case ID_JOIN: update_enabled(); break;
        case ID_START: on_start(0); break;
        case ID_LOCAL: on_start(1); break;
        }
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(w, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    WNDCLASSA wc;
    MSG msg;
    NONCLIENTMETRICSA ncm;
    RECT r = { 0, 0, 386, 404 };
    char *p;
    (void)prev; (void)cmd;
    GetModuleFileNameA(NULL, g_dir, MAX_PATH);
    if ((p = strrchr(g_dir, '\\')) != NULL) *p = 0;
    sprintf(g_ini, "%s\\coop.ini", g_dir);
    sprintf(g_cfg, "%s\\fw.config.xml", g_dir);
    sprintf(g_exe, "%s\\FireWarrior.exe", g_dir);
    memset(&ncm, 0, sizeof(ncm)); ncm.cbSize = sizeof(ncm);
    SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g_font = CreateFontIndirectA(&ncm.lfMessageFont);
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = "FWCoopLauncher";
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassA(&wc);
    AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    CreateWindowA("FWCoopLauncher", "Fire Warrior Co-op", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE,
                  CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageA(g_wnd, &msg)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    }
    return 0;
}
