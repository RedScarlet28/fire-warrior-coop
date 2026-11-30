/* fw_proxy.c - Fire Warrior co-op proxy (installed as <game>\dinput8.dll).
 *
 * FireWarrior.exe imports DirectInput8Create from dinput8.dll by name, so a dinput8.dll in the
 * game folder is loaded first. This one forwards DirectInput8Create to the system copy and adds:
 *
 *   - a log: <game>\coop_logs\proxy_<pid>.log
 *   - coop.ini switches (created by install.ps1, all optional):
 *       [coop] level=L01_a   host: replace the MP map in the launch packet with this level
 *                            (empty = keep the map chosen in the menu)
 *              console=1     admin console window (type "help")
 *              hotkeys=1     Ctrl+F5 collect keys, Ctrl+F6 noclip, Ctrl+F7 unlock doors, Ctrl+F9 god, Ctrl+F10 infinite ammo, Ctrl+F11 one-shot kill,
 *                            Ctrl+F12 print status (only while this copy's window has focus)
 *   - the host level override: 0x4DE097 in the cLaunchNetworkPacket constructor (FUN_004de050)
 *     calls the MP settings getter (FUN_0041f430) and copies the 0x90-byte settings block into
 *     the packet. Every client copies that block into its own settings (FUN_004de0f0 ->
 *     FUN_0041f600), and the "networked" start command copies settings+0x58 (level name, 16
 *     chars) into the networked mission element. So rewriting settings+0x58 there makes the
 *     host and every client load the same level.
 *
 * The game has no Lua. Admin commands work on the game's own cheat flags (*0x7BE814, the bits
 * that -cheat_invunerable / -cheat_infiniteammo / -cheat_oneshotkill set in FUN_0042ca80).
 */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <intrin.h>
#include <math.h>
#include <ctype.h>
#pragma intrinsic(_ReturnAddress)

#define PROXY_VERSION "0.1"

/* --- addresses in the analysed GOG FireWarrior.exe (fixed base 0x400000) ------------------ */
#define VA_LAUNCH_GETTER_CALL 0x4DE097u   /* call 0041F430 inside FUN_004de050 */
#define VA_SETTINGS_GETTER    0x41F430u   /* returns the MP settings block (DAT_007be838) */
#define VA_SETTINGS_PTR       0x7BE838u
#define VA_CHEAT_FLAGS_PTR    0x7BE814u   /* -> dword of cheat bits */
#define VA_GAME_TYPE          0x7BE7F8u   /* 1/2 SP, 3 split-screen, 4 networked */
#define VA_BOOT_MODE          0x7BE8D0u   /* 10 -client, 11 -host */
#define VA_ELEMENT_PTR        0x7BE80Cu   /* active mission element {type, level[16], ...} */
#define SETTINGS_LEVEL_OFF    0x58

#define CHEAT_INFINITE_AMMO   0x2u        /* note: the ammo gates also test game type != 4 */
#define CHEAT_INVULNERABLE    0x4u
#define CHEAT_ONESHOTKILL     0x8u

static HMODULE g_real_dinput8;
static FILE *g_log;
static CRITICAL_SECTION g_log_cs;
static char g_game_dir[MAX_PATH];
static char g_ini[MAX_PATH];
static char g_level[17];                  /* coop level override, "" = off */
static int g_console = 1, g_hotkeys = 1;
static volatile LONG g_level_lock;

/* ------------------------------------------------------------------------------------------ */
/* log                                                                                        */
/* ------------------------------------------------------------------------------------------ */
static void plog(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    SYSTEMTIME st;
    GetLocalTime(&st);
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    EnterCriticalSection(&g_log_cs);
    if (g_log) {
        fprintf(g_log, "%02d:%02d:%02d.%03d %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
        fflush(g_log);
    }
    LeaveCriticalSection(&g_log_cs);
}

/* console output: to the log and, if open, to the admin console */
static HANDLE g_con_out = INVALID_HANDLE_VALUE;
static void say(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 3, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 3] = 0;
    plog("[admin] %s", buf);
    if (g_con_out != INVALID_HANDLE_VALUE) {
        DWORD n;
        strcat(buf, "\r\n");
        WriteConsoleA(g_con_out, buf, (DWORD)strlen(buf), &n, NULL);
    }
}

/* ------------------------------------------------------------------------------------------ */
/* safe memory helpers                                                                        */
/* ------------------------------------------------------------------------------------------ */
/* VirtualQuery check, so the trace code never raises an access violation of its own (cdb stops
 * on every first-chance AV, and a handled one would still end the session). */
static int mem_ok(DWORD va, DWORD n)
{
    MEMORY_BASIC_INFORMATION mbi;
    DWORD end = va + n;
    if (va < 0x10000 || end < va) return 0;
    while (va < end) {
        if (!VirtualQuery((void *)va, &mbi, sizeof(mbi))) return 0;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || mbi.Protect == 0) return 0;
        va = (DWORD)(DWORD_PTR)mbi.BaseAddress + (DWORD)mbi.RegionSize;
    }
    return 1;
}

static int read_u32(DWORD va, DWORD *out)
{
    if (!mem_ok(va, 4)) { *out = 0; return 0; }
    __try { *out = *(volatile DWORD *)va; return 1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static int patch_bytes(DWORD va, const BYTE *old, const BYTE *new_, SIZE_T n, const char *why)
{
    DWORD prot;
    int same = 0;
    __try { same = memcmp((void *)va, old, n) == 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        plog("patch 0x%08lX NOT installed (%s): address not readable (not FireWarrior.exe?)", va, why);
        return 0;
    }
    if (!same) {
        char have[64] = "", *p = have;
        SIZE_T i;
        for (i = 0; i < n && i < 16; i++) p += sprintf(p, "%02x", ((BYTE *)va)[i]);
        plog("patch 0x%08lX NOT installed (%s): unexpected bytes %s", va, why, have);
        return 0;
    }
    if (!VirtualProtect((void *)va, n, PAGE_EXECUTE_READWRITE, &prot)) {
        plog("patch 0x%08lX NOT installed (%s): VirtualProtect failed %lu", va, why, GetLastError());
        return 0;
    }
    memcpy((void *)va, new_, n);
    VirtualProtect((void *)va, n, prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), (void *)va, n);
    plog("patch 0x%08lX installed (%s)", va, why);
    return 1;
}

static void hexdump_log(const char *title, const BYTE *p, int n)
{
    char line[128];
    int i, j;
    plog("%s", title);
    for (i = 0; i < n; i += 16) {
        char *q = line + sprintf(line, "  +%03X ", i);
        for (j = i; j < i + 16 && j < n; j++) q += sprintf(q, "%02x ", p[j]);
        for (j = i; j < i + 16 && j < n; j++) *q++ = (p[j] >= 32 && p[j] < 127) ? (char)p[j] : '.';
        *q = 0;
        plog("%s", line);
    }
}

/* coop.ini [coop] mode=coop (campaign levels, menu, level flow) | versus (stock MP menu);
 * debug=0: release - no console, trace, snapshots or write watches */
static int g_coop_mode, g_debug = 1, g_player_flip = 1;
static volatile LONG g_frames;               /* keyboard GetDeviceState calls = frames */
static char g_fallback_weapon[64] = "Tau_Pulse_Rifle";   /* spawn weapon when the MP one is not in the level */
static void coop_launch_settings(BYTE *s);
static void coop_tick(int game_thread);
#include "coop_levels.inc"

/* ------------------------------------------------------------------------------------------ */
/* host level override (launch packet)                                                        */
/* ------------------------------------------------------------------------------------------ */
typedef BYTE *(__cdecl *settings_getter_t)(void);

static void get_level(char *out)
{
    while (InterlockedExchange(&g_level_lock, 1)) Sleep(0);
    memcpy(out, g_level, sizeof(g_level));
    InterlockedExchange(&g_level_lock, 0);
}

static void set_level(const char *lvl)
{
    while (InterlockedExchange(&g_level_lock, 1)) Sleep(0);
    memset(g_level, 0, sizeof(g_level));
    strncpy(g_level, lvl ? lvl : "", 16);
    InterlockedExchange(&g_level_lock, 0);
}

/* replaces "call 0041F430" at 0x4DE097; the caller copies 0x24 dwords from the returned block */
static BYTE *__cdecl launch_settings_hook(void)
{
    BYTE *s = ((settings_getter_t)VA_SETTINGS_GETTER)();
    char lvl[17], old[17];
    DWORD boot = 0, gt = 0;
    read_u32(VA_BOOT_MODE, &boot);
    read_u32(VA_GAME_TYPE, &gt);
    if (!s) { plog("launch packet: settings block is NULL"); return s; }
    memcpy(old, s + SETTINGS_LEVEL_OFF, 16);
    old[16] = 0;
    get_level(lvl);
    plog("launch packet built: map \"%s\", boot mode %lu, game type %lu", old, boot, gt);
    hexdump_log("settings block (0x90 bytes sent to clients):", s, 0x90);
    if (g_coop_mode) coop_launch_settings(s);
    else if (0 && lvl[0] && _stricmp(lvl, old) != 0) {        /* versus: the menu's map */
        memset(s + SETTINGS_LEVEL_OFF, 0, 16);
        strncpy((char *)s + SETTINGS_LEVEL_OFF, lvl, 16);
        plog("co-op level override: \"%s\" -> \"%s\"", old, lvl);
    }
    return s;
}

/* ------------------------------------------------------------------------------------------ */
/* co-op level files: Data\levels\<L>\<L>.des -> CoopMod\levels\<L>.des in network sessions   */
/* ------------------------------------------------------------------------------------------ */
typedef HANDLE (WINAPI *CreateFileA_t)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static CreateFileA_t g_real_CreateFileA;

static int network_session(void)
{
    DWORD boot = 0, gt = 0;
    read_u32(VA_BOOT_MODE, &boot);
    read_u32(VA_GAME_TYPE, &gt);
    return gt == 4 || boot == 10 || boot == 11;
}

static int coop_redirect(const char *path, char *out)
{
    const char *base, *p;
    char lvl[64], dir[96];
    size_t n = strlen(path);
    if (n < 5 || _stricmp(path + n - 4, ".des") != 0) return 0;
    base = path + n;
    while (base > path && base[-1] != '\\' && base[-1] != '/') base--;
    if ((size_t)(path + n - 4 - base) >= sizeof(lvl)) return 0;
    memcpy(lvl, base, path + n - 4 - base);
    lvl[path + n - 4 - base] = 0;
    /* must be ...levels\<lvl>\<lvl>.des */
    sprintf(dir, "levels\\%s\\", lvl);
    p = base - strlen(dir);
    if (p < path) return 0;
    {
        char tmp[96];
        size_t i, m = strlen(dir);
        for (i = 0; i < m; i++) tmp[i] = p[i] == '/' ? '\\' : p[i];
        tmp[m] = 0;
        if (_stricmp(tmp, dir) != 0) return 0;
    }
    sprintf(out, "%s\\CoopMod\\levels\\%s.des", g_game_dir, lvl);
    if (GetFileAttributesA(out) == INVALID_FILE_ATTRIBUTES) {
        char why[128] = "", src[MAX_PATH];
        if (camp_index(lvl) < 0) return 0;
        if (path[0] && path[1] != ':' && path[0] != '\\') sprintf(src, "%s\\%s", g_game_dir, path);
        else strcpy(src, path);
        make_dirs("levels");
        if (!des_generate(src, out, why)) {
            plog("co-op copy of %s NOT made (%s) - the level loads without co-op spawn points", lvl, why);
            return 0;
        }
        plog("co-op copy of %s made: %s", lvl, out);
    }
    {
        static char done[64];
        if (_stricmp(done, lvl)) {
            des_file f;
            char why[128] = "", w[64];
            strcpy(done, lvl);
            if (des_parse(&f, out, why)) {
                des_pick_weapon(&f, w, sizeof(w));
                if (w[0]) strcpy(g_fallback_weapon, w);
                plog("co-op %s: player spawn weapon %s", lvl, g_fallback_weapon);
            } else plog("co-op %s: cannot read the co-op copy (%s)", lvl, why);
            des_free(&f);
        }
    }
    return 1;
}

/* Animation sets are cached by bare name (FUN_0040f980, cache 0x7C2458), so the MP player skins'
 * DATAnimations\MPcharacters\T_trooper\T_trooper.BCA (52 MP anims) and the campaign
 * datanimations\characters\T_trooper\T_trooper.BCA collide: whichever loads first is used by
 * both, and campaign Tau got the MP set (anim 0xB1 missing, host crashes at 0x4112F4 / 0x411862).
 * mp_anim_key() renames MP sets to "<name>_mp"; this maps the resulting <name>_mp.bca file name
 * back to the real file. */
static int mp_bca_redirect(const char *path, char *out)
{
    size_t n = strlen(path);
    if (n < 8 || n >= MAX_PATH - 8 || _stricmp(path + n - 7, "_mp.bca") != 0) return 0;
    memcpy(out, path, n - 7);
    strcpy(out + n - 7, ".bca");
    return 1;
}

/* Gun arms: in game type 4 FUN_00499100 builds data\shapes\mpgunarms\MP_<skin>_<weapon> from the
 * player's MP skin (0x499302..0x499365). Campaign weapons (Tau_Pulse_Rifle, ...) have no MP arm
 * models, so the shape is NULL and the host crashed at 0x5D5652 starting the L01_a match.
 * While a co-op level is loaded, 0x49930C "jne 0x499367" becomes "jmp" (campaign gun arms);
 * any other level restores it. */
#define VA_GUNARM_TYPE4_JNE 0x49930Cu
static int g_coop_level;          /* a co-op .des is loaded (set with the gun-arm switch) */
static void set_campaign_gunarms(int on)
{
    g_coop_level = on;
    static int state = -1;
    BYTE want = on ? 0xEB : 0x75, cur = *(volatile BYTE *)VA_GUNARM_TYPE4_JNE;
    DWORD prot;
    if (state == on) return;
    if (cur != 0x75 && cur != 0xEB) { plog("gun-arm switch NOT changed: byte %02X at 0x%08lX", cur, VA_GUNARM_TYPE4_JNE); return; }
    VirtualProtect((void *)VA_GUNARM_TYPE4_JNE, 1, PAGE_EXECUTE_READWRITE, &prot);
    *(BYTE *)VA_GUNARM_TYPE4_JNE = want;
    VirtualProtect((void *)VA_GUNARM_TYPE4_JNE, 1, prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), (void *)VA_GUNARM_TYPE4_JNE, 1);
    state = on;
    plog("gun arms: %s", on ? "campaign models (co-op level)" : "stock MP models");
    {
        /* MP respawn (player controller FUN_0046bc40): after 2 s dead it waits for Fire or 30 s
         * (0x46BCE9 je). On a co-op level spawn right after the 2 s (je -> jmp), so the
         * "Press Fire" screen goes away by itself. */
        BYTE cur2 = *(volatile BYTE *)0x46BCE9, want2 = on ? 0xEB : 0x74;
        if ((cur2 == 0x74 || cur2 == 0xEB) && *(volatile BYTE *)0x46BCEA == 0x0D) {
            VirtualProtect((void *)0x46BCE9, 1, PAGE_EXECUTE_READWRITE, &prot);
            *(BYTE *)0x46BCE9 = want2;
            VirtualProtect((void *)0x46BCE9, 1, prot, &prot);
            FlushInstructionCache(GetCurrentProcess(), (void *)0x46BCE9, 1);
            plog("respawn: %s", on ? "automatic 2 s after death (co-op level)" : "stock (Fire or 30 s)");
        } else plog("respawn switch NOT changed: bytes %02X %02X at 0x0046BCE9", cur2, *(volatile BYTE *)0x46BCEA);
    }
    {
        /* FUN_004db2c0 (sound system update: music/ambience stream) returns at once for game
         * types 4 and 3 (0x4DB2C8 cmp eax,4). On a co-op level let it run in type 4. */
        BYTE *b = (BYTE *)0x4DB2C8, want3 = on ? 0x7F : 0x04;
        if (b[0] == 0x83 && b[1] == 0xF8 && (b[2] == 0x04 || b[2] == 0x7F)) {
            VirtualProtect(b, 3, PAGE_EXECUTE_READWRITE, &prot);
            b[2] = want3;
            VirtualProtect(b, 3, prot, &prot);
            FlushInstructionCache(GetCurrentProcess(), b, 3);
            plog("music/ambience stream: %s", on ? "on in network game (co-op level)" : "stock (off in network games)");
        } else plog("stream switch NOT changed: bytes %02X %02X %02X at 0x004DB2C8", b[0], b[1], b[2]);
    }
}

/* two copies on one PC load the same files at the same time; the game opens them without
 * sharing, so one copy got ERROR_SHARING_VIOLATION (32) and left an animation clip/set empty
 * (crashes 0x6010D9, 0x40F9C2). Every open goes through here: read-only opens share reading and
 * a busy file is retried. */
static HANDLE open_shared(LPCSTR name, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa,
                          DWORD disp, DWORD flags, HANDLE tmpl)
{
    HANDLE h;
    DWORD err, tries = 0;
    if (!(acc & GENERIC_WRITE)) share |= FILE_SHARE_READ;
    for (;;) {
        h = g_real_CreateFileA(name, acc, share, sa, disp, flags, tmpl);
        err = GetLastError();
        if (h != INVALID_HANDLE_VALUE || err != ERROR_SHARING_VIOLATION || ++tries > 80) break;
        Sleep(25);
    }
    if (tries) plog("open %s: busy, %s after %lu retries", name ? name : "?", h != INVALID_HANDLE_VALUE ? "opened" : "FAILED", tries);
    SetLastError(err);
    return h;
}

static HANDLE WINAPI hook_CreateFileA(LPCSTR name, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                      DWORD disp, DWORD flags, HANDLE tmpl)
{
    char alt[MAX_PATH];
    if (name && !(acc & GENERIC_WRITE) && strlen(name) < MAX_PATH - 64) {
        size_t n = strlen(name);
        if (mp_bca_redirect(name, alt)) {
            plog("open %s -> %s", name, alt);
            return open_shared(alt, acc, share, sa, disp, flags, tmpl);
        }
        if (gui_redirect(name, alt)) {
            plog("open %s -> co-op menus %s", name, alt);
            return open_shared(alt, acc, share, sa, disp, flags, tmpl);
        }
        if (n > 4 && _stricmp(name + n - 4, ".des") == 0) {
            int net = network_session();
            if (net && coop_redirect(name, alt)) {
                HANDLE h = open_shared(alt, acc, share, sa, disp, flags, tmpl);
                plog("open %s -> co-op copy %s (%s)", name, alt, h != INVALID_HANDLE_VALUE ? "ok" : "FAILED");
                if (h != INVALID_HANDLE_VALUE) { set_campaign_gunarms(1); return h; }
            } else {
                plog("open %s (network session %d)", name, net);
                if (strstr(name, "levels\\") || strstr(name, "levels/")) set_campaign_gunarms(0);
            }
        }
    }
    {
        /* trace: failed reads (missing data files) and audio file opens */
        static volatile LONG nfail, naudio, nopen;
        HANDLE h = open_shared(name, acc, share, sa, disp, flags, tmpl);
        DWORD err = GetLastError();
        if (name && !(acc & GENERIC_WRITE) && g_debug) {
            size_t n = strlen(name);
            int audio = n > 4 && (!_stricmp(name + n - 4, ".ogg") || !_stricmp(name + n - 4, ".wav"));
            if (h == INVALID_HANDLE_VALUE && InterlockedIncrement(&nfail) <= 300)
                plog("open FAILED (error %lu): %s", err, name);
            else if (audio && h != INVALID_HANDLE_VALUE && InterlockedIncrement(&naudio) <= 300)
                plog("open audio %s", name);
            else if (!audio && h != INVALID_HANDLE_VALUE && InterlockedIncrement(&nopen) <= 800)
                plog("open %s", name);
        }
        SetLastError(err);
        return h;
    }
}

/* The file layer sizes its buffer from a path query (rounded up to 0x80) before it opens the
 * file, so the size queries must see the co-op copy too: with only CreateFileA redirected the
 * appended records were read past the end of a buffer sized for the original (host crash in
 * FUN_004e3ae0 on an uninitialised 0xBABABABA name). */
typedef BOOL (WINAPI *GetFileAttributesExA_t)(LPCSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
typedef HANDLE (WINAPI *FindFirstFileA_t)(LPCSTR, LPWIN32_FIND_DATAA);
static GetFileAttributesExA_t g_real_GetFileAttributesExA;
static FindFirstFileA_t g_real_FindFirstFileA;

static const char *coop_path(const char *name, char *alt, const char *api)
{
    size_t n;
    if (name && mp_bca_redirect(name, alt)) return alt;
    if (name && gui_redirect(name, alt)) return alt;
    if (!name || (n = strlen(name)) < 5 || n >= MAX_PATH - 64 || _stricmp(name + n - 4, ".des") != 0)
        return name;
    if (network_session() && coop_redirect(name, alt)) {
        plog("%s %s -> co-op copy", api, name);
        return alt;
    }
    plog("%s %s (network session %d)", api, name, network_session());
    return name;
}

static BOOL WINAPI hook_GetFileAttributesExA(LPCSTR name, GET_FILEEX_INFO_LEVELS lvl, LPVOID info)
{
    char alt[MAX_PATH];
    return g_real_GetFileAttributesExA(coop_path(name, alt, "GetFileAttributesExA"), lvl, info);
}

static HANDLE WINAPI hook_FindFirstFileA(LPCSTR name, LPWIN32_FIND_DATAA fd)
{
    char alt[MAX_PATH];
    const char *p = coop_path(name, alt, "FindFirstFileA");
    HANDLE h = g_real_FindFirstFileA(p, fd);
    if (h != INVALID_HANDLE_VALUE && p == alt) {
        /* keep the name the game asked for */
        const char *b = strrchr(name, '\\');
        const char *c = strrchr(name, '/');
        if (c > b) b = c;
        strncpy(fd->cFileName, b ? b + 1 : name, MAX_PATH - 1);
    }
    return h;
}

/* GameSpy servers are gone: every *.gamespy.com lookup (master, natneg, peerchat, motd) only
 * costs DNS time and retries. Fail those lookups at once ([coop] gamespy_dns=0, the default). */
typedef void *(WINAPI *gethostbyname_t)(const char *);
typedef void (WINAPI *WSASetLastError_t)(int);
static gethostbyname_t g_real_gethostbyname;
static int g_gamespy_dns;

static void *WINAPI hook_gethostbyname(const char *name)
{
    if (name && !g_gamespy_dns) {
        size_t n = strlen(name);
        if (n >= 11 && _stricmp(name + n - 11, "gamespy.com") == 0) {
            static WSASetLastError_t set_err;
            static volatile LONG logged;
            if (!set_err) set_err = (WSASetLastError_t)GetProcAddress(GetModuleHandleA("ws2_32.dll"), "WSASetLastError");
            if (set_err) set_err(11001);           /* WSAHOST_NOT_FOUND */
            if (InterlockedIncrement(&logged) <= 20) plog("gethostbyname(%s) -> not found (GameSpy offline)", name);
            return NULL;
        }
    }
    /* the game resolves this PC's own name every frame; answer repeats from a copy (60 s) */
    {
        struct fw_hostent { char *h_name; char **h_aliases; short h_addrtype; short h_length; char **h_addr_list; };
        static struct fw_hostent cache;
        static char cname[256], caddr[8][16], *clist[9], *calias[1];
        static DWORD ctime;
        static volatile LONG lock;
        struct fw_hostent *r;
        int i;
        if (!name || strlen(name) >= sizeof(cname)) return g_real_gethostbyname(name);
        while (InterlockedExchange(&lock, 1)) Sleep(0);
        if (cname[0] && !_stricmp(cname, name) && GetTickCount() - ctime < 60000) {
            InterlockedExchange(&lock, 0);
            return &cache;
        }
        r = (struct fw_hostent *)g_real_gethostbyname(name);
        if (r && r->h_length > 0 && r->h_length <= 16) {
            if (_stricmp(cname, name)) plog("gethostbyname(%s) resolved; repeats are cached", name);
            strcpy(cname, name);
            cache.h_name = cname;
            calias[0] = NULL;
            cache.h_aliases = calias;
            cache.h_addrtype = r->h_addrtype;
            cache.h_length = r->h_length;
            for (i = 0; i < 8 && r->h_addr_list && r->h_addr_list[i]; i++) {
                memcpy(caddr[i], r->h_addr_list[i], r->h_length);
                clist[i] = caddr[i];
            }
            clist[i] = NULL;
            cache.h_addr_list = clist;
            ctime = GetTickCount();
            InterlockedExchange(&lock, 0);
            return &cache;
        }
        InterlockedExchange(&lock, 0);
        plog("gethostbyname(%s) failed", name);
        return r;
    }
}

/* replace the exe's import slot (the DEP thunks in .iexvkk jump through the same slot) */
static int hook_import(const char *dll, const char *func, void *hook, void **orig)
{
    BYTE *base = (BYTE *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY *dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dd->VirtualAddress);
    void *target = (void *)GetProcAddress(GetModuleHandleA(dll), func);
    for (; dd->VirtualAddress && imp->Name; imp++) {
        IMAGE_THUNK_DATA *iat;
        if (_stricmp((char *)base + imp->Name, dll) != 0) continue;
        for (iat = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk); iat->u1.Function; iat++) {
            if ((void *)iat->u1.Function == target) {
                DWORD prot;
                VirtualProtect(&iat->u1.Function, 4, PAGE_READWRITE, &prot);
                *orig = (void *)iat->u1.Function;
                iat->u1.Function = (DWORD)(DWORD_PTR)hook;
                VirtualProtect(&iat->u1.Function, 4, prot, &prot);
                plog("import %s!%s hooked (slot 0x%p)", dll, func, (void *)&iat->u1.Function);
                return 1;
            }
        }
    }
    plog("import %s!%s NOT installed (slot not found)", dll, func);
    return 0;
}

/* ------------------------------------------------------------------------------------------ */
/* null texture guard                                                                         */
/* FUN_005deb40 (thiscall, texture*, stage; ret 8) binds a texture and dereferences it at       */
/* 0x5DEB4B. The Ready Room (0x4EC6D3) asks for the map preview "<settings+0x58 map>" with      */
/* TDM->CTF swapped; a -client that joined by direct connect has no settings until the launch  */
/* packet, so the name is empty, the lookup returns NULL and the client crashed in the lobby.  */
/* Split-screen hit the same address with the missing ss_hud texture. NULL -> skip the bind.  */
/* ------------------------------------------------------------------------------------------ */
#define VA_BIND_TEXTURE      0x5DEB40u
#define VA_BIND_TEXTURE_BACK 0x5DEB45u
static volatile LONG g_null_tex;
static DWORD g_null_tex_caller;

static void __cdecl note_null_texture(DWORD caller)
{
    if (InterlockedIncrement(&g_null_tex) <= 5 || caller != g_null_tex_caller)
        plog("null texture bind skipped (caller 0x%08lX, count %ld)", caller - 5, g_null_tex);
    g_null_tex_caller = caller;
}

static __declspec(naked) void bind_texture_guard(void)
{
    __asm {
        cmp dword ptr [esp+4], 0
        je skip
        push ebx                         /* original 5 bytes at 0x5DEB40 */
        mov ebx, dword ptr [esp+0Ch]
        push VA_BIND_TEXTURE_BACK
        ret
    skip:
        pushad
        push dword ptr [esp+20h]         /* return address of the caller */
        call note_null_texture
        add esp, 4
        popad
        ret 8
    }
}

/* ------------------------------------------------------------------------------------------ */
/* GameSpy "resync" on a direct-connect client                                                */
/* cPCNetGameGameSpyInterface (vtable 0x6873FC): slot 22 0x4FFA60 = host setup, slot 23        */
/* 0x4FFB80 = start server browsing, slot 33 0x500B30 = refresh server list. 22/23 recreate the  */
/* GT2 socket (FUN_004feb00) and 33 resets all connections first. A -client in the lobby calls */
/* one of them ~20 s after joining (fwarriorpc.ms3/master lookups): its socket is rebuilt, the */
/* host receives a GT2 close (trace: gt2 closed callback 0x4FF540 from the received-close path */
/* 0x5155A0) and the player is "kicked". In boot mode 10 these calls are skipped.             */
/* [coop] block_resync=1 (default), 0 = stock behaviour.                                      */
/* ------------------------------------------------------------------------------------------ */
#define VA_NETGAME_VTBL 0x6873FCu
static int g_block_resync = 1;
static int g_patches = 1;
static int g_background = 1;   /* keep running when the window is not focused */      /* 0 = log only: no behaviour changes (A/B test) */

static void __cdecl note_resync(DWORD slot, DWORD caller, DWORD blocked)
{
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 50)
        plog("netgame vtable slot %lu called from 0x%08lX: %s", slot, caller,
             blocked ? "SKIPPED (direct-connect client, would drop the connection)" : "passed through");
}

#define RESYNC_GUARD(name, slot, orig, retn)                                             \
static __declspec(naked) void name(void)                                                 \
{                                                                                        \
    __asm { cmp g_block_resync, 0 }                                                      \
    __asm { je pass }                                                                    \
    __asm { cmp dword ptr ds:[VA_BOOT_MODE], 10 }                                        \
    __asm { jne pass }                                                                   \
    __asm { pushad }                                                                     \
    __asm { push 1 }                                                                     \
    __asm { push dword ptr [esp+24h] }                                                   \
    __asm { push slot }                                                                  \
    __asm { call note_resync }                                                           \
    __asm { add esp, 0Ch }                                                               \
    __asm { popad }                                                                      \
    __asm { xor eax, eax }                                                               \
    __asm { ret retn }                                                                   \
pass:                                                                                    \
    __asm { pushad }                                                                     \
    __asm { push 0 }                                                                     \
    __asm { push dword ptr [esp+24h] }                                                   \
    __asm { push slot }                                                                  \
    __asm { call note_resync }                                                           \
    __asm { add esp, 0Ch }                                                               \
    __asm { popad }                                                                      \
    __asm { push orig }                                                                  \
    __asm { ret }                                                                        \
}
RESYNC_GUARD(guard_slot22, 22, 0x4FFA60, 0Ch)
RESYNC_GUARD(guard_slot23, 23, 0x4FFB80, 0)
RESYNC_GUARD(guard_slot33, 33, 0x500B30, 0)

static void patch_vtable_slot(DWORD slot, DWORD expect, void *fn)
{
    DWORD va = VA_NETGAME_VTBL + slot * 4, cur = 0, prot;
    if (!read_u32(va, &cur) || cur != expect) {
        plog("vtable slot %lu NOT patched: holds 0x%08lX, expected 0x%08lX", slot, cur, expect);
        return;
    }
    VirtualProtect((void *)va, 4, PAGE_READWRITE, &prot);
    *(DWORD *)va = (DWORD)(DWORD_PTR)fn;
    VirtualProtect((void *)va, 4, prot, &prot);
    plog("netgame vtable slot %lu (0x%08lX) guarded", slot, expect);
}

/* ------------------------------------------------------------------------------------------ */
/* GameSpy error callback = "connection failed"                                               */
/* FUN_004fea00 (cdecl, plain ret) is the qr2 error callback registered next to the qr2 key   */
/* callbacks 0x4FE590/0x4FE850 (FUN_0051cf60 in FUN_004feb00). Whatever the error it runs the  */
/* game's failure path (FUN_004fcdc0, FUN_004fbff0, event 0x14 via FUN_00502990). The master  */
/* servers are gone, so qr2 reports an error ~20-40 s after start and the game drops its own  */
/* connection (the "GameSpy resync" kick). In host/client sessions the callback returns.      */
/* ------------------------------------------------------------------------------------------ */
#define VA_QR2_ERROR_CB 0x4FEA00u
static void __cdecl note_gamespy_error(DWORD code, DWORD caller)
{
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 20)
        plog("GameSpy error callback (code %lu, from 0x%08lX) ignored: GameSpy is offline", code, caller);
}
static __declspec(naked) void qr2_error_guard(void)
{
    __asm {
        cmp g_block_resync, 0
        je pass
        cmp dword ptr ds:[VA_BOOT_MODE], 10
        je skip
        cmp dword ptr ds:[VA_BOOT_MODE], 11
        jne pass
    skip:
        pushad
        push dword ptr [esp+20h]         /* return address */
        push dword ptr [esp+2Ch]         /* 2nd argument: error code */
        call note_gamespy_error
        add esp, 8
        popad
        ret
    pass:
        sub esp, 18h                     /* original 5 bytes at 0x4FEA00 */
        mov eax, dword ptr ds:[69E188h]
        push 4FEA08h
        ret
    }
}

/* cAISentryGun vtable slot 1 (0x46FFD0) does "or [[actor]+174h]+12Ch, 4"; in a network game the
 * actor has no object at +174h (host crash at 0x470051 entering L01_a). Skip when it is NULL. */
#define VA_SENTRY_SITE 0x47004Bu
static __declspec(naked) void sentry_guard(void)
{
    __asm {
        mov eax, dword ptr [ecx+174h]
        test eax, eax
        jz none
        or dword ptr [eax+12Ch], 4
        push 470058h
        ret
    none:
        push 470058h
        ret
    }
}

/* ------------------------------------------------------------------------------------------ */
/* network trace: who drops players / closes GT2 connections (timestamps in the proxy log).   */
/* Netgame object 0x6A1A48: +0x269C present mask, +0x26B0 my mask, +0x26B4 host mask, player */
/* slots 0x84 bytes at +0x16A0 (slot+0x54 mask, slot+0x60 GT2 connection).                   */
/* ------------------------------------------------------------------------------------------ */
static DWORD rd(DWORD va) { DWORD v = 0; read_u32(va, &v); return v; }

static void __cdecl note_drop(DWORD mask, DWORD ng, DWORD caller)
{
    plog("net: drop player mask 0x%lX (me 0x%lX, host 0x%lX, present 0x%lX) from 0x%08lX",
         mask, rd(ng + 0x26B0), rd(ng + 0x26B4), rd(ng + 0x269C), caller);
}
static void __cdecl note_close_player(DWORD ng, DWORD slot, DWORD caller)
{
    plog("net: close connection to player mask 0x%lX (me 0x%lX, host 0x%lX) from 0x%08lX",
         rd(slot + 0x54), rd(ng + 0x26B0), rd(ng + 0x26B4), caller);
}
static void __cdecl note_close_all(DWORD caller)
{
    plog("net: close ALL connections from 0x%08lX", caller);
}
static void __cdecl note_conn_failed(DWORD caller)
{
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 40)
        plog("net: connection-failed event from 0x%08lX", caller);
}
static void __cdecl note_migrate(DWORD ng, DWORD caller)
{
    plog("net: host left, picking new host (me 0x%lX, present 0x%lX) from 0x%08lX",
         rd(ng + 0x26B0), rd(ng + 0x269C), caller);
}
static volatile LONG g_msg_count[25];
static void ensure_netlist(void);
static void check_screen_fx(void);
static DWORD g_first_spawn;
static void dump_npcs(const char *when);
static void __cdecl note_msg(DWORD type, DWORD pkt)
{
    volatile LONG *count = g_msg_count;
    ensure_netlist();
    check_screen_fx();
    LONG c = InterlockedIncrement(&count[type < 24 ? type : 24]);
    DWORD w0 = rd(pkt), w3 = rd(pkt + 0xC);
    int important = type >= 6 && type <= 20;
    if (c <= 3 || (important && c <= 40) || c % 1000 == 0) {
        if (type == 10 || type == 13)
            plog("net: msg type %lu #%ld from 0x%lX, about player 0x%lX", type, c, w3 >> 16, rd(pkt + 0x64));
        else
            plog("net: msg type %lu #%ld from 0x%lX (hdr %08lX)", type, c, w3 >> 16, w0);
    }
}
static volatile LONG g_null_hud;
static void __cdecl note_null_hud(void)
{
    if (InterlockedIncrement(&g_null_hud) <= 3)
        plog("local player view object (+0x51C) is NULL - skipped (no local player in this level)");
}

static __declspec(naked) void drop_trace(void)          /* 0x4FFE40: ecx mask, esi netgame */
{
    __asm {
        pushad
        push dword ptr [esp+20h]
        push esi
        push ecx
        call note_drop
        add esp, 0Ch
        popad
        test dword ptr [esi+269Ch], ecx
        push 4FFE46h
        ret
    }
}
static __declspec(naked) void close_player_trace(void)  /* 0x4FF0B0: [esp+4] slot, ebx netgame */
{
    __asm {
        pushad
        push dword ptr [esp+20h]
        push dword ptr [esp+28h]
        push ebx
        call note_close_player
        add esp, 0Ch
        popad
        push ebp
        mov ebp, dword ptr [esp+8]
        push 4FF0B5h
        ret
    }
}
static __declspec(naked) void close_all_trace(void)     /* 0x4FFD70 */
{
    __asm {
        pushad
        push dword ptr [esp+20h]
        call note_close_all
        add esp, 4
        popad
        sub esp, 8
        push ebx
        push ebp
        push 4FFD75h
        ret
    }
}
static __declspec(naked) void conn_failed_trace(void)   /* 0x4FE470 */
{
    __asm {
        pushad
        push dword ptr [esp+20h]
        call note_conn_failed
        add esp, 4
        popad
        sub esp, 18h
        mov eax, dword ptr ds:[69E188h]
        push 4FE478h
        ret
    }
}
static __declspec(naked) void migrate_trace(void)       /* 0x4FFCF0: edx netgame */
{
    __asm {
        pushad
        push dword ptr [esp+20h]
        push edx
        call note_migrate
        add esp, 8
        popad
        mov ecx, dword ptr [edx+269Ch]
        push 4FFCF6h
        ret
    }
}
static __declspec(naked) void msg_trace(void)           /* 0x502A89: edi type, esi packet */
{
    __asm {
        pushad
        push esi
        push edi
        call note_msg
        add esp, 8
        popad
        cmp edi, 18h
        jae big
        push 502A8Eh
        ret
    big:
        push 502AD7h
        ret
    }
}
static __declspec(naked) void hud_guard(void)           /* 0x44C670: ecx game object */
{
    __asm {
        push esi
        mov esi, dword ptr [ecx+51Ch]
        test esi, esi
        jz none
        push 44C677h                     /* call 00408EB0; pop esi; ret */
        ret
    none:
        pushad
        call note_null_hud
        popad
        pop esi
        ret
    }
}


/* FUN_00450420 (network local-player setup) builds the local player's view object at
 * game+0x520 and then clears the pointer (0x4506CA): MP code never uses it, but campaign code
 * does (host crash at 0x419CE0 via FUN_00401e30, level-start message). Keep the pointer:
 * clear it at entry instead, so it is NULL only when no actor matched the local net slot. */
/* Network object list (mission list 13: count +0x8C, array +0xC4). Packets name objects by their
 * index in it, and every object caches that index (vtable slot 15 getter "mov ax,[ecx+off]; ret":
 * cActor +0x124, cButton +0x182, cMPSpawnPoint +0xA4). MP code assumes players are entries 0..7
 * (spawn request/notify packets use [list + slot*4], actor packets "& 0xF"). In MP maps the
 * players are registered first; in a campaign level the buttons are (L01_a: 69), so "player 0"
 * was a button without controller (host crash 0x4DD6EA/0x4DD865 ~30 s in, the auto-respawn).
 * Move the player actors (first 8 of the type-7 list) to the front and rewrite the cached
 * indices. Host and client do the same, so their numbering stays identical. */
static int class_of(DWORD obj, char *out, int cap);
static int printable_str(DWORD p, char *out, int cap);
static DWORD netidx_offset(DWORD obj)
{
    DWORD vt = rd(obj), fn = rd(vt + 15 * 4);
    BYTE b[8];
    if (!fn || !mem_ok(fn, 8)) return 0;
    memcpy(b, (void *)(DWORD_PTR)fn, 8);
    if (b[0] == 0x66 && b[1] == 0x8B && b[2] == 0x81 && b[5] == 0 && b[6] == 0 && b[7] == 0xC3)
        return b[3] | (b[4] << 8);
    return 0;
}

static void log_netlist(const char *when, DWORD arr, DWORD n)
{
    DWORD i;
    char d[64], line[900], *q = line;
    q += sprintf(q, "network list %s (%lu):", when, n);
    for (i = 0; i < n && i < 24; i++) {
        DWORD o = ((DWORD *)(DWORD_PTR)arr)[i], off = netidx_offset(o);
        if (!class_of(o, d, sizeof(d))) strcpy(d, "?");
        if (!strncmp(d, "cMPSpawn", 8)) strcpy(d, "spawn");
        q += sprintf(q, " %s#%lu", d, off ? (rd(o + off) & 0xFFFF) : 0xFFFF);
    }
    plog("%s", line);
}

static int __cdecl reorder_netlist(DWORD mis)
{
    DWORD n = rd(mis + 0x8C), arr = rd(mis + 0xC4), l3n = rd(mis + 0x64), l3 = rd(mis + 0x9C);
    DWORD *obj, *id, i, j, k = 0, moved = 0, renum = 0;
    char d[64];
    if (!n || n > 4096 || !arr || !mem_ok(arr, n * 4) || !l3 || !l3n || !mem_ok(l3, (l3n < 8 ? l3n : 8) * 4)) return 0;
    obj = (DWORD *)malloc(n * 4);
    id = (DWORD *)malloc(n * 4);
    if (!obj || !id) { free(obj); free(id); return 0; }
    for (i = 0; i < n; i++) {
        DWORD o = ((DWORD *)(DWORD_PTR)arr)[i], off = netidx_offset(o);
        if (!off || !mem_ok(o + off, 2)) {
            plog("network list: entry %lu (%s) has no index getter - not reordered", i, class_of(o, d, sizeof(d)) ? d : "?");
            free(obj); free(id); return 0;
        }
        obj[i] = o;
        id[i] = *(WORD *)(DWORD_PTR)(o + off);
    }
    /* players (first 8 of the type-7 list) get keys 0..7, everything else 0x10000 + cached id;
     * stable insertion sort keeps equal keys in list order */
    for (i = 0; i < n; i++) {
        for (j = 0; j < l3n && j < 8; j++)
            if (((DWORD *)(DWORD_PTR)l3)[j] == obj[i]) break;
        if (j < l3n && j < 8) { id[i] = j; k++; } else id[i] += 0x10000;
    }
    for (i = 1; i < n; i++) {
        DWORD o = obj[i], key = id[i];
        for (j = i; j > 0 && id[j - 1] > key; j--) { obj[j] = obj[j - 1]; id[j] = id[j - 1]; }
        obj[j] = o; id[j] = key;
    }
    for (i = 0; i < n; i++) {
        DWORD o = obj[i], off = netidx_offset(o);
        if (((DWORD *)(DWORD_PTR)arr)[i] != o) moved++;
        if (*(WORD *)(DWORD_PTR)(o + off) != (WORD)i) renum++;
    }
    if (!moved && !renum) { free(obj); free(id); return k > 0; }
    log_netlist("before", arr, n);
    for (i = 0; i < n; i++) {
        DWORD o = obj[i];
        ((DWORD *)(DWORD_PTR)arr)[i] = o;
        *(WORD *)(DWORD_PTR)(o + netidx_offset(o)) = (WORD)i;
    }
    log_netlist("after", arr, n);
    plog("network list fixed: %lu player actors first, %lu objects moved, %lu renumbered (index = position)", k, moved, renum);
    free(obj); free(id);
    return k > 0;
}

/* run the sort whenever the list may have changed (game thread only: called from the spawn
 * handlers, the net message dispatch and the script runner) */
static void ensure_netlist(void)
{
    /* remembered only once the sort found the players: before they are in the type-7 list the
     * sort cannot work and must be retried (client crash at 0x4DF44B: the list was never sorted
     * because the first try came too early) */
    static DWORD last_mis, last_n, last_l3, last_try;
    DWORD mis = rd(0x7BE7E0), n = rd(mis + 0x8C), l3n = rd(mis + 0x64), now;
    if (!mis || rd(VA_GAME_TYPE) != 4) return;
    if (mis == last_mis && n == last_n && l3n == last_l3) {
        DWORD arr = rd(mis + 0xC4), l3 = rd(mis + 0x9C);
        if (!arr || !l3 || rd(arr) == rd(l3)) return;               /* still sorted */
        plog("network list: entry 0 is no longer player 0 - sorting again");
    }
    now = GetTickCount();
    if (now - last_try < 100 && mis == last_mis) return;
    last_try = now;
    if (reorder_netlist(mis)) { last_mis = mis; last_n = n; last_l3 = l3n; }
}

/* MP spawn: FUN_004dd6c0 (cActorSpawnRequestNetworkPacket, host) and FUN_004dd840
 * (cActorSpawnNotifyNetworkPacket) take player = list13[pkt+0x15] (controller +0x16C) and
 * spawn point = list13[pkt+0x16] (+0xA0 position). Log every spawn and skip it instead of
 * crashing when an entry is not what MP expects. */
static DWORD __cdecl check_spawn(DWORD kind, DWORD pkt)
{
    static volatile LONG n_log;
    DWORD mis, arr, n, slot, sp, actor, ctrl, spo;
    int ok;
    char a[64], c[64], p[64];
    ensure_netlist();
    if (!g_first_spawn) g_first_spawn = GetTickCount();
    mis = rd(0x7BE7E0); arr = rd(mis + 0xC4); n = rd(mis + 0x8C);
    slot = rd(pkt + 0x14) >> 8 & 0xFF;
    sp = rd(pkt + 0x16) & 0xFFFF;
    actor = slot < n ? rd(arr + slot * 4) : 0;
    ctrl = rd(actor + 0x16C);
    spo = sp < n ? rd(arr + sp * 4) : 0;
    ok = actor && ctrl && (kind == 0 || (spo && rd(spo + 0xA0)));
    if (InterlockedIncrement(&n_log) <= 60 || !ok)
        plog("spawn %s: player slot %lu -> %s (controller %s)%s%lu -> %s%s",
             kind ? "notify" : "request", slot, class_of(actor, a, sizeof(a)) ? a : "none",
             class_of(ctrl, c, sizeof(c)) ? c : "none", kind ? ", spawn point " : "", kind ? sp : 0,
             kind ? (class_of(spo, p, sizeof(p)) ? p : "none") : "", ok ? "" : " - SKIPPED");
    return ok;
}
static __declspec(naked) void spawn_req_guard(void)     /* 0x4DD6C0, ecx packet */
{
    __asm {
        pushad
        push ecx
        push 0
        call check_spawn
        add esp, 8
        mov dword ptr [esp+1Ch], eax
        popad
        test eax, eax
        jz skip
        sub esp, 2Ch
        mov eax, dword ptr ds:[69E188h]
        push 4DD6C8h
        ret
    skip:
        ret
    }
}
static __declspec(naked) void spawn_notify_guard(void)  /* 0x4DD840, ecx packet */
{
    __asm {
        pushad
        push ecx
        push 1
        call check_spawn
        add esp, 8
        mov dword ptr [esp+1Ch], eax
        popad
        test eax, eax
        jz skip
        mov eax, dword ptr ds:[7BE7E0h]
        push 4DD845h
        ret
    skip:
        ret
    }
}

/* MP spawn loadout FUN_004586f0 looks up the weapon instance record (type 0x96) by the MP name
 * ("Autogun Instance", "Las Gun Instance", ...) with FUN_00405720 (ecx name, edi type, edx 1,
 * push [0x7BE7E4]; callee pops). A campaign level has only its own instances, the lookup gave
 * NULL and the spawn crashed at 0x4587DD. Fall back to the campaign Pulse Rifle. */
static void __cdecl note_weapon_fallback(DWORD name, DWORD got)
{
    static volatile LONG n;
    char nm[64];
    if (InterlockedIncrement(&n) <= 20)
        plog("spawn weapon \"%s\" not in this level -> %s %s", printable_str(name, nm, sizeof(nm)) ? nm : "?",
             g_fallback_weapon, got ? "(ok)" : "(ALSO MISSING)");
}
static __declspec(naked) void weapon_fallback(void)     /* 0x4587AF: eax record, esi name */
{
    __asm {
        test eax, eax
        jnz done
        push esi
        push edi
        push ecx
        push edx
        mov ecx, offset g_fallback_weapon
        mov edi, 96h
        mov edx, 1
        push dword ptr ds:[7BE7E4h]
        mov eax, 405720h
        call eax
        pop edx
        pop ecx
        pop edi
        pop esi
        pushad
        push eax
        push esi
        call note_weapon_fallback
        add esp, 8
        popad
        test eax, eax
        jnz done
        mov edi, 67C088h
        push 4587B8h
        ret
    done:
        push 4587DDh
        ret
    }
}

static __declspec(naked) void netview_entry(void)       /* 0x450420, ecx game object */
{
    __asm {
        pushad
        push ecx
        call reorder_netlist
        add esp, 4
        popad
        mov dword ptr [ecx+520h], 0
        push ebp
        mov ebp, esp
        and esp, 0FFFFFFF8h
        push 450426h
        ret
    }
}
/* FUN_00401e30 at 0x401F1F: skip the level-start HUD message when there is no view object */
static __declspec(naked) void startmsg_guard(void)
{
    __asm {
        mov edi, dword ptr [edi+520h]
        test edi, edi
        jz none
        mov ecx, dword ptr ds:[7C202Ch]
        push 401F2Bh
        ret
    none:
        pushad
        call note_null_hud
        popad
        push 401F70h
        ret
    }
}


/* FUN_004112b0 (start animation ebx on anim set [esp+4]): the anim slot can be NULL in a network
 * game (anim not loaded; host crash at 0x4112F4 when a L01_a script played anim 0xB1). Skip the
 * animation instead of dereferencing NULL. */
static void __cdecl note_missing_anim(DWORD anim, DWORD set)
{
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 20)
        plog("animation %lu not loaded on anim set 0x%08lX - skipped", anim, set);
}
static __declspec(naked) void anim_guard(void)          /* 0x4112E4 */
{
    __asm {
        test ebp, ebp
        jz none
        test cl, 10h
        fld dword ptr [esp+18h]
        push 4112EBh
        ret
    none:
        pushad
        push edi
        push ebx
        call note_missing_anim
        add esp, 8
        popad
        pop edi
        pop esi
        pop ebp
        pop ecx
        ret 8
    }
}


static char *g_mp_keys[32];
static const char *__cdecl mp_anim_key(const char *key, const char *dir)
{
    char tmp[128];
    int i;
    size_t n;
    if (!key || !dir) return key;
    for (i = 0; dir[i]; i++) {
        if (_strnicmp(dir + i, "mpcharacters", 12) == 0) break;
    }
    if (!dir[i]) return key;
    n = strlen(key);
    if (n >= 3 && _stricmp(key + n - 3, "_mp") == 0) return key;
    if (n + 4 > sizeof(tmp)) return key;
    sprintf(tmp, "%s_mp", key);
    for (i = 0; i < 32 && g_mp_keys[i]; i++)
        if (_stricmp(g_mp_keys[i], tmp) == 0) return g_mp_keys[i];
    if (i == 32) return key;
    g_mp_keys[i] = _strdup(tmp);
    plog("MP animation set \"%s\" (%s) cached as \"%s\"", key, dir, g_mp_keys[i]);
    return g_mp_keys[i];
}
static __declspec(naked) void anim_key_hook(void)       /* 0x40F980: eax key, [esp+4] dir */
{
    __asm {
        pushad
        push dword ptr [esp+24h]
        push eax
        call mp_anim_key
        add esp, 8
        mov dword ptr [esp+1Ch], eax     /* returned key -> eax after popad */
        popad
        push ecx
        push ebx
        push ebp
        push esi
        mov esi, eax
        push 40F986h
        ret
    }
}


/* FUN_00458130 (character skin setup): in game types 3/4 every character gets the MP skin of
 * player slot +0x120 (FUN_0045f250) - on MP maps all characters are players. On a co-op level
 * the campaign Tau went through it too and got the MP T_trooper skin with 52 animations (anim
 * 0xB1 missing, host crashes at 0x4112F4/0x411862). On co-op levels only characters with base
 * "PlayerActorBase" take the MP path; the rest use the single-player path. */
static DWORD __cdecl coop_skin_mode(DWORD actor)
{
    static volatile LONG n;
    DWORD gt = rd(VA_GAME_TYPE), rec, base;
    if ((gt != 3 && gt != 4) || !g_coop_level) return gt;
    rec = rd(actor + 0x134);
    base = rec ? rd(rec + 0x6C) : 0;
    if (base && !IsBadStringPtrA((const char *)base, 64) && _stricmp((const char *)base, "PlayerActorBase") == 0)
        return gt;
    if (InterlockedIncrement(&n) <= 5)
        plog("campaign character (base %s) uses its single-player skin", base && !IsBadStringPtrA((const char *)base, 64) ? (const char *)base : "?");
    return 1;
}
static __declspec(naked) void skin_mode_hook(void)      /* 0x458181: esi character */
{
    __asm {
        pushad
        push esi
        call coop_skin_mode
        add esp, 4
        mov dword ptr [esp+1Ch], eax
        popad
        cmp eax, 4
        push 458189h
        ret
    }
}


/* Character setup FUN_004590xx (0x4591EA): in game types 3/4 every character takes the MP
 * branch - +0x126 = 1 and FUN_0045F610 - and skips FUN_00458860 (creates the weapons from the
 * record's weapon names) and +0x200 = 1. On MP maps every character is a player that gets both
 * when it spawns; campaign NPCs never spawn that way, so in co-op they had no weapons (AI
 * crashes at 0x477BF5 / 0x4603C4) and stayed invisible (+0x200 = 0). Campaign characters (base
 * not PlayerActorBase, see coop_skin_mode) take the single-player branch. */
static __declspec(naked) void char_setup_hook(void)    /* 0x4591EA: esi character */
{
    __asm {
        add esp, 8
        pushad
        push esi
        call coop_skin_mode
        add esp, 4
        mov dword ptr [esp+1Ch], eax
        popad
        push 4591F2h
        ret
    }
}

/* Laser weapon visuals FUN_004B5CA0 take two render primitives from FUN_005D8E50, which returns
 * NULL once the renderer's fixed table of 300 is full; the next call then crashed at 0x5D85C4
 * (host and client, loading L01_a after campaign NPCs got their weapons). Reuse the last
 * primitive that was created instead of NULL (beams may share a drawing; no crash). */
/* The renderer keeps primitives in a fixed table of 300 list nodes (12 bytes: prev, next,
 * primitive) inside its manager, count at +0xE1C. With armed campaign NPCs in a network game
 * it runs out (laser beams, grenade contrails...) and FUN_005D8E50 returns NULL, which several
 * callers use unchecked (0x4B5D8A, 0x49E494 -> crash at 0x5D85C4). Removal (0x5D8E00) unlinks
 * by pointer, so nodes need not live in the table: past 300, FUN_005D8D20 takes a node from
 * this pool (a node is free again once removal clears its primitive). */
/* FUN_0049F0F0 (per-player effect slots, ebx = actor+0x18C) is called in network games for
 * every type-7 actor (0x44E62F, 0x44E66F, 0x45AF97). Campaign characters set up the
 * single-player way have no such object -> crash at 0x49F100 on match start. Skip NULL. */
static __declspec(naked) void fx_slots_guard(void)     /* 0x49F0F0 */
{
    __asm {
        test ebx, ebx
        jz none
        push esi
        push edi
        lea esi, [ebx+80h]
        push 49F0F8h
        ret
    none:
        ret
    }
}
/* FUN_005E9C10 copies one vertex into a locked vertex-buffer stream (stream entry = [ecx+4] +
 * index*0x20: +4 stride, +0x14 locked pointer, +0x18 lock start, +0x1C lock count). When the
 * Lock failed the pointer is NULL and the copy wrote to address 0 (crash at 0x5E9C3C when the
 * dropship door opens and the scripted explosions start). Skip the write in that case. */
static void __cdecl note_vb_null(DWORD st, DWORD idx)
{
    static volatile LONG n;
    LONG c = InterlockedIncrement(&n);
    if (c <= 5 || c % 1000 == 0)
        plog("vertex buffer not locked: write skipped (#%ld) stride %lu lock start %lu count %lu, vertex %lu",
             c, rd(st + 4), rd(st + 0x18), rd(st + 0x1C), idx);
}
static __declspec(naked) void vb_write_guard(void)     /* 0x5E9C10 */
{
    __asm {
        mov eax, [esp+4]
        shl eax, 5
        add eax, [ecx+4]
        cmp dword ptr [eax+14h], 0
        je skip
        mov ecx, [ecx+4]
        mov eax, [esp+4]
        push 5E9C17h
        ret
    skip:
        pushad
        push dword ptr [esp+28h]        /* vertex index (arg 2) */
        push eax
        call note_vb_null
        add esp, 8
        popad
        ret 0Ch
    }
}
/* cFireWeaponNetworkPacket apply FUN_004E0A10: shooter = list13[pkt+0x15 & 0x7F] with no
 * check; a slot that is out of range / unfilled read 0xBABABABA -> crash at 0x4E0A3A on the host
 * once the first fights start after the dropship door. Skip such packets. */
static DWORD __cdecl fire_pkt_actor(DWORD idx)
{
    static volatile LONG n;
    DWORD mis = rd(0x7BE7E0), cnt = rd(mis + 0x8C), l = rd(mis + 0xC4), a = 0;
    if (idx < cnt && l) a = rd(l + idx * 4);
    if (a && mem_ok(a, 0x200) && rd(a + 0x16C) && mem_ok(rd(a + 0x16C), 4)) return a;
    if (InterlockedIncrement(&n) <= 10 )
        plog("fire packet for network slot %lu skipped (list has %lu, entry %08lX)", idx, cnt, a);
    return 0;
}
static __declspec(naked) void fire_pkt_guard(void)     /* 0x4E0A35: eax slot, ecx mission */
{
    __asm {
        pushad
        push eax
        call fire_pkt_actor
        add esp, 4
        mov [esp+10h], eax          /* ebx in the pushad frame */
        popad
        test ebx, ebx
        jz skip
        mov eax, [ecx]
        mov esi, [ebx+16Ch]
        push 4E0A40h
        ret
    skip:
        pop esi
        pop ebp
        pop ebx
        add esp, 6Ch
        ret
    }
}
/* Particle/laser quad buffers come from two pools made at level load (0x44C83D / 0x44C886:
 * 256 buffers x 256 quads). FUN_005EAB40 hands out the next slice with no bound check, so with
 * more than 256 live primitives (campaign NPCs armed + MP player effects) slices start past the
 * vertex buffer: Lock fails (writes skipped by vb_write_guard) and index writes crash at
 * 0x5EAEFD (dropship door explosions). Pools get 512 buffers, and past the end slices wrap to
 * the start (shared drawing, no crash). */
static void __cdecl note_quad_wrap(DWORD pool)
{
    static volatile LONG n;
    LONG c = InterlockedIncrement(&n);
    if (c <= 5 || c % 100 == 0)
        plog("quad buffer pool %08lX full (%lu quads): slice wraps to the start (#%ld)", pool, rd(pool + 0x30), c);
}
static __declspec(naked) void quad_slice_guard(void)   /* 0x5EABE2: esi pool, eax new buffer */
{
    __asm {
        mov ecx, [esi+34h]
        cmp ecx, [esi+30h]
        jb ok
        pushad
        push esi
        call note_quad_wrap
        add esp, 4
        popad
        xor ecx, ecx
        mov [esi+34h], ecx
    ok:
        imul ecx, [esi+38h]
        push 5EABE9h
        ret
    }
}
/* Actor draw FUN_0045AAC0: in game types 3/4 a body is drawn only while controller byte
 * +0x14D is 0 (0x45ABE8). That byte is a cAIMultiPlayer field; campaign characters have a
 * cAITrooper (etc.) controller where +0x14D is something else, so their bodies were never drawn
 * (weapons are separate objects and showed). Apply the test to cAIMultiPlayer only. */
static __declspec(naked) void body_draw_hook(void)     /* 0x45ABE8 */
{
    __asm {
        mov edx, [ebp+16Ch]
        cmp dword ptr [edx], 67D174h      /* cAIMultiPlayer vtable */
        jne draw
        mov al, [edx+14Dh]
        test al, al
        jne nodraw
    draw:
        push 45ABF8h
        ret
    nodraw:
        push 45ABFCh
        ret
    }
}
/* FUN_005EA2D0 (all vertex-buffer groups released, e.g. on D3D device Reset 0x5E0F2E when a
 * window loses the device) calls Release on every stream buffer; one was already freed
 * (0xFEEEFEEE, crash at 0x5EA321 a few minutes into the level). Skip objects that are not live
 * COM objects. */
static int com_obj_ok(DWORD o)
{
    HMODULE m = 0;
    DWORD vt, fn;
    if (!o || !mem_ok(o, 4)) return 0;
    vt = rd(o);
    if (!vt || !mem_ok(vt, 12)) return 0;
    fn = rd(vt + 8);
    return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              (LPCSTR)(DWORD_PTR)fn, &m) && m;
}
static void __cdecl note_bad_release(DWORD o)
{
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 10) plog("buffer release skipped: %08lX is not a live object", o);
}
static __declspec(naked) void vb_release_guard(void)   /* 0x5EA31A */
{
    __asm {
        mov eax, [ebx+eax+8]
        pushad
        push eax
        call com_obj_ok
        add esp, 4
        test eax, eax
        popad
        jz bad
        mov ecx, [eax]
        push eax
        call dword ptr [ecx+8]
        push 5EA324h
        ret
    bad:
        pushad
        push eax
        call note_bad_release
        add esp, 4
        popad
        push 5EA324h
        ret
    }
}
static __declspec(naked) void ib_release_guard(void)   /* 0x5EA32E */
{
    __asm {
        mov eax, [esi+0Ch]
        pushad
        push eax
        call com_obj_ok
        add esp, 4
        test eax, eax
        popad
        jz bad
        mov edx, [eax]
        push eax
        call dword ptr [edx+8]
        push 5EA337h
        ret
    bad:
        pushad
        push eax
        call note_bad_release
        add esp, 4
        popad
        push 5EA337h
        ret
    }
}
static void install_jmp(DWORD va, const BYTE *old, int n, void *stub, const char *why);;
#include "npc_sync.inc"

/* FUN_00408F50(list, ...) reads list+0x44; cSetHUDWaypointMarker gets the list from the
 * player's controller (vtable +0xA0), which is NULL for cAIMultiPlayer -> client crash at
 * 0x408F56 further down the trenches. NULL list -> 0. */
static __declspec(naked) void waypoint_list_guard(void)   /* 0x408F52 */
{
    __asm {
        mov ebp, [esp+0Ch]
        test ebp, ebp
        jz none
        mov eax, [ebp+44h]
        push 408F59h
        ret
    none:
        pop ebp
        pop ebx
        xor eax, eax
        ret 8
    }
}

/* Weapon fire (15 weapon classes, e.g. 0x4A4E6A): game type 3 builds a cFireWeaponNetworkPacket
 * and applies it, 4 builds and sends it (applied where it arrives, shooter = network slot),
 * anything else fires directly. Campaign characters have no network slot (0x7F) and their AI
 * runs on each copy, so in co-op they never fired. Their weapons now take the direct path. */
/* where each fire function keeps its aim matrix at the game-type check (site = call address) */
static const float *fire_matrix(DWORD site, DWORD site_esp, DWORD weapon)
{
    static const DWORD tab[][2] = {
        { 0x49FEE6, 0x10 }, { 0x4A2A8C, 0x10 }, { 0x4A3C35, 0x14 }, { 0x4A4E6A, 0x10 }, { 0x4A603C, 0x10 },
        { 0x4A6EAE, 0x0C }, { 0x4A847B, 0x10 }, { 0x4A9AAA, 0x10 }, { 0x4AA87C, 0x10 }, { 0x4AB86F, 0xFFFF },
        { 0x4ACD0F, 0x10 }, { 0x4AE411, 0x10 }, { 0x4AFB0F, 0x10 }, { 0x4B11FF, 0x10 }, { 0x4B28FC, 0x10 } };
    DWORD i;
    for (i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        if (tab[i][0] == site) return (const float *)(DWORD_PTR)(tab[i][1] == 0xFFFF ? weapon + 0x9C : site_esp + tab[i][1]);
    return 0;
}
static void ns_note_npc_fire(DWORD owner, DWORD weapon, const float *m);
static DWORD __cdecl weapon_fire_mode(DWORD weapon, DWORD ret, DWORD site_esp)
{
    static volatile LONG n;
    DWORD gt = rd(VA_GAME_TYPE), owner, mis, l3, cnt, i;
    if (gt != 4 || !g_coop_level || !weapon) return gt;
    owner = rd(weapon + 0x124);
    mis = rd(0x7BE7E0); l3 = rd(mis + 0x9C); cnt = rd(mis + 0x64);
    if (!owner || !l3) return gt;
    for (i = 0; i < cnt && i < 8; i++)
        if (rd(l3 + 4 * i) == owner) return gt;
    if (InterlockedIncrement(&n) <= 5) plog("campaign character %08lX fires directly (no network packet)", owner);
    ns_note_npc_shot(owner);
    ns_note_npc_fire(owner, weapon, fire_matrix(ret - 5, site_esp, weapon));
    return 1;
}
/* Same rule for an actor's own network actions: reload (FUN_0049AED0, packet applied by slot at
 * 0x4E1043 - host crash near the dropships with slot 0x7F) and weapon switch (0x45B64C). */
static DWORD __cdecl actor_net_mode(DWORD actor)
{
    DWORD gt = rd(VA_GAME_TYPE), mis, l3, cnt, i;
    if (gt != 4 || !g_coop_level || !actor) return gt;
    mis = rd(0x7BE7E0); l3 = rd(mis + 0x9C); cnt = rd(mis + 0x64);
    if (!l3) return gt;
    for (i = 0; i < cnt && i < 8; i++)
        if (rd(l3 + 4 * i) == actor) return gt;
    return 1;
}
static __declspec(naked) void reload_mode_stub(void)        /* 0x49AEDD: ecx weapon */
{
    __asm {
        push ecx
        push edx
        mov eax, [ecx+124h]
        push eax
        call actor_net_mode
        add esp, 4
        pop edx
        pop ecx
        ret
    }
}
static __declspec(naked) void switch_mode_stub(void)        /* 0x45B64C: ecx actor */
{
    __asm {
        push ecx
        push edx
        push ecx
        call actor_net_mode
        add esp, 4
        pop edx
        pop ecx
        ret
    }
}
static __declspec(naked) void weapon_fire_mode_stub(void)   /* replaces mov eax,[7BE7F8h]; ebp weapon */
{
    __asm {
        push ecx
        push edx
        lea eax, [esp+0Ch]              /* the fire function's esp at the call site */
        push eax
        push dword ptr [esp+0Ch]        /* return address = site + 5 */
        push ebp
        call weapon_fire_mode
        add esp, 0Ch
        pop edx
        pop ecx
        ret
    }
}
/* cSetHUDWaypointMarker step FUN_004D0660: with no marker (MP player's controller has no
 * marker list, guarded at 0x408F52) the step wrote marker+0x64 (client crash 0x4D06A7 at the
 * boss fight). No marker -> finish the step the normal way (0x4D06CE: return 0). */
static __declspec(naked) void waypoint_step_guard(void)   /* 0x4D0680: eax marker, esi step */
{
    __asm {
        test eax, eax
        jz none
        mov ebx, eax
        mov eax, [esi+0Ch]
        push 4D0685h
        ret
    none:
        pop esi
        xor eax, eax
        pop ebx
        ret 4
    }
}
/* Voice line choice FUN_0045EA80 (ebx = event, [arg+0x278+ebx*0xC] = the actor's line for it):
 * the multiplayer player body has no line for some events (client crash 0x45EAB5 when the
 * client's player died, event 7). No line -> "do not speak" (al = 0). */
static __declspec(naked) void voice_line_guard(void)       /* 0x45EAAF */
{
    __asm {
        test ecx, ecx
        jz none
        mov esi, [eax+568h]
        mov eax, [ecx+38h]
        push 45EAB8h
        ret
    none:
        pop esi
        xor eax, eax
        pop ebp
        add esp, 10h
        ret 4
    }
}
/* Player weapons live in per-player pools [0x713D64 + i*4] (8 entries), i = the actor's index in
 * the LOCAL player list mission+0x4F8 (count +0x518). A remote player is not in that list, so
 * every lookup (spawn loadout, respawn reset FUN_00458BD0, pickups via FUN_0044F7F0, default
 * weapon FUN_0045F6B0, ...) gave i = 0 = the local player's pool: both players held the same
 * weapon objects - the rifle vanished from one when the other picked up / respawned / switched,
 * and hits were credited to the wrong player. In co-op a remote player in type-7 slot k uses pool
 * 7 - k. Every lookup site goes through pool_index; g_pool_ptr mimics the loop's list pointer. */
static DWORD g_pool_ptr;
static DWORD __cdecl pool_index(DWORD actor)
{
    DWORD mis = *(volatile DWORD *)0x7BE7E0, cnt, i, l3, n;
    if (!mis) { g_pool_ptr = 0; return 0; }
    cnt = *(DWORD *)(DWORD_PTR)(mis + 0x518);
    for (i = 0; i < cnt && i < 8; i++)
        if (*(DWORD *)(DWORD_PTR)(mis + 0x4F8 + 4 * i) == actor) { g_pool_ptr = mis + 0x4F8 + 4 * i; return i; }
    g_pool_ptr = mis + 0x4F8 + 4 * cnt;
    if (*(volatile DWORD *)VA_GAME_TYPE != 4 || !g_coop_level || !actor) return 0;
    l3 = *(DWORD *)(DWORD_PTR)(mis + 0x9C); n = *(DWORD *)(DWORD_PTR)(mis + 0x64);
    for (i = 0; l3 && i < n && i < 8; i++)
        if (*(DWORD *)(DWORD_PTR)(l3 + 4 * i) == actor) {
            static DWORD logged[8];
            if (logged[i] != actor) { logged[i] = actor; plog("weapon pool: remote player slot %lu (%08lX) uses pool %lu", i, actor, 7 - i); }
            return 7 - i;
        }
    return 0;
}
/* pickups: mov ebx,eax (FUN_0044F7F0 result, esi = actor); call FUN_00457B50 */
static DWORD __cdecl pool_pickup_index(DWORD actor, DWORD site)
{
    static volatile LONG n;
    DWORD i = pool_index(actor);
    if (g_debug && InterlockedIncrement(&n) <= 60) plog("weapon pickup at %08lX: actor %08lX takes from pool %lu", site - 5, actor, i);
    return i;
}
static __declspec(naked) void pool_pickup_stub(void)
{
    __asm {
        pushad
        push dword ptr [esp+20h]      /* return address = site + 5 */
        push esi
        call pool_pickup_index
        add esp, 8
        mov [esp+10h], eax            /* saved ebx */
        popad
        mov eax, 457B50h
        jmp eax
    }
}
static __declspec(naked) void pool_site_457E74(void)
{
    __asm {
        pushad
        push ebp
        call pool_index
        add esp, 4
        mov [esp+1Ch], eax
        popad
        mov ecx, g_pool_ptr
        push 457E8Eh
        ret
    }
}
static __declspec(naked) void pool_site_457FF2(void)
{
    __asm {
        pushad
        push ebp
        call pool_index
        add esp, 4
        mov [esp+1Ch], eax
        popad
        mov ecx, g_pool_ptr
        push 458039h
        ret
    }
}
static __declspec(naked) void pool_site_458A70(void)
{
    __asm {
        pushad
        push ebp
        call pool_index
        add esp, 4
        mov [esp+1Ch], eax
        popad
        mov ecx, g_pool_ptr
        push 458AC4h
        ret
    }
}
static __declspec(naked) void pool_site_458C04(void)
{
    __asm {
        pushad
        push ebp
        call pool_index
        add esp, 4
        mov [esp+1Ch], eax
        popad
        mov ecx, g_pool_ptr
        push 458C63h
        ret
    }
}
static __declspec(naked) void pool_site_45E229(void)
{
    __asm {
        pushad
        push edi
        call pool_index
        add esp, 4
        mov [esp+1Ch], eax
        popad
        mov edx, g_pool_ptr
        push 45E23Eh
        ret
    }
}
static __declspec(naked) void pool_site_45F669(void)
{
    __asm {
        pushad
        push ebx
        call pool_index
        add esp, 4
        mov [esp+1Ch], eax
        popad
        mov ecx, g_pool_ptr
        push 45F6A7h
        ret
    }
}
static __declspec(naked) void pool_site_45F6C8(void)
{
    __asm {
        pushad
        push ebx
        call pool_index
        add esp, 4
        mov [esp+1Ch], eax
        popad
        mov edx, g_pool_ptr
        push 45F715h
        ret
    }
}
static void install_weapon_pools(void)
{
    /* every pickup branch of the collide handler looks the pool up the same way (mov esi,edi;
     * call FUN_0044F7F0; mov ebx,eax; call FUN_00457B50). Only 3 of the 8 were redirected, so the
     * other weapon pickups (lasgun among them) gave a remote player the LOCAL player's weapon
     * object: one gun shared by both players, invisible in its owner's hands. */
    static const DWORD pk[8] = { 0x45B958, 0x45BA7A, 0x45BB26, 0x45BB9E, 0x45BBE1, 0x45BC58, 0x45BCB2, 0x45BDC9 };
    DWORD i;
        { static const BYTE o[6] = { 0x81, 0xC1, 0xF8, 0x04, 0x00, 0x00 };
          install_jmp(0x457E74, o, 6, (void *)pool_site_457E74, "weapon pool per player: FUN_00457E00 (actor reset, 1)"); }
        { static const BYTE o[6] = { 0x81, 0xC1, 0xF8, 0x04, 0x00, 0x00 };
          install_jmp(0x457FF2, o, 6, (void *)pool_site_457FF2, "weapon pool per player: FUN_00457E00 (actor reset, 2)"); }
        { static const BYTE o[6] = { 0x81, 0xC1, 0xF8, 0x04, 0x00, 0x00 };
          install_jmp(0x458A70, o, 6, (void *)pool_site_458A70, "weapon pool per player: player weapons (0x458A64)"); }
        { static const BYTE o[6] = { 0x81, 0xC1, 0xF8, 0x04, 0x00, 0x00 };
          install_jmp(0x458C04, o, 6, (void *)pool_site_458C04, "weapon pool per player: FUN_00458BD0 (respawn weapon reset)"); }
        { static const BYTE o[6] = { 0x81, 0xC2, 0xF8, 0x04, 0x00, 0x00 };
          install_jmp(0x45E229, o, 6, (void *)pool_site_45E229, "weapon pool per player: FUN_0045E210 (weapon from pool)"); }
        { static const BYTE o[6] = { 0x81, 0xC1, 0xF8, 0x04, 0x00, 0x00 };
          install_jmp(0x45F669, o, 6, (void *)pool_site_45F669, "weapon pool per player: FUN_0045F610 (weapon give)"); }
        { static const BYTE o[6] = { 0x81, 0xC2, 0xF8, 0x04, 0x00, 0x00 };
          install_jmp(0x45F6C8, o, 6, (void *)pool_site_45F6C8, "weapon pool per player: FUN_0045F6B0 (default weapon)"); }
    for (i = 0; i < 8; i++) {
        BYTE old[7], nw[7];
        LONG rel = (LONG)(0x457B50 - (pk[i] + 2 + 5));
        old[0] = 0x8B; old[1] = 0xD8; old[2] = 0xE8; memcpy(old + 3, &rel, 4);
        rel = (LONG)((DWORD_PTR)pool_pickup_stub - (pk[i] + 5));
        nw[0] = 0xE8; memcpy(nw + 1, &rel, 4); nw[5] = 0x90; nw[6] = 0x90;
        patch_bytes(pk[i], old, nw, 7, "weapon pool per player: pickup");
    }
}

/* Weapon network packets name the weapon by network id: cActorStatePacket (FUN_004DE680, actor
 * byte +0x24, ids +0x1C/+0x1E for both slots, sent periodically), cChangeWeapon (FUN_004E0EE0,
 * +0x1C), cReloadWeapon (FUN_004E1020, +0x1C), cFireWeapon (FUN_004E0A10 / FUN_004E0C80, +0x34);
 * actor = list13[+0x15 & 0x7F]. The id the other copy sends is its own player's weapon, which here
 * is OUR player's weapon (same pool order): the packet put our rifle into the other player's hands.
 * While such a packet is handled, the id's table entry (mission vtable +0x3C) points to the weapon
 * of the same class in the right player's pool; restored afterwards. */
static DWORD g_wp_tramp[5];
static DWORD g_sw_addr[32], g_sw_old[32];
static int g_sw_n, g_sw_mark[8], g_sw_depth;
static DWORD pool_of(DWORD idx)
{
    DWORD pool = *(volatile DWORD *)(0x713D64 + 4 * idx);
    if (!pool) {
        __asm {
            push ebx
            mov ebx, idx
            mov eax, 457B50h
            call eax
            pop ebx
            mov pool, eax
        }
    }
    return pool;
}
static void __cdecl wpn_pre(DWORD pkt, DWORD kind)
{
    static const BYTE offs[5][2] = { { 0x1C, 0x1E }, { 0x1C, 0 }, { 0x1C, 0 }, { 0x34, 0 }, { 0x34, 0 } };
    static volatile LONG nlog;
    DWORD mis = *(volatile DWORD *)0x7BE7E0, list, slot, actor, P, pool, tbl = 0, k;
    if (g_sw_depth < 8) g_sw_mark[g_sw_depth] = g_sw_n;
    g_sw_depth++;
    if (!mis || *(volatile DWORD *)VA_GAME_TYPE != 4 || !g_coop_level || kind > 4) return;
    list = *(DWORD *)(DWORD_PTR)(mis + 0xC4);
    slot = kind == 0 ? *(BYTE *)(DWORD_PTR)(pkt + 0x24) : (*(BYTE *)(DWORD_PTR)(pkt + 0x15) & 0x7F);
    if (!list || slot >= 8 || slot >= *(DWORD *)(DWORD_PTR)(mis + 0x8C)) return;
    actor = *(DWORD *)(DWORD_PTR)(list + 4 * slot);
    if (!actor) return;
    P = pool_index(actor);
    pool = pool_of(P);
    if (!pool) return;
    __asm {
        mov ecx, mis
        mov eax, [ecx]
        call dword ptr [eax+3Ch]
        mov tbl, eax
    }
    if (!tbl) return;
    for (k = 0; k < 2 && offs[kind][k]; k++) {
        WORD id = *(WORD *)(DWORD_PTR)(pkt + offs[kind][k]);
        DWORD obj, *ent, j, w = 0;
        if (id == 0xFFFF) continue;
        ent = (DWORD *)(DWORD_PTR)(tbl + 4 * id);
        obj = *ent;
        if (!obj || !mem_ok(obj, 4)) continue;
        for (j = 0; j < 16; j++) if (*(DWORD *)(DWORD_PTR)(pool + 4 * j) == obj) break;
        if (j < 16) continue;                                      /* already this player's weapon */
        for (j = 0; j < 16; j++) {
            DWORD c = *(DWORD *)(DWORD_PTR)(pool + 4 * j);
            if (c && *(DWORD *)(DWORD_PTR)c == *(DWORD *)(DWORD_PTR)obj) { w = c; break; }
        }
        if (!w || g_sw_n >= 32) continue;
        g_sw_addr[g_sw_n] = (DWORD)(DWORD_PTR)ent; g_sw_old[g_sw_n] = obj; g_sw_n++;
        *ent = w;
        if (InterlockedIncrement(&nlog) <= 40)
            plog("weapon packet %s: player slot %lu, id %u %08lX -> pool %lu weapon %08lX",
                 kind == 0 ? "state" : kind == 1 ? "change" : kind == 2 ? "reload" : "fire", slot, id, obj, P, w);
    }
}
static void __cdecl wpn_post(void)
{
    int m;
    if (g_sw_depth <= 0) return;
    g_sw_depth--;
    if (g_sw_depth >= 8) return;
    m = g_sw_mark[g_sw_depth];
    while (g_sw_n > m) { g_sw_n--; *(DWORD *)(DWORD_PTR)g_sw_addr[g_sw_n] = g_sw_old[g_sw_n]; }
}
static __declspec(naked) void wpn_wrap0(void)
{
    __asm {
        pushad
        push 0
        push ecx
        call wpn_pre
        add esp, 8
        popad
        call dword ptr [g_wp_tramp + 0]
        pushad
        call wpn_post
        popad
        ret
    }
}
static __declspec(naked) void wpn_wrap1(void)
{
    __asm {
        pushad
        push 1
        push ecx
        call wpn_pre
        add esp, 8
        popad
        call dword ptr [g_wp_tramp + 4]
        pushad
        call wpn_post
        popad
        ret
    }
}
static __declspec(naked) void wpn_wrap2(void)
{
    __asm {
        pushad
        push 2
        push ecx
        call wpn_pre
        add esp, 8
        popad
        call dword ptr [g_wp_tramp + 8]
        pushad
        call wpn_post
        popad
        ret
    }
}
static __declspec(naked) void wpn_wrap3(void)
{
    __asm {
        pushad
        push 3
        push ecx
        call wpn_pre
        add esp, 8
        popad
        call dword ptr [g_wp_tramp + 12]
        pushad
        call wpn_post
        popad
        ret
    }
}
static __declspec(naked) void wpn_wrap4(void)
{
    __asm {
        pushad
        push 4
        push ecx
        call wpn_pre
        add esp, 8
        popad
        call dword ptr [g_wp_tramp + 16]
        pushad
        call wpn_post
        popad
        ret
    }
}
static DWORD make_tramp(DWORD va, int n)
{
    BYTE *t = (BYTE *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!t) return 0;
    memcpy(t, (void *)(DWORD_PTR)va, n);
    t[n] = 0xE9;
    *(LONG *)(t + n + 1) = (LONG)(va + n) - (LONG)(DWORD_PTR)(t + n + 5);
    return (DWORD)(DWORD_PTR)t;
}
static void install_weapon_packets(void)
{
    static const struct { DWORD va; int n; BYTE old[6]; const char *what; } h[5] = {
        { 0x4DE680, 6, { 0x51, 0x53, 0x55, 0x56, 0x8B, 0xF1 }, "actor state packet" },
        { 0x4E0EE0, 6, { 0x53, 0x55, 0x56, 0x57, 0x8B, 0xF9 }, "change weapon packet" },
        { 0x4E1020, 5, { 0x51, 0x53, 0x55, 0x56, 0x57 }, "reload weapon packet" },
        { 0x4E0A10, 5, { 0x83, 0xEC, 0x6C, 0x53, 0x55 }, "fire weapon packet" },
        { 0x4E0C80, 5, { 0x83, 0xEC, 0x70, 0x53, 0x55 }, "fire weapon packet (2)" } };
    static void *stub[5] = { (void *)wpn_wrap0, (void *)wpn_wrap1, (void *)wpn_wrap2, (void *)wpn_wrap3, (void *)wpn_wrap4 };
    int i;
    char why[96];
    for (i = 0; i < 5; i++) {
        if (memcmp((void *)(DWORD_PTR)h[i].va, h[i].old, h[i].n)) { plog("weapon packet hook %08lX: unexpected bytes - skipped", h[i].va); continue; }
        g_wp_tramp[i] = make_tramp(h[i].va, h[i].n);
        if (!g_wp_tramp[i]) continue;
        sprintf(why, "weapon ids per player: %s", h[i].what);
        install_jmp(h[i].va, h[i].old, h[i].n, stub[i], why);
    }
}

/* MP spawn loadout FUN_004586F0 takes the weapon objects from a per-player pool [0x713D64 + i*4]
 * (8 entries), i = the actor's index in the local player list mission+0x4F8. A remote player is
 * not in that list -> i = 0, the local player's pool: both players held the same weapon objects
 * (rifle vanished from one of them, hits credited to the other). Remote players get pool 7 - slot. */
static DWORD __cdecl loadout_index(DWORD actor)
{
    DWORD mis = *(volatile DWORD *)0x7BE7E0, cnt, i, l3, n;
    if (!mis || *(volatile DWORD *)VA_GAME_TYPE != 4 || !actor) return 0xFFFFFFFF;
    cnt = *(DWORD *)(DWORD_PTR)(mis + 0x518);
    for (i = 0; i < cnt && i < 8; i++) if (*(DWORD *)(DWORD_PTR)(mis + 0x4F8 + 4 * i) == actor) return 0xFFFFFFFF;
    i = pool_index(actor);
    return i ? i : 0xFFFFFFFF;
}
static __declspec(naked) void loadout_pool_hook(void)      /* 0x458701: ebx actor, eax name, ecx count */
{
    __asm {
        mov esi, eax
        pushad
        push ebx
        call loadout_index
        add esp, 4
        mov [esp+1Ch], eax
        popad
        cmp eax, 0FFFFFFFFh
        je orig
        mov ebx, eax
        push 458797h
        ret
    orig:
        xor eax, eax
        test ecx, ecx
        push 458707h
        ret
    }
}
/* cAISergeant keeps its squad's controllers in [ctrl+0x13C..] (count +0x134, filled once at
 * setup, never pruned). On the client a member's controller can be freed while the sergeant
 * lives (memory refilled with BEBEBEBE); the sergeant's broadcast FUN_00470D10 (message 0x25)
 * then called through the freed object's vtable and crashed. Drop dead entries first. */
static int obj_alive(DWORD p)
{
    DWORD vt;
    if (p < 0x10000 || !mem_ok(p, 4)) return 0;
    vt = *(DWORD *)(DWORD_PTR)p;
    return vt >= 0x650000 && vt < 0x691000 && mem_ok(vt + 0x80, 4);
}
static void __cdecl squad_sanitize(DWORD ctl)
{
    static volatile LONG nlog;
    DWORD n, i, k = 0, *m;
    if (!ctl || !mem_ok(ctl + 0x134, 0x40)) return;
    n = *(DWORD *)(DWORD_PTR)(ctl + 0x134);
    if (n > 14) n = 14;
    m = (DWORD *)(DWORD_PTR)(ctl + 0x13C);
    for (i = 0; i < n; i++) {
        if (obj_alive(m[i])) m[k++] = m[i];
        else if (InterlockedIncrement(&nlog) <= 20)
            plog("squad of sergeant controller %08lX: member %lu (%08lX) is gone - removed from the list", ctl, i, m[i]);
    }
    *(DWORD *)(DWORD_PTR)(ctl + 0x134) = k;
}
static __declspec(naked) void squad_broadcast_hook(void)   /* 0x470D10: ecx sergeant controller */
{
    __asm {
        pushad
        push ecx
        call squad_sanitize
        add esp, 4
        popad
        push esi
        mov esi, ecx
        mov al, [esi+0Fh]
        push 470D16h
        ret
    }
}
/* Locked doors. FUN_004C3E80 (eax = door, only caller the door-open method 0x4C49F0) says
 * whether a door is locked: door+0x1AC (locked by script) or the descriptor's lock condition
 * (+0x120 -> +0x94, a named condition the coloured key pickups satisfy). Campaign keys can't be
 * picked up in co-op, so g_unlock_doors (Ctrl+F7 / "doors") makes every door count as unlocked. */
static volatile LONG g_unlock_doors;
static __declspec(naked) void door_lock_hook(void)
{
    __asm {
        cmp dword ptr [g_unlock_doors], 0
        je  locked_check
        xor al, al
        ret
    locked_check:
        mov cl, [eax+1ACh]
        push 4C3E86h
        ret
    }
}
static void toggle_doors(void)
{
    LONG v = !InterlockedCompareExchange(&g_unlock_doors, 0, 0);
    InterlockedExchange(&g_unlock_doors, v);
    say("locked doors: %s", v ? "UNLOCKED (every door opens, keys not needed)" : "normal");
    plog("door unlock %s", v ? "on" : "off");
}
/* Coloured keys. The single-player pickup handler (cAIPlayer slot 69, 0x46FB00) switches on the
 * pickup type +0x11C and sends type 1 (cKeyPickup) to ctrl->vt[0x40] (0x46E770: ctrl+0x34+colour*4
 * = pickup, runs the key's script desc+0x30 via pickup->vt[0xB4], HUD "picked up key"). The
 * network handler (cAIMultiPlayer slot 69, 0x46BF60) only takes types 3..7, so keys (type 1) were never
 * picked up in co-op. Hook its loop at 0x46BF80 (ebx pickup, esi controller): type 1 goes to
 * key_touch. The first player to touch a key runs the full handler; every other player
 * controller gets the key slot too. Ctrl+F5 / console "keys" collects every key in the level
 * (pickup list 0x7D3010: [list+8] head, node [0] next, [8] object). */
#define VT_KEY_PICKUP 0x681BBCu
#define VT_AI_MP      0x67D174u
#define KEY_MAX 64
static DWORD g_key_taken[KEY_MAX], g_key_n, g_key_mis;
static volatile LONG g_keys_req;
typedef BYTE (__fastcall *key_recv_t)(DWORD ctrl, DWORD unused, DWORD pickup);
static int key_is_taken(DWORD k)
{
    DWORD i, mis = rd(0x7BE7E0);
    if (mis != g_key_mis) { g_key_mis = mis; g_key_n = 0; }
    for (i = 0; i < g_key_n; i++) if (g_key_taken[i] == k) return 1;
    return 0;
}
static int key_give(DWORD ctrl, DWORD k)
{
    DWORD mis = rd(0x7BE7E0), l3, desc, col, actor, j, fn;
    if (!ctrl || !k || !mem_ok(k, 0x160) || rd(k) != VT_KEY_PICKUP || key_is_taken(k)) return 0;
    if (!mem_ok(ctrl, 0x60) || rd(ctrl) != VT_AI_MP) return 0;
    actor = rd(ctrl + 4);
    if (!actor || !mem_ok(actor, 0x1B0) || (LONG)rd(actor + 0x1A8) <= 0) return 0;
    desc = rd(k + 0x158);
    if (!desc || !mem_ok(desc, 0x40) || (col = rd(desc + 0x38)) > 4) return 0;
    if (g_key_n < KEY_MAX) g_key_taken[g_key_n++] = k;
    fn = rd(rd(ctrl) + 0x40);
    plog("key: %s key %08lX picked up by controller %08lX (actor %08lX) - key handler %08lX",
         col == 0 ? "colour 0" : col == 1 ? "colour 1" : col == 2 ? "colour 2" : col == 3 ? "colour 3" : "colour 4", k, ctrl, actor, fn);
    ((key_recv_t)(DWORD_PTR)fn)(ctrl, 0, k);
    *(float *)(DWORD_PTR)(k + 0x130) = 1.0e9f;          /* not touchable again (0x4C7440 needs 0) */
    l3 = mis ? rd(mis + 0x9C) : 0;
    for (j = 0; l3 && j < 8; j++) {                       /* every other player holds the key too */
        DWORD a = rd(l3 + 4 * j), c = a && mem_ok(a, 0x170) ? rd(a + 0x16C) : 0;
        if (c && c != ctrl && mem_ok(c, 0x48) && rd(c) == VT_AI_MP) *(DWORD *)(DWORD_PTR)(c + 0x34 + col * 4) = k;
    }
    return 1;
}
static void __cdecl key_touch(DWORD ctrl, DWORD k)
{
    __try { key_give(ctrl, k); } __except (EXCEPTION_EXECUTE_HANDLER) { plog("key: exception while giving key %08lX", k); }
}
static __declspec(naked) void key_touch_hook(void)      /* 0x46BF80: ebx pickup, esi controller */
{
    __asm {
        mov eax, [ebx+11Ch]
        cmp eax, 1
        jne not_key
        pushad
        push ebx
        push esi
        call key_touch
        add esp, 8
        popad
        push 46BFCAh
        ret
    not_key:
        push 46BF86h
        ret
    }
}
static void keys_request(void) { InterlockedExchange(&g_keys_req, 1); say("collecting every key in the level"); }
static void keys_collect(void)                          /* game thread */
{
    DWORD mis, me, ctrl, head, n, guard = 0, got = 0, seen = 0;
    if (!InterlockedExchange(&g_keys_req, 0)) return;
    mis = rd(0x7BE7E0); me = mis ? rd(mis + 0x4F8) : 0; ctrl = me ? rd(me + 0x16C) : 0;
    if (!ctrl) { say("keys: no local player"); return; }
    head = rd(0x7D3010 + 8);
    if (!head || !mem_ok(head, 12)) { say("keys: no pickup list"); return; }
    for (n = rd(head); n && n != head && guard < 4096 && mem_ok(n, 12); n = rd(n), guard++) {
        DWORD k = rd(n + 8);
        if (k && mem_ok(k, 4) && rd(k) == VT_KEY_PICKUP) {
            seen++;
            __try { got += key_give(ctrl, k); } __except (EXCEPTION_EXECUTE_HANDLER) { plog("key: exception on %08lX", k); }
        }
    }
    plog("keys: %lu key pickups in the level, %lu collected now", seen, got);
    say("keys: %lu in the level, %lu collected now", seen, got);
}
static void install_fire_mode_calls(void)
{
    static const BYTE kt_old[6] = { 0x8B, 0x83, 0x1C, 0x01, 0x00, 0x00 };
    install_jmp(0x46BF80, kt_old, 6, (void *)key_touch_hook, "co-op: coloured key pickups (network pickup handler skips type 1)");
    static const BYTE dl_old[6] = { 0x8A, 0x88, 0xAC, 0x01, 0x00, 0x00 };
    install_jmp(0x4C3E80, dl_old, 6, (void *)door_lock_hook, "locked doors: unlock toggle (Ctrl+F7)");
    static const BYTE sq_old[6] = { 0x56, 0x8B, 0xF1, 0x8A, 0x46, 0x0F };
    install_jmp(0x470D10, sq_old, 6, (void *)squad_broadcast_hook, "sergeant squad message: skip freed members");
    static const BYTE lp_old[6] = { 0x8B, 0xF0, 0x33, 0xC0, 0x85, 0xC9 };
    install_jmp(0x458701, lp_old, 6, (void *)loadout_pool_hook, "spawn loadout: own weapon pool for remote players");
    install_weapon_pools();
    install_weapon_packets();
    static const BYTE vl_old[9] = { 0x8B, 0xB0, 0x68, 0x05, 0x00, 0x00, 0x8B, 0x41, 0x38 };
    install_jmp(0x45EAAF, vl_old, 9, (void *)voice_line_guard, "voice line: skip when the actor has no line for the event");
    static const BYTE ws_old[5] = { 0x8B, 0xD8, 0x8B, 0x46, 0x0C };
    install_jmp(0x4D0680, ws_old, 5, (void *)waypoint_step_guard, "HUD waypoint step: skip when there is no marker");
    static const DWORD site[15] = { 0x49FEE6, 0x4A2A8C, 0x4A3C35, 0x4A4E6A, 0x4A603C, 0x4A6EAE, 0x4A847B,
        0x4A9AAA, 0x4AA87C, 0x4AB86F, 0x4ACD0F, 0x4AE411, 0x4AFB0F, 0x4B11FF, 0x4B28FC };
    static const BYTE old[5] = { 0xA1, 0xF8, 0xE7, 0x7B, 0x00 };
    int i;
    for (i = 0; i < 15; i++) {
        BYTE nw[5];
        LONG rel = (LONG)((DWORD_PTR)weapon_fire_mode_stub - (site[i] + 5));
        nw[0] = 0xE8; memcpy(nw + 1, &rel, 4);
        patch_bytes(site[i], old, nw, 5, "weapon fire: campaign characters fire directly");
    }
    {
        BYTE nw[5];
        LONG rel = (LONG)((DWORD_PTR)reload_mode_stub - (0x49AEDD + 5));
        nw[0] = 0xE8; memcpy(nw + 1, &rel, 4);
        patch_bytes(0x49AEDD, old, nw, 5, "weapon reload: campaign characters reload directly");
        rel = (LONG)((DWORD_PTR)switch_mode_stub - (0x45B64C + 5));
        memcpy(nw + 1, &rel, 4);
        patch_bytes(0x45B64C, old, nw, 5, "weapon switch: campaign characters switch directly");
    }
}
#define PRIM_POOL 8192
static DWORD g_prim_pool[PRIM_POOL][3];
static DWORD *__cdecl prim_extra_node(void)
{
    static volatile LONG n, warned;
    static int next;
    int k;
    for (k = 0; k < PRIM_POOL; k++) {
        int i = (next + k) % PRIM_POOL;
        if (g_prim_pool[i][2] == 0) {
            DWORD *node = g_prim_pool[i];
            next = (i + 1) % PRIM_POOL;
            node[0] = node[1] = 0;
            {
                LONG c = InterlockedIncrement(&n);
                if (c == 1 || c % 500 == 0)
                    plog("render primitive table past 300: extra node #%ld", c);
            }
            return node;
        }
    }
    if (!InterlockedExchange(&warned, 1))
        plog("render primitive pool exhausted: using heap nodes");
    return (DWORD *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 12);
}
static __declspec(naked) void prim_slot_hook(void)     /* 0x5D8D6E, end of the table scan */
{
    __asm {
        cmp edi, 12Dh
        jb more
        test dl, dl
        jnz found
        pushad
        call prim_extra_node
        mov [esp+4], eax            /* esi in the pushad frame */
        popad
        inc dword ptr [ecx+0E1Ch]
    found:
        push 5D8DA2h
        ret
    more:
        push 5D8D31h
        ret
    }
}
static DWORD g_prim_a, g_prim_b;
static void __cdecl note_prim_full(DWORD which)
{
    static volatile LONG n;
    LONG c = InterlockedIncrement(&n);
    if (c <= 5 || c % 50 == 0)
        plog("render primitive table full (300): laser %s primitive shared (#%ld)", which ? "head" : "beam", c);
}
static __declspec(naked) void prim_a_hook(void)        /* 0x4B5D8A */
{
    __asm {
        test eax, eax
        jz none
        mov g_prim_a, eax
        jmp ok
    none:
        pushad
        push 0
        call note_prim_full
        add esp, 4
        popad
        mov eax, g_prim_a
    ok:
        mov ecx, eax
        mov dword ptr [esi+18h], eax
        push 4B5D8Fh
        ret
    }
}
static __declspec(naked) void prim_b_hook(void)        /* 0x4B5DBB */
{
    __asm {
        test eax, eax
        jz none
        mov g_prim_b, eax
        jmp ok
    none:
        pushad
        push 1
        call note_prim_full
        add esp, 4
        popad
        mov eax, g_prim_b
    ok:
        mov ecx, eax
        mov dword ptr [esi+1Ch], eax
        push 4B5DC0h
        ret
    }
}

/* FUN_004de680 applies a cActorStateNetworkPacket to network actor [packet+0x24] of the list at
 * mission+0xC4. On the client, actor 0 of that list had no controller (+0x16C NULL) on L01_a and
 * the client crashed at 0x4DE69F. Ignore the packet for an actor without a controller. */
static void __cdecl note_no_ctrl(DWORD actor)
{
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 10)
        plog("actor state packet for network actor 0x%08lX without controller - ignored", actor);
}
static __declspec(naked) void actor_state_guard(void)   /* 0x4DE699: ebx actor */
{
    __asm {
        test ebx, ebx
        jz none
        mov ebp, dword ptr [ebx+16Ch]
        test ebp, ebp
        jz none
        mov eax, dword ptr [ebp]
        push 4DE6A2h
        ret
    none:
        pushad
        push ebx
        call note_no_ctrl
        add esp, 4
        popad
        pop esi
        pop ebp
        pop ebx
        pop ecx
        ret
    }
}


/* Script dialogue text (0x4CEAFF..0x4CEB18): FUN_0044eb20 gives the speaking/target actor and the
 * text goes to [[actor+0x16C]+0x94]+0x104, the HUD of that player. On the client the targeted
 * "Player" is the host's remote actor with no HUD (client crash at 0x419CE0). Use this copy's own
 * player view (mission+0x520) instead, so every player sees the subtitles. */
static __declspec(naked) void subtitle_guard(void)      /* 0x4CEB0A: ecx controller */
{
    __asm {
        mov esi, dword ptr [ecx+94h]
        test esi, esi
        jnz ok
        mov esi, dword ptr ds:[7BE7E0h]
        test esi, esi
        jz skip
        mov esi, dword ptr [esi+520h]
        test esi, esi
        jz skip
    ok:
        add esi, 104h
        push 4CEB16h
        ret
    skip:
        push 4CEB1Dh
        ret
    }
}


/* Actor move packet FUN_004DF420 takes actor = list13[pkt+0x15 & 0xF] and uses its controller
 * [actor+0x16C] without a check. If that entry is not a player (list not sorted yet), skip the
 * packet (client crash at 0x4DF44B, list13[slot] was a cButton). */
static void __cdecl note_bad_move(DWORD obj, DWORD pkt)
{
    static volatile LONG n;
    char d[64];
    LONG c = InterlockedIncrement(&n);
    if (c <= 10 || c % 500 == 0)
        plog("move packet #%ld for slot %lu skipped: network list entry is %s %08lX with no controller",
             c, (rd(pkt + 0x14) >> 8) & 0xF, obj && class_of(obj, d, sizeof(d)) ? d : "?", obj);
    ensure_netlist();
}
/* Facing diagnostics (any game mode): once a second per slot, what an incoming move packet
 * carries and what the receiving actor does with it. FUN_004DF420 copies 7 dwords built from the
 * packet (flags, +0x1C/+0x1E/+0x20/+0x22 shorts, +0x16/+0x17 chars) into [actor+0x170]+0x40C. */
static void __cdecl note_move(DWORD pkt)
{
    static DWORD last[16];
    DWORD now = GetTickCount(), slot, mis, l13, a, mv, ctl, me;
    char cc[64], mc[64];
    if (!g_debug || !pkt || !mem_ok(pkt, 0x34)) return;
    slot = *(BYTE *)(DWORD_PTR)(pkt + 0x15) & 0xF;
    if (now - last[slot] < 1000) return;
    last[slot] = now;
    mis = rd(0x7BE7E0); l13 = mis ? rd(mis + 0xC4) : 0; a = l13 ? rd(l13 + slot * 4) : 0;
    me = mis ? rd(mis + 0x4F8) : 0;
    ctl = a ? rd(a + 0x16C) : 0; mv = a ? rd(a + 0x170) : 0;
    {
        const short *sh = (const short *)(DWORD_PTR)(pkt + 0x1C);
        const BYTE *pb = (const BYTE *)(DWORD_PTR)pkt;
        float *m = a && mem_ok(a + 4, 0x40) ? (float *)(DWORD_PTR)(a + 4) : NULL;
        float *ms = me && mem_ok(me + 4, 0x40) ? (float *)(DWORD_PTR)(me + 4) : NULL;
        plog("move in slot %lu: flags %02X c16 %d c17 %d s1C %d s1E %d s20 %d s22 %d s24 %d s26 %d | actor %08lX%s facing %.0f, ctrl %s, mover %s"
             " +40C %.3f %.3f %.3f %.3f %.3f | my facing %.0f",
             slot, pb[0x15], (signed char)pb[0x16], (signed char)pb[0x17], sh[0], sh[1], sh[2], sh[3], sh[4], sh[5],
             a, a == me ? " (me)" : "", m ? atan2(m[8], m[10]) * 57.29578 : -999.0,
             ctl && class_of(ctl, cc, sizeof(cc)) ? cc : "-", mv && class_of(mv, mc, sizeof(mc)) ? mc : "-",
             mv && mem_ok(mv + 0x40C, 0x20) ? *(float *)(DWORD_PTR)(mv + 0x410) : 0.0f,
             mv && mem_ok(mv + 0x40C, 0x20) ? *(float *)(DWORD_PTR)(mv + 0x414) : 0.0f,
             mv && mem_ok(mv + 0x40C, 0x20) ? *(float *)(DWORD_PTR)(mv + 0x418) : 0.0f,
             mv && mem_ok(mv + 0x40C, 0x20) ? *(float *)(DWORD_PTR)(mv + 0x41C) : 0.0f,
             mv && mem_ok(mv + 0x40C, 0x20) ? *(float *)(DWORD_PTR)(mv + 0x420) : 0.0f,
             ms ? atan2(ms[8], ms[10]) * 57.29578 : -999.0);
    }
}
static __declspec(naked) void move_pkt_note(void)      /* 0x4DF420: ecx packet */
{
    __asm {
        pushad
        push ecx
        call note_move
        add esp, 4
        popad
        sub esp, 4Ch
        push ebx
        mov ebx, ecx
        push 4DF426h
        ret
    }
}
static __declspec(naked) void move_pkt_guard(void)     /* 0x4DF43F: eax actor, ebx packet */
{
    __asm {
        test eax, eax
        jz bad
        mov ebp, dword ptr [eax+16Ch]
        mov esi, dword ptr [eax+170h]
        test ebp, ebp
        jz bad
        push 4DF44Bh
        ret
    bad:
        pushad
        push ebx
        push eax
        call note_bad_move
        add esp, 8
        popad
        pop esi
        pop ebp
        pop ebx
        add esp, 4Ch
        ret
    }
}

/* Damage FUN_0045D6xx: in game types 3/4 every hit goes through FUN_0045D880, which packs the
 * victim's network index into 4 bits (cActorDamageNetworkPacket +0x15) and applies it through the
 * packet handler FUN_004DD9E0. Only players fit; a scripted kill of a campaign NPC (index 0x5F ->
 * slot 15, a cMPSpawnPoint) crashed the host at 0x4DDA1F. Non-player victims in co-op take the
 * single-player path instead: health -= damage, death FUN_0045DBC0 at 0 or below. */
static volatile LONG g_npc_dmg;
static DWORD __cdecl is_coop_player(DWORD actor)
{
    DWORD mis = rd(0x7BE7E0), l3 = rd(mis + 0x9C), n = rd(mis + 0x64), i;
    char d[64];
    if (!mis || !l3) return 1;
    for (i = 0; i < n && i < 8; i++)
        if (rd(l3 + 4 * i) == actor) return 1;
    if (InterlockedIncrement(&g_npc_dmg) <= 20) {
        DWORD nm = rd(actor + 8);
        plog("damage to non-player %s %08lX \"%s\": applied locally (health %ld)",
             class_of(actor, d, sizeof(d)) ? d : "?", actor,
             nm && printable_str(nm, d, sizeof(d)) ? d : "", (LONG)rd(actor + 0x1A8));
    }
    return 0;
}
static __declspec(naked) void npc_damage_hook(void)    /* 0x45D832: ebx victim, ebp info, edi damage */
{
    __asm {
        cmp dword ptr ds:[7BE7F8h], 4
        jne net
        pushad
        push 0
        push edi
        push ebp
        push ebx
        call ns_filter_damage
        add esp, 10h
        test eax, eax
        popad
        jz nofilter
        pop edi
        push 45D86Bh
        ret
    nofilter:
        pushad
        push ebx
        call is_coop_player
        add esp, 4
        mov dword ptr [esp+1Ch], eax
        popad
        test eax, eax
        jnz net
        sub dword ptr [ebx+1A8h], edi
        pop edi
        mov eax, dword ptr [ebx+1A8h]
        test eax, eax
        jg done
        mov eax, ebp
        mov esi, ebx
        mov ecx, 45DBC0h
        call ecx
    done:
        push 45D86Bh
        ret
    net:
        push ebp
        mov dword ptr [ebp+1Ch], edi
        mov edi, dword ptr [esp+18h]
        push 45D83Ah
        ret
    }
}

/* Second damage path (splash/explosions) FUN_0045D2xx: game types 3/4 call FUN_0045D880 at
 * 0x45D3B4 for victim esi. Non-players in co-op take the single-player branch at 0x45D3C2. */
static __declspec(naked) void npc_damage_hook2(void)   /* 0x45D3AC: esi victim */
{
    __asm {
        cmp dword ptr ds:[7BE7F8h], 4
        jne net
        pushad
        lea eax, [esp+20h+0Ch]          /* damage info */
        mov ecx, [esp+20h+28h]          /* damage */
        push 1
        push ecx
        push eax
        push esi
        call ns_filter_damage
        add esp, 10h
        test eax, eax
        popad
        jz nofilter
        push 45D3F0h
        ret
    nofilter:
        pushad
        push esi
        call is_coop_player
        add esp, 4
        mov dword ptr [esp+1Ch], eax
        popad
        test eax, eax
        jnz net
        push 45D3C2h
        ret
    net:
        lea eax, [esp+0Ch]
        push eax
        push esi
        push 45D3B2h
        ret
    }
}
/* Catch-all in the damage packet handler FUN_004DD9E0: victim = list13[slot] must have a
 * controller (+0x16C); otherwise drop the packet (host crash at 0x4DDA1F, slot 15 = spawn point). */
static void __cdecl note_bad_damage(DWORD obj, DWORD pkt)
{
    static volatile LONG n;
    char d[64];
    LONG c = InterlockedIncrement(&n);
    if (c <= 10 || c % 500 == 0)
        plog("damage packet #%ld for slot %lu dropped: network list entry is %s %08lX with no controller",
             c, rd(pkt + 0x14) >> 8 & 0xF, obj && class_of(obj, d, sizeof(d)) ? d : "?", obj);
}
static __declspec(naked) void damage_pkt_guard(void)   /* 0x4DDA16: ecx list, edx slot, esi packet */
{
    __asm {
        mov edi, dword ptr [ecx+edx*4]
        test edi, edi
        jz bad
        mov ebx, dword ptr [edi+16Ch]
        test ebx, ebx
        jz bad
        push 4DDA1Fh
        ret
    bad:
        pushad
        push esi
        push edi
        call note_bad_damage
        add esp, 8
        popad
        push 4DDAE2h
        ret
    }
}

/* Screen overlay: the player camera ([[mission+0x4F8]+0x16C] vtable +0x2C) has a fade struct at
 * +0xBC: +0x08 colour ARGB, +0x0C, +0x10 rate, +0x14, +0x18 time, +0x1C mode, +0x24 active,
 * +0x25, +0x26 lock. cSetScreenFxElement and the pause code (FUN_0044DCC0) fill it; the camera
 * reset FUN_00454C90 clears it. In co-op the world draws black under the HUD: log the struct
 * every second, and clear a fade that stays active for 8 s (nothing in MP ends it). */
/* Local player: the mission's "my player" pointer mission+0x4F8 is set by the level loader to
 * the first type-7 actor ("Player" = net slot 0). FUN_00450420 gives net slot N the N-th
 * type-7 actor's controller and view, but nothing moves +0x4F8, so on the client (slot 1) the
 * game rendered through the host player's camera (black world, its fade never updated) and
 * aimed HUD sounds at the wrong actor. Keep +0x4F8 = type-7 list[my slot] in network games;
 * my slot = [[0x7BE840]+0x200] as in FUN_00450420. */
static void fix_local_player(void)
{
    static DWORD last_set;
    DWORD mis = rd(0x7BE7E0), ng = rd(0x7BE840), slot, l3, n, want, cur;
    char d[64];
    if (!mis || !ng || rd(VA_GAME_TYPE) != 4) return;
    slot = rd(ng + 0x200); l3 = rd(mis + 0x9C); n = rd(mis + 0x64);
    if (slot >= 8 || slot >= n || !l3) return;
    want = rd(l3 + 4 * slot); cur = rd(mis + 0x4F8);
    if (!want || want == cur) return;
    *(DWORD *)(DWORD_PTR)(mis + 0x4F8) = want;
    if (want != last_set) {
        last_set = want;
        plog("local player: mission+0x4F8 %08lX -> %08lX (%s, net slot %lu)", cur, want,
             class_of(want, d, sizeof(d)) ? d : "?", slot);
    }
}

typedef DWORD (__fastcall *getcam_t)(DWORD self, DWORD unused);
/* Co-op teleport (requests come from F5/F6 in the game window - read from the game's own
 * DirectInput keyboard data and from a GetAsyncKeyState poll - and from the admin console:
 * tp, up [m], goto x y z, pos). Done on the game thread in check_screen_fx.
 * Position = vec3 at [actor+0x44]. */
static volatile LONG g_tp_req;          /* 1 to other player, 2 up, 3 goto, 4 print */
static float g_tp_arg[3];
static void tp_request(int what) { InterlockedExchange(&g_tp_req, what); }
static int ns_peer_player_pos(float *out);
static DWORD g_tp_check_ms, g_tp_check_actor;
/* Every copy of the player's position (the game restores +0x34 from one of them): scan the actor,
 * its controller and the objects the actor points at for (x, y +-2.5, z) and move each by delta. */
#define TP_MAXHIT 128
static DWORD g_tp_hit[TP_MAXHIT], g_tp_nhit;
/* Every exact copy of the player's x and z (with y within 2.5 m) in the game's private writable
 * memory, except this thread's stack: moved by the teleport delta. */
static void tp_move_all(DWORD me, const float *p, const float *d)
{
    MEMORY_BASIC_INFORMATION mb;
    BYTE *at = (BYTE *)0x10000;
    DWORD stk = (DWORD)(DWORD_PTR)&mb, x = *(DWORD *)&p[0], z = *(DWORD *)&p[2], ctl = rd(me + 0x16C), t0 = GetTickCount();
    g_tp_nhit = 0;
    while ((DWORD_PTR)at < 0x7FFE0000 && VirtualQuery(at, &mb, sizeof(mb))) {
        BYTE *base = (BYTE *)mb.BaseAddress, *end = base + mb.RegionSize;
        if (mb.State == MEM_COMMIT && mb.Type == MEM_PRIVATE && (mb.Protect & 0xFF) == PAGE_READWRITE && !(mb.Protect & PAGE_GUARD)
            && !(stk >= (DWORD)(DWORD_PTR)base && stk < (DWORD)(DWORD_PTR)end)) {
            DWORD *w = (DWORD *)base, *we = (DWORD *)(end - 12);
            for (; w <= we; w++) {
                if (*w != x || w[2] != z) continue;
                {
                    float *f = (float *)w;
                    DWORD ad = (DWORD)(DWORD_PTR)w;
                    if (fabs(f[1] - p[1]) > 2.5f || g_tp_nhit >= TP_MAXHIT) continue;
                    if (ad == me + 0x34) continue;                       /* written by the caller */
                    g_tp_hit[g_tp_nhit++] = ad;
                    plog("  teleport: copy at %08lX%s (%.2f %.2f %.2f)", ad,
                         ad >= me && ad < me + 0x800 ? " (actor)" : ctl && ad >= ctl && ad < ctl + 0x800 ? " (controller)" : "",
                         f[0], f[1], f[2]);
                    f[0] += d[0]; f[1] += d[1]; f[2] += d[2];
                }
            }
        }
        at = end;
    }
    plog("  teleport: %lu position copies moved (memory scan %lu ms)", g_tp_nhit, GetTickCount() - t0);
}

/* Data breakpoint (DR0, write, 4 bytes) on the player's x for 1 s after a teleport: logs the code
 * that puts the position back. */
static volatile LONG g_wp_on, g_wp_n;
static DWORD g_wp_eip[16], g_wp_cnt[16], g_wp_tid;
static LONG CALLBACK wp_veh(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Dr6 &= ~0xFul;
    if (g_wp_on) {
        DWORD e = ep->ContextRecord->Eip, i;
        for (i = 0; i < (DWORD)g_wp_n; i++) if (g_wp_eip[i] == e) { g_wp_cnt[i]++; break; }
        if (i == (DWORD)g_wp_n && g_wp_n < 16) { g_wp_eip[i] = e; g_wp_cnt[i] = 1; g_wp_n++; }
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
static int wp_set(DWORD addr)
{
    HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, g_wp_tid);
    CONTEXT c;
    int ok = 0;
    if (!h) return 0;
    SuspendThread(h);
    memset(&c, 0, sizeof(c));
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(h, &c)) {
        c.Dr0 = addr;
        c.Dr7 = (c.Dr7 & ~0x000F0003ul) | (addr ? (1ul | (1ul << 16) | (3ul << 18)) : 0);
        ok = SetThreadContext(h, &c) ? 1 : 0;
    }
    ResumeThread(h);
    CloseHandle(h);
    return ok;
}
static const char *g_wp_label = "teleport";
static DWORD WINAPI wp_thread(LPVOID arg)
{
    static int veh;
    DWORD addr = (DWORD)(DWORD_PTR)arg, i;
    HMODULE me = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)wp_thread, &me);
    if (!veh) { AddVectoredExceptionHandler(1, wp_veh); veh = 1; }
    g_wp_n = 0;
    InterlockedExchange(&g_wp_on, 1);
    if (!wp_set(addr)) { plog("  teleport watch: could not set the data breakpoint"); g_wp_on = 0; return 0; }
    Sleep(1000);
    wp_set(0);
    InterlockedExchange(&g_wp_on, 0);
    plog("  %s watch: %ld code site(s) wrote x at %08lX in 1 s:", g_wp_label, g_wp_n, addr);
    for (i = 0; i < (DWORD)g_wp_n; i++) {
        HMODULE m = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(DWORD_PTR)g_wp_eip[i], &m);
        plog("    after %08lX  x%lu  (%s)", g_wp_eip[i], g_wp_cnt[i],
             m == me ? "co-op proxy" : g_wp_eip[i] >= 0x400000 && g_wp_eip[i] < 0x700000 ? "game" : "other module");
    }
    return 0;
}
/* game thread: watch writes to addr for 1 s (one watch at a time) */
static int arm_watch(DWORD addr, const char *label)
{
    if (g_wp_on || !g_debug) return 0;
    g_wp_tid = GetCurrentThreadId();
    g_wp_label = label;
    InterlockedExchange(&g_wp_on, 1);
    CloseHandle(CreateThread(NULL, 0, wp_thread, (LPVOID)(DWORD_PTR)addr, 0, NULL));
    return 1;
}

static float g_tp_target[3];
static void do_teleport(void)
{
    LONG what;
    DWORD mis, ng, l3, n, me, i, slot = 0;
    float *m, *mp;
    if (g_tp_check_ms && GetTickCount() - g_tp_check_ms >= 500) {
        DWORD a = g_tp_check_actor;
        g_tp_check_ms = 0;
        if (a && mem_ok(a + 0x34, 12)) {
            float *p = (float *)(DWORD_PTR)(a + 0x34);
            float dx = p[0] - g_tp_target[0], dy = p[1] - g_tp_target[1], dz = p[2] - g_tp_target[2];
            plog("teleport check: now at (%.1f %.1f %.1f), %.1f m from the target - %s", p[0], p[1], p[2],
                 (float)sqrt(dx * dx + dy * dy + dz * dz), dx * dx + dy * dy + dz * dz < 4.0f ? "OK" : "moved back");
            say("teleport %s", dx * dx + dy * dy + dz * dz < 4.0f ? "done" : "was undone by the game (see log)");
            {
                DWORD k;
                for (k = 0; k < g_tp_nhit; k++) {
                    float *f = (float *)(DWORD_PTR)g_tp_hit[k];
                    if (mem_ok(g_tp_hit[k], 12)) plog("  copy %08lX now (%.1f %.1f %.1f)", g_tp_hit[k], f[0], f[1], f[2]);
                }
            }
        }
    }
    what = InterlockedExchange(&g_tp_req, 0);
    if (!what) return;
    mis = rd(0x7BE7E0); ng = rd(0x7BE840);
    if (!mis || rd(VA_GAME_TYPE) != 4) { plog("teleport: not in a network game"); say("teleport: not in a network game"); return; }
    l3 = rd(mis + 0x9C); n = rd(mis + 0x64);
    me = rd(mis + 0x4F8);                         /* local player (kept right by fix_local_player) */
    if (!me || !mem_ok(me + 0x34, 0x50)) { plog("teleport: no local player"); say("teleport: no local player"); return; }
    if (ng) slot = rd(ng + 0x200);
    m = (float *)(DWORD_PTR)(me + 0x34);          /* current position ([actor+0x44]) */
    mp = (float *)(DWORD_PTR)(me + 0x78);         /* previous-frame position (collision sweep start) */
    if (what == 1) {
        float o[3];
        if (!ns_peer_player_pos(o)) { plog("teleport: the other player's position is not known (sync channel)"); say("teleport: other player not known yet"); return; }
        g_tp_target[0] = o[0] + 0.8f; g_tp_target[1] = o[1] + 0.3f; g_tp_target[2] = o[2];
    } else if (what == 2) {
        g_tp_target[0] = m[0]; g_tp_target[1] = m[1] + g_tp_arg[0]; g_tp_target[2] = m[2];
    } else if (what == 3) {
        g_tp_target[0] = g_tp_arg[0]; g_tp_target[1] = g_tp_arg[1]; g_tp_target[2] = g_tp_arg[2];
    } else {
        plog("position: %.2f %.2f %.2f (net slot %lu)", m[0], m[1], m[2], slot);
        say("position: %.2f %.2f %.2f", m[0], m[1], m[2]);
        return;
    }
    plog("teleport (%s): (%.1f %.1f %.1f) -> (%.1f %.1f %.1f)", what == 1 ? "to the other player" : what == 2 ? "lift" : "goto",
         m[0], m[1], m[2], g_tp_target[0], g_tp_target[1], g_tp_target[2]);
    {
        float p0[3], d[3];
        for (i = 0; i < 3; i++) { p0[i] = m[i]; d[i] = g_tp_target[i] - m[i]; }
        tp_move_all(me, p0, d);
    }
    for (i = 0; i < 3; i++) { m[i] = g_tp_target[i]; mp[i] = g_tp_target[i]; }
    g_tp_check_actor = me;
    arm_watch(me + 0x34, "teleport"); g_tp_check_ms = GetTickCount();
}
static void ensure_netlist(void);
/* Noclip (Ctrl+F6 / console "noclip"). Runs right after the local player's own move each frame
 * (ns_after_move, 0x459F71): the game's move (walking, gravity, collision) is thrown away and the
 * player is put at our own fly position. The position lives in several exact copies (teleport
 * tests 42/43: actor+0x34, more in the actor and in the motion model [actor+0x170]); every copy
 * with the same x/z (y within 2.5 m) in those two blocks is shifted, plus the previous-frame
 * position +0x78. Keys (window focused): W/S forward/back, A/D strafe, Space up, C down, Shift
 * fast. Forward = the actor's facing (matrix row 2 at actor+4), sign learned from the game's own
 * walk while only W is held. God mode is on while flying and 3 s after. */
static volatile LONG g_noclip;
static int g_nc_init, g_nc_sign = 1, g_nc_had_god, g_nc_votes;
static float g_nc_pos[3];
static DWORD g_nc_actor, g_nc_off_ms;
static LARGE_INTEGER g_nc_t;
static DWORD *cheat_flags(void);
static int our_window_focused(void);
static void nc_shift(DWORD base, DWORD len, const float *cur, const float *d)
{
    DWORD x = *(const DWORD *)&cur[0], z = *(const DWORD *)&cur[2], *w, *we;
    if (!base || !mem_ok(base, len)) return;
    w = (DWORD *)(DWORD_PTR)base; we = (DWORD *)(DWORD_PTR)(base + len - 12);
    for (; w <= we; w++) {
        float *f = (float *)w;
        if (*w != x || w[2] != z || fabs(f[1] - cur[1]) > 2.5f) continue;
        f[0] += d[0]; f[1] += d[1]; f[2] += d[2];
        w += 2;
    }
}
static int key_dn(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static void noclip_after_move(DWORD actor)
{
    DWORD mis = rd(0x7BE7E0), *cf;
    float cur[3], d[3], *m, *mp, fw[3], rt[3], len, dt, sp, v[3];
    LARGE_INTEGER now, fq;
    if (!g_noclip) {
        if (g_nc_off_ms && GetTickCount() - g_nc_off_ms > 3000) {
            g_nc_off_ms = 0;
            if (!g_nc_had_god && (cf = cheat_flags())) InterlockedAnd((volatile LONG *)cf, ~(LONG)CHEAT_INVULNERABLE);
        }
        g_nc_init = 0;
        return;
    }
    if (!mis || actor != rd(mis + 0x4F8) || !mem_ok(actor, 0x800)) return;
    m = (float *)(DWORD_PTR)(actor + 0x34); mp = (float *)(DWORD_PTR)(actor + 0x78);
    cur[0] = m[0]; cur[1] = m[1]; cur[2] = m[2];
    QueryPerformanceCounter(&now); QueryPerformanceFrequency(&fq);
    if (!g_nc_init || g_nc_actor != actor) {
        g_nc_init = 1; g_nc_actor = actor; g_nc_t = now; g_nc_votes = 0;
        g_nc_pos[0] = cur[0]; g_nc_pos[1] = cur[1]; g_nc_pos[2] = cur[2];
        plog("noclip: start at (%.1f %.1f %.1f)", cur[0], cur[1], cur[2]);
        return;
    }
    dt = (float)(now.QuadPart - g_nc_t.QuadPart) / (float)fq.QuadPart;
    g_nc_t = now;
    if (dt > 0.1f) dt = 0.1f;
    if (dt < 0) dt = 0;
    {
        float *mx = (float *)(DWORD_PTR)(actor + 4);
        fw[0] = mx[8]; fw[1] = 0; fw[2] = mx[10];
        len = (float)sqrt(fw[0] * fw[0] + fw[2] * fw[2]);
        if (len < 1e-4f) { fw[0] = 0; fw[2] = 1; len = 1; }
        fw[0] /= len; fw[2] /= len;
    }
    v[0] = v[1] = v[2] = 0;
    if (our_window_focused()) {
        int kw = key_dn('W'), ks = key_dn('S'), ka = key_dn('A'), kd = key_dn('D');
        /* learn which way "forward" is from the game's own walk (only W held, moved > 2 cm) */
        if (kw && !ks && !ka && !kd && g_nc_votes < 40) {
            float gx = cur[0] - g_nc_pos[0], gz = cur[2] - g_nc_pos[2], dot = gx * fw[0] + gz * fw[2];
            if (gx * gx + gz * gz > 0.0004f) {
                int sg = dot >= 0 ? 1 : -1;
                g_nc_votes++;
                if (sg != g_nc_sign) { plog("noclip: forward is %s the facing row", sg > 0 ? "along" : "against"); g_nc_sign = sg; }
            }
        }
        fw[0] *= (float)g_nc_sign; fw[2] *= (float)g_nc_sign;
        rt[0] = fw[2]; rt[1] = 0; rt[2] = -fw[0];
        if (kw) { v[0] += fw[0]; v[2] += fw[2]; }
        if (ks) { v[0] -= fw[0]; v[2] -= fw[2]; }
        if (kd) { v[0] += rt[0]; v[2] += rt[2]; }
        if (ka) { v[0] -= rt[0]; v[2] -= rt[2]; }
        if (key_dn(VK_SPACE)) v[1] += 1;
        if (key_dn('C')) v[1] -= 1;
        sp = key_dn(VK_SHIFT) ? 24.0f : 8.0f;
        len = (float)sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (len > 1e-4f) { g_nc_pos[0] += v[0] / len * sp * dt; g_nc_pos[1] += v[1] / len * sp * dt; g_nc_pos[2] += v[2] / len * sp * dt; }
    }
    d[0] = g_nc_pos[0] - cur[0]; d[1] = g_nc_pos[1] - cur[1]; d[2] = g_nc_pos[2] - cur[2];
    nc_shift(actor, 0x800, cur, d);                     /* includes +0x34 */
    nc_shift(rd(actor + 0x170), 0x800, cur, d);         /* motion model */
    m[0] = g_nc_pos[0]; m[1] = g_nc_pos[1]; m[2] = g_nc_pos[2];
    mp[0] = g_nc_pos[0]; mp[1] = g_nc_pos[1]; mp[2] = g_nc_pos[2];
    if ((cf = cheat_flags()) && !(*cf & CHEAT_INVULNERABLE)) InterlockedOr((volatile LONG *)cf, (LONG)CHEAT_INVULNERABLE);
}
static void toggle_noclip(void)
{
    DWORD *cf = cheat_flags();
    LONG v = !g_noclip;
    if (v) { g_nc_had_god = cf && (*cf & CHEAT_INVULNERABLE); g_nc_off_ms = 0; g_nc_init = 0; }
    else g_nc_off_ms = GetTickCount();
    InterlockedExchange(&g_noclip, v);
    say("noclip %s", v ? "ON (W/A/S/D move, Space up, C down, Shift fast; god mode while flying)" : "OFF (god mode ends in 3 s)");
    plog("noclip %s", v ? "on" : "off");
}
static void game_thread_tick(void)
{
    static DWORD last;
    DWORD now = GetTickCount();
    do_teleport();
    keys_collect();
    coop_tick(1);
    if (now - last >= 250) { last = now; ensure_netlist(); }
}
static void key_pressed(int f)          /* 5 = F5, 6 = F6 */
{
    static DWORD last[16];
    DWORD now = GetTickCount();
    if (f < 0 || f > 15 || now - last[f] < 300) return;   /* three key sources: one press */
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) return;    /* Ctrl+F5/F6 are other hotkeys */
    last[f] = now;
    plog("hotkey F%d", f);
    if (f == 5) tp_request(1);
    else { g_tp_arg[0] = 2.0f; tp_request(2); }
}

static void check_screen_fx(void)
{
    fix_local_player();
    if (g_first_spawn) {
        static int dumped;
        DWORD el = GetTickCount() - g_first_spawn;
        if (dumped == 0 && el > 20000) { dumped = 1; dump_npcs("20 s after spawn"); }
        else if (dumped == 1 && el > 90000) { dumped = 2; dump_npcs("90 s after spawn"); }
    }
    {
    static DWORD last, since, last_sig;
    static int logged;
    DWORD now = GetTickCount(), mis, me, ctrl, fn, cam, fx, sig;
    if (now - last < 1000) return;
    last = now;
    if (rd(VA_GAME_TYPE) != 4 || !(mis = rd(0x7BE7E0)) || !(me = rd(mis + 0x4F8)) || !(ctrl = rd(me + 0x16C))) return;
    fn = rd(rd(ctrl) + 0x2C);
    if (fn < 0x401000 || fn > 0x640000) return;
    cam = ((getcam_t)(DWORD_PTR)fn)(ctrl, 0);
    if (!cam || !mem_ok(cam + 0xBC, 4) || !(fx = rd(cam + 0xBC)) || !mem_ok(fx, 0x28)) return;
    sig = rd(fx + 8) ^ (rd(fx + 0x24) & 0xFFFFFF) ^ rd(fx + 0x1C);
    if (sig != last_sig || logged < 3) {
        float *f = (float *)(DWORD_PTR)fx;
        plog("screen fx (camera %08lX): colour %08lX, c %.2f, rate %.2f, 14 %.2f, time %.2f, mode %lu, active %u, 25 %u, lock %u",
             cam, rd(fx + 8), f[3], f[4], f[5], f[6], rd(fx + 0x1C), *(BYTE *)(fx + 0x24), *(BYTE *)(fx + 0x25), *(BYTE *)(fx + 0x26));
        last_sig = sig; logged++;
    }
    if (*(BYTE *)(fx + 0x24)) {
        if (!since) since = now;
        else if (now - since > 8000) {
            plog("screen fx active for 8 s in co-op - cleared");
            *(DWORD *)(fx + 0x0C) = 0; *(DWORD *)(fx + 0x14) = 0; *(DWORD *)(fx + 0x1C) = 0;
            *(BYTE *)(fx + 0x24) = 0; *(BYTE *)(fx + 0x25) = 0; *(BYTE *)(fx + 0x26) = 0;
            since = 0;
        }
    } else since = 0;
    }
}

/* AI aim FUN_00477BB0 (edi actor): reads the current weapon [actor+0x174+cur*4] (or +0x178) and
 * its muzzle offset +0xCC..+0xD4 with no check. Campaign NPCs in co-op had no weapon there
 * (host and client crashed together at 0x477BF5, cStatePathFollow, entering the trenches). Give
 * the aim code a zeroed stand-in: offset 0 takes its plain-aim branch (FUN_004779A0). */
static DWORD g_zero_weapon[0x100];
static void npc_line(const char *why, DWORD a)
{
    DWORD rec = rd(a + 0x134), j, pp = rd(a + 0x44);
    char nm[64], ctl[64], w[4][40], base[40];
    float f[3] = { 0, 0, 0 };
    nm[0] = base[0] = 0;
    for (j = 2; j <= 8 && rec && strlen(nm) < 2; j++) printable_str(rd(rec + j * 4), nm, sizeof(nm));
    for (j = 0; j < 4; j++) { w[j][0] = 0; if (rec) printable_str(rd(rec + 0x50 + j * 4), w[j], sizeof(w[j])); }
    if (rec) printable_str(rd(rec + 0x6C), base, sizeof(base));
    if (pp && mem_ok(pp, 12)) memcpy(f, (void *)(DWORD_PTR)pp, 12);
    plog("%s %08lX \"%s\" base %s ctrl %s state %ld health %ld weapons %08lX %08lX %08lX %08lX cur %ld rec [%s|%s|%s|%s] pos (%.0f %.0f %.0f) b200 %u b1B0 %u b126 %u",
         why, a, nm, base, class_of(rd(a + 0x16C), ctl, sizeof(ctl)) ? ctl : "none", (LONG)rd(a + 0x11C),
         (LONG)rd(a + 0x1A8), rd(a + 0x174), rd(a + 0x178), rd(a + 0x17C), rd(a + 0x180), (LONG)rd(a + 0x188),
         w[0], w[1], w[2], w[3], f[0], f[1], f[2], *(BYTE *)(DWORD_PTR)(a + 0x200), *(BYTE *)(DWORD_PTR)(a + 0x1B0),
         *(BYTE *)(DWORD_PTR)(a + 0x126));
}
static void __cdecl note_no_weapon(DWORD actor)
{
    static DWORD seen[32]; static int ns;
    int i;
    for (i = 0; i < ns && seen[i] != actor; i++) ;
    if (i < ns) return;
    if (ns < 32) seen[ns++] = actor;
    npc_line("AI aim with no weapon (stand-in used):", actor);
}
static __declspec(naked) void aim_weapon_guard(void)   /* 0x477BD2: esi weapon, edi actor */
{
    __asm {
        test esi, esi
        jnz ok
        pushad
        push edi
        call note_no_weapon
        add esp, 4
        popad
        mov esi, offset g_zero_weapon
    ok:
        push ebx
        mov ebx, dword ptr [edi+44h]
        push ebx
        push ecx
        push 477BD8h
        ret
    }
}
/* one-time dump of the type-7 characters, 20 s after the first co-op player spawn */
static void dump_npcs(const char *when)
{
    DWORD mis = rd(0x7BE7E0), l3 = rd(mis + 0x9C), n = rd(mis + 0x64), i;
    if (!mis || !l3) return;
    plog("characters %s: %lu type-7 actors", when, n);
    for (i = 0; i < n && i < 140; i++) {
        char tag[16];
        sprintf(tag, "  #%lu", i);
        npc_line(tag, rd(l3 + i * 4));
    }
    /* raw comparison: players #0/#1 (bodies visible) vs campaign characters (bodies invisible) */
    for (i = 0; i < n && i < 14; i++) {
        DWORD a = rd(l3 + i * 4), sh, o;
        if (i >= 2 && i != 8 && i != 9 && i != 12) continue;
        if (!a || !mem_ok(a, 0x400)) continue;
        sh = rd(a + 0x114);
        plog("  raw #%lu actor %08lX shape(+114) %08lX base(+138) %08lX", i, a, sh, rd(a + 0x138));
        for (o = 0; o < 0x400; o += 32)
            plog("    a+%03lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX", o,
                 rd(a+o), rd(a+o+4), rd(a+o+8), rd(a+o+12), rd(a+o+16), rd(a+o+20), rd(a+o+24), rd(a+o+28));
        if (sh && mem_ok(sh, 0x100))
            for (o = 0; o < 0x100; o += 32)
                plog("    s+%03lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX", o,
                     rd(sh+o), rd(sh+o+4), rd(sh+o+8), rd(sh+o+12), rd(sh+o+16), rd(sh+o+20), rd(sh+o+24), rd(sh+o+28));
    }
}

/* trace: FUN_004D9370 (play a script sound / dialogue line: arg1 sound system, arg2 name,
 * arg3 emitter actor, arg5 end callback). Logs the request and what it returned, to see why
 * dialogue is silent in co-op. */
static DWORD g_snd_ret, g_snd_name, g_snd_emit;
static volatile LONG g_snd_n;
static void pos_str(DWORD actor, char *out)
{
    DWORD p = actor ? rd(actor + 0x44) : 0;
    float f[3];
    if (!p || !mem_ok(p, 12)) { strcpy(out, "?"); return; }
    memcpy(f, (void *)(DWORD_PTR)p, 12);
    sprintf(out, "(%.0f %.0f %.0f)", f[0], f[1], f[2]);
}
/* In co-op the dialogue streams start ("playing 1") but are not heard: the stream is 3D at the
 * speaker's position (FUN_004D9370 passes [arg3+0x44]). Script dialogue (callers in the script
 * elements 0x4CE000..0x4CF000) is played at this copy's own player instead, like a radio. */
static DWORD __cdecl note_snd_pre(DWORD ret, DWORD ss, DWORD name, DWORD emit, DWORD cb)
{
    char nm[80], cl[64], pe[48], pp[48];
    DWORD mis = rd(0x7BE7E0), me = mis ? rd(mis + 0x4F8) : 0, use = emit;
    int redirect = rd(VA_GAME_TYPE) == 4 && ret >= 0x4CE000 && ret < 0x4CF000 && me && emit && emit != me;
    if (redirect) use = me;
    g_snd_name = name; g_snd_emit = emit;
    if (g_snd_n > 300) return use;
    if ((LONG)name > 0 && printable_str(name, nm, sizeof(nm))) ; else sprintf(nm, "#%ld", (LONG)name);
    pos_str(emit, pe); pos_str(me, pp);
    plog("play sound \"%s\" from 0x%08lX: emitter %s %08lX %s%s, my player %s%s, callback %08lX, muted %u, stream %08lX",
         nm, ret, emit && class_of(emit, cl, sizeof(cl)) ? cl : "-", emit, pe,
         emit && emit == me ? " (= my player)" : "", pp, redirect ? " -> played at my player" : "", cb,
         (BYTE)rd(ss + 0x524), rd(ss + 0x4DC));
    return use;
}
static void __cdecl note_snd_post(DWORD result)
{
    DWORD ss = rd(0x7BE7E8);
    if (InterlockedIncrement(&g_snd_n) > 300) return;
    plog("  -> returned %08lX, stream %08lX \"%s\" playing %u, deferred queue %lu",
         result, rd(ss + 0x4DC), "", (BYTE)rd(ss + 0x4F4), rd(ss + 0x500));
}
static __declspec(naked) void snd_post(void)
{
    __asm {
        push eax
        pushad
        push eax
        call note_snd_post
        add esp, 4
        popad
        mov eax, g_snd_ret
        xchg eax, dword ptr [esp]
        ret
    }
}
static __declspec(naked) void snd_trace(void)          /* 0x4D9370 */
{
    __asm {
        pushad
        push dword ptr [esp+34h]
        push dword ptr [esp+30h]
        push dword ptr [esp+30h]
        push dword ptr [esp+30h]
        push dword ptr [esp+30h]
        call note_snd_pre
        add esp, 14h
        mov dword ptr [esp+2Ch], eax
        popad
        mov eax, dword ptr [esp]
        mov g_snd_ret, eax
        mov dword ptr [esp], offset snd_post
        sub esp, 44h
        fld dword ptr ds:[68863Ch]
        push 4D9379h
        ret
    }
}

/* HUD message queue FUN_00419CE0 (esi = player view + 0x104, ret 18h). Fifteen call sites take
 * the view as [controller+0x94], which is NULL for a remote player in a network game (client
 * crash at 0x419CE0 from cRadioMessageElement 0x4CEDE4 reading 0xEDC). With no view: callers in
 * the mission script elements (0x4C0000..0x4D2000) get this copy's own player view
 * (mission+0x520) so both players see the dialogue text; others (pickups etc. of the remote
 * player) are dropped. */
static DWORD __cdecl hud_msg_fix(DWORD esi, DWORD caller)
{
    static DWORD seen[16]; static int nseen;
    DWORD mis = rd(0x7BE7E0), view = 0, i;
    if (caller >= 0x4C0000 && caller < 0x4D2000 && mis) view = rd(mis + 0x520);
    for (i = 0; i < (DWORD)nseen && seen[i] != caller; i++) ;
    if (i == (DWORD)nseen && nseen < 16) {
        seen[nseen++] = caller;
        plog("HUD message with no player view (esi %08lX) from 0x%08lX: %s", esi, caller,
             view ? "sent to this copy's player" : "dropped");
    }
    return view ? view + 0x104 : 0;
}
static __declspec(naked) void hud_msg_guard(void)      /* 0x419CE0 */
{
    __asm {
        cmp esi, 10000h
        jb bad
    ok:
        mov eax, dword ptr [esi+0DD8h]
        push 419CE6h
        ret
    bad:
        push ecx
        push edx
        push dword ptr [esp+8]
        push esi
        call hud_msg_fix
        add esp, 8
        pop edx
        pop ecx
        test eax, eax
        jz drop
        mov esi, eax
        jmp ok
    drop:
        ret 18h
    }
}

/* trace: dialogue sounds (FUN_004d9a80: param_2 = sound name from the script record) - voices
 * are silent in the co-op level while subtitles show; this shows what the game asks for. */
static void __cdecl note_speech(DWORD name, DWORD caller)
{
    static volatile LONG n;
    DWORD ss = rd(0x7BE7E8), mis = rd(0x7BE7E0);
    if (InterlockedIncrement(&n) > 200) return;
    /* sound system +0x504 queued positional sounds, +0x508 mixer on, +0x524 muted; mission
     * +0x4F8 (speech listener count?) */
    plog("speech/sound request %s%.60s%s from 0x%08lX (queue %lu, mixer %lu, muted %lu, mission+4F8 %lu)",
         (name > 0x10000 && mem_ok(name, 1)) ? "\"" : "",
         (name > 0x10000 && mem_ok(name, 64)) ? (const char *)name : "?",
         (name > 0x10000 && mem_ok(name, 64)) ? "\"" : "", caller,
         rd(ss + 0x504), rd(ss + 0x508) & 0xFF, rd(ss + 0x524) & 0xFF, rd(mis + 0x4F8));
}
static __declspec(naked) void speech_trace(void)        /* 0x4D9A80 */
{
    __asm {
        pushad
        push dword ptr [esp+20h]
        push dword ptr [esp+2Ch]
        call note_speech
        add esp, 8
        popad
        sub esp, 3Ch
        fld dword ptr ds:[68863Ch]
        push 4D9A89h
        ret
    }
}

/* ------------------------------------------------------------------------------------------ */
/* diagnostics: object names, crash report, script trace, state snapshots                     */
/* ------------------------------------------------------------------------------------------ */
static int g_trace = 1, g_snapshot_secs = 5, g_netlist_test = 0;
static int __cdecl reorder_netlist(DWORD mis);
static void install_jmp(DWORD va, const BYTE *old, int n, void *stub, const char *why);
static volatile LONG g_steps, g_step_lines;

/* MSVC RTTI: vtable[-1] = complete object locator, +0xC type descriptor, +8 ".?AVname@@" */
static int class_of(DWORD obj, char *out, int cap)
{
    DWORD vt, col, td;
    const char *s;
    int i = 0;
    out[0] = 0;
    if (!read_u32(obj, &vt) || vt < 0x401000 || vt > 0x800000) return 0;
    if (!read_u32(vt - 4, &col) || col < 0x401000 || col > 0x800000) return 0;
    if (!read_u32(col + 0xC, &td) || td < 0x401000 || td > 0x800000 || !mem_ok(td + 8, 64)) return 0;
    s = (const char *)(td + 8);
    if (s[0] != '.' || s[1] != '?' || s[2] != 'A') return 0;
    s += 4;
    while (*s && i < cap - 1 && !(s[0] == '@' && s[1] == '@')) out[i++] = *s++;
    out[i] = 0;
    return i > 0;
}

static int printable_str(DWORD p, char *out, int cap)
{
    int i;
    if (p < 0x10000 || !mem_ok(p, 2)) return 0;
    for (i = 0; i < cap - 1; i++) {
        unsigned char c;
        if (((p + i) & 0xFFF) == 0 && !mem_ok(p + i, 1)) break;
        c = *(unsigned char *)(p + i);
        if (!c) break;
        if (c < 32 || c > 126) return 0;
        out[i] = (char)c;
    }
    out[i] = 0;
    return i >= 2;
}

/* "ClassName", "\"text\"", "-> 0x...", "code", "" */
static void describe(DWORD v, char *out, int cap)
{
    char tmp[96];
    DWORD d;
    out[0] = 0;
    if (v >= 0x401000 && v < 0x686000) { _snprintf(out, cap, "exe code/rdata"); return; }
    if (class_of(v, tmp, sizeof(tmp))) { _snprintf(out, cap, "obj %s", tmp); return; }
    if (printable_str(v, tmp, 48)) { _snprintf(out, cap, "\"%s\"", tmp); return; }
    if (read_u32(v, &d)) {
        if (class_of(d, tmp, sizeof(tmp))) _snprintf(out, cap, "-> obj %s", tmp);
        else _snprintf(out, cap, "-> %08lX", d);
    }
    out[cap - 1] = 0;
}

static void module_of(DWORD va, char *out, int cap)
{
    HMODULE m = NULL;
    char path[MAX_PATH], *b;
    out[0] = 0;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(DWORD_PTR)va, &m) || !m) return;
    GetModuleFileNameA(m, path, MAX_PATH);
    b = strrchr(path, '\\');
    _snprintf(out, cap, "%s+0x%lX", b ? b + 1 : path, va - (DWORD)(DWORD_PTR)m);
    out[cap - 1] = 0;
}

static int looks_like_return(DWORD v)
{
    BYTE *p = (BYTE *)(DWORD_PTR)v;
    if (v < 0x401006 || v >= 0x686000 || !mem_ok(v - 7, 7)) return 0;
    return p[-5] == 0xE8 || p[-2] == 0xFF || p[-3] == 0xFF || p[-6] == 0xFF || p[-7] == 0xFF;
}

static HMODULE g_self;
static volatile LONG g_crash_reports;

static LONG CALLBACK crash_veh(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    CONTEXT *c = ep->ContextRecord;
    DWORD code = er->ExceptionCode, eip = c->Eip, i, n;
    char d[128], mod[96];
    HMODULE m = NULL;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_STACK_OVERFLOW && code != 0xC0000409 && code != EXCEPTION_ARRAY_BOUNDS_EXCEEDED)
        return EXCEPTION_CONTINUE_SEARCH;
    /* the proxy's own guarded reads */
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(DWORD_PTR)eip, &m) && m == g_self)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_crash_reports) > 6) return EXCEPTION_CONTINUE_SEARCH;
    module_of(eip, mod, sizeof(mod));
    plog("=================== CRASH REPORT (first chance; the game may still handle it) ===================");
    if (code == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        plog("exception %08lX at 0x%08lX (%s), %s address 0x%08lX, thread %lu", code, eip, mod,
             er->ExceptionInformation[0] == 0 ? "reading" : er->ExceptionInformation[0] == 1 ? "writing" : "executing",
             (DWORD)er->ExceptionInformation[1], GetCurrentThreadId());
    else
        plog("exception %08lX at 0x%08lX (%s), thread %lu", code, eip, mod, GetCurrentThreadId());
    plog("game type %lu, boot mode %lu, mission 0x%08lX (+51C 0x%08lX, +520 0x%08lX), script steps %ld",
         rd(VA_GAME_TYPE), rd(VA_BOOT_MODE), rd(0x7BE7E0), rd(rd(0x7BE7E0) + 0x51C), rd(rd(0x7BE7E0) + 0x520), g_steps);
    {
        const char *rn[8] = { "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp" };
        DWORD rv[8];
        rv[0] = c->Eax; rv[1] = c->Ebx; rv[2] = c->Ecx; rv[3] = c->Edx;
        rv[4] = c->Esi; rv[5] = c->Edi; rv[6] = c->Ebp; rv[7] = c->Esp;
        for (i = 0; i < 8; i++) {
            describe(rv[i], d, sizeof(d));
            plog("  %s=%08lX %s", rn[i], rv[i], d);
        }
    }
    if (mem_ok(eip, 16)) {
        char hex[64], *q = hex;
        for (i = 0; i < 16; i++) q += sprintf(q, "%02x ", ((BYTE *)(DWORD_PTR)eip)[i]);
        plog("  code at eip: %s", hex);
    }
    plog("  stack (return addresses into the exe, then the first dwords):");
    for (i = 0, n = 0; i < 1024 && n < 24; i++) {
        DWORD a = c->Esp + i * 4, v;
        if (!read_u32(a, &v)) break;
        if (looks_like_return(v)) { plog("    [esp+%03lX] %08lX", i * 4, v); n++; }
    }
    for (i = 0; i < 12; i++) {
        DWORD v;
        if (!read_u32(c->Esp + i * 4, &v)) break;
        describe(v, d, sizeof(d));
        plog("    esp+%02lX: %08lX %s", i * 4, v, d);
    }
    plog("=================================================================================================");
    return EXCEPTION_CONTINUE_SEARCH;
}

/* Script runner FUN_004cff10 (esi = script instance: [esi] script record, [esi+4] current element,
 * [esi+8] name of the next element). 0x4CFF82 calls the element's update (vtable slot 1) every
 * frame until it is done. Log each element the first time a script reaches it: class (RTTI),
 * descriptor record type ([elem+0xC]+0) and the strings in the record (names of objectives,
 * actors, triggers, sounds, variables). The logs of the host and the client can then be compared
 * (tools\coop_logdiff.py) to see where mission scripts go apart. */
#define STEP_SLOTS 1024
static DWORD g_step_script[STEP_SLOTS], g_step_elem[STEP_SLOTS];
static DWORD g_step_since[STEP_SLOTS];

static void __cdecl note_step(DWORD elem, DWORD script)
{
    DWORD h = (script >> 3) & (STEP_SLOTS - 1), k, rec, type = 0, first;
    char cls[64], sname[64] = "?", line[1400], *q, s[64];
    int i, nstr = 0;
    for (k = 0; k < STEP_SLOTS; k++, h = (h + 1) & (STEP_SLOTS - 1)) {
        if (g_step_script[h] == script || g_step_script[h] == 0) break;
    }
    if (k == STEP_SLOTS) h = (script >> 3) & (STEP_SLOTS - 1);
    ensure_netlist();
    if (g_step_script[h] == script && g_step_elem[h] == elem) {
        /* cPlaySoundElement (vtable 0x682040) with "wait until finished": +0x14 started,
         * +0xC set by the end callback 0x4CEB80. If the sound never ends (it never played),
         * the mission script waited forever. Give up after 20 s. */
        if (rd(elem) == 0x682040 && (rd(elem + 0x14) & 0xFF) && !(rd(elem + 0xC) & 0xFF) &&
            GetTickCount() - g_step_since[h] > 20000) {
            DWORD rec = rd(elem + 0x10);
            char snd[64] = "?";
            printable_str(rd(rec + 0x38), snd, sizeof(snd));
            *(BYTE *)(DWORD_PTR)(elem + 0xC) = 1;
            plog("script sound \"%s\" did not finish in 20 s - step marked done", snd);
        }
        return;
    }
    g_step_script[h] = script;
    g_step_elem[h] = elem;
    g_step_since[h] = GetTickCount();
    InterlockedIncrement(&g_steps);
    if (InterlockedIncrement(&g_step_lines) > 20000) return;
    if (!class_of(elem, cls, sizeof(cls))) strcpy(cls, "?");
    rec = rd(elem + 0xC);
    read_u32(rec, &type);
    first = rd(rd(script) + 0xC);
    printable_str(first, sname, sizeof(sname));
    q = line + _snprintf(line, 200, "script [%s] step %s (record type 0x%lX)", sname, cls, type);
    for (i = 1; i < 48 && nstr < 8 && rec; i++) {
        DWORD v = rd(rec + i * 4);
        if (v && printable_str(v, s, sizeof(s))) {
            q += _snprintf(q, line + sizeof(line) - 80 - q, " +%X=\"%s\"", i * 4, s);
            nstr++;
        }
    }
    if (strstr(cls, "Objective") || strstr(cls, "Variable") || strstr(cls, "Checkpoint") ||
        strstr(cls, "Countdown") || strstr(cls, "Wait")) {
        q += sprintf(q, " |");
        for (i = 1; i <= 10; i++) q += sprintf(q, " %lX", rd(rec + i * 4));
    }
    plog("%s", line);
}

/* FUN_004cff10 0x4CFF67: a script is skipped while its owner actor ([script+0x18]) has
 * +0x11C >= 1. On a co-op level the scripts are owned by "Player" (and the MP spawn never clears
 * that campaign state), so every mission script stayed frozen: black screen (the intro fade-in is a
 * script step), no dialogue, no progress. In network co-op ignore the check for the 8 player actors;
 * scripts owned by NPCs still stop when their NPC dies. */
/* The co-op .des adds 7 clones of the player record (Player001..Player007, network slots 1..7);
 * each clone got its own copy of every script the level gives the player, so player scripts ran
 * 8 times (L01_b: 8 smoke-stack particle loops, ~10 fps on both copies). Only the level's own
 * player actor runs them: 1 = run whatever its state, 2 = a clone's copy, never run, 0 = stock. */
static int is_clone_name(const char *nm)
{
    return strlen(nm) == 9 && !_strnicmp(nm, "Player", 6) && isdigit((unsigned char)nm[6]) &&
           isdigit((unsigned char)nm[7]) && isdigit((unsigned char)nm[8]) && strcmp(nm + 6, "000");
}
static DWORD __cdecl coop_player_owner(DWORD actor)
{
    static DWORD c_mis, c_act[64], c_v[64], c_next, logged[8];
    DWORD mis = *(volatile DWORD *)0x7BE7E0, l3, n, j, v = 0;
    if (!g_coop_level || *(volatile DWORD *)VA_GAME_TYPE != 4 || !mis) return 0;
    if (mis != c_mis) { memset(c_act, 0, sizeof(c_act)); c_mis = mis; }
    for (j = 0; j < 64; j++) if (c_act[j] == actor) return c_v[j];
    l3 = rd(mis + 0x9C); n = rd(mis + 0x64);
    if (!l3) return 0;
    for (j = 0; j < n && j < 8; j++)
        if (rd(l3 + j * 4) == actor) {
            DWORD rec = rd(actor + 0x134), q;
            char nm[64];
            nm[0] = 0;
            for (q = 2; q <= 8 && rec && strlen(nm) < 2; q++) printable_str(rd(rec + q * 4), nm, sizeof(nm));
            /* each copy runs exactly one set of player scripts: the one owned by its own player
             * (host: "Player", client: its clone). A client's own player is a clone, so freezing
             * every clone stopped its per-player scripts (own lasgun invisible after a pickup). */
            v = actor == *(DWORD *)(DWORD_PTR)(mis + 0x4F8) ? 1 : 2;
            (void)is_clone_name;
            if (logged[j] != actor) {
                logged[j] = actor;
                plog("scripts owned by player actor %lu \"%s\": %s", j, nm,
                     v == 2 ? "another player's copies - never run here" : "this copy's own player - run in any state");
            }
            break;
        }
    c_act[c_next] = actor; c_v[c_next] = v; c_next = (c_next + 1) & 63;
    return v;
}
static __declspec(naked) void script_owner_check(void)  /* 0x4CFF67: eax owner, esi script */
{
    __asm {
        push eax
        push ecx
        push edx
        push eax
        call coop_player_owner
        add esp, 4
        cmp eax, 1
        pop edx
        pop ecx
        pop eax
        je run
        ja frozen
        cmp dword ptr [eax+11Ch], 1
        jge frozen
    run:
        push 4CFF74h
        ret
    frozen:
        push 4D002Bh
        ret
    }
}

static __declspec(naked) void step_trace(void)          /* 0x4CFF82: ecx element, esi script */
{
    __asm {
        pushad
        push esi
        push ecx
        call note_step
        add esp, 8
        popad
        mov eax, dword ptr [ecx]
        push esi
        call dword ptr [eax+4]
        push 4CFF88h
        ret
    }
}

/* every g_snapshot_secs: a line both copies write, to compare state over time */
/* mission lists: count at +0x58+4k, array at +0x90+4k (k = 0..14) */
static void dump_mission_lists(DWORD mis)
{
    DWORD k, i;
    char d[96], c[96], r[64];
    for (k = 0; k < 15; k++) {
        DWORD n = rd(mis + 0x58 + k * 4), arr = rd(mis + 0x90 + k * 4), first = rd(arr);
        plog("list %lu (+0x%lX/+0x%lX): %lu entries, first %s", k, 0x58 + k * 4, 0x90 + k * 4, n,
             class_of(first, d, sizeof(d)) ? d : "?");
        if (k == 13) {
            DWORD bad = 0, nog = 0, offs[4] = { 0, 0, 0, 0 }, no = 0, o2;
            for (i = 0; i < n && i < 4096; i++) {
                DWORD o = rd(arr + i * 4), off = netidx_offset(o), m;
                if (!off) { nog++; continue; }
                if ((rd(o + off) & 0xFFFF) != i) {
                    if (bad < 6) plog("  net entry %lu %s caches %lu at +%lX", i, class_of(o, d, sizeof(d)) ? d : "?",
                                      rd(o + off) & 0xFFFF, off);
                    bad++;
                }
                for (m = 0; m < no && offs[m] != off; m++) ;
                if (m == no && no < 4) offs[no++] = off;
            }
            o2 = rd(arr);
            {   /* where else is entry 0 / the last entry listed? */
                DWORD pick[2], q, kk, ii;
                pick[0] = o2; pick[1] = rd(arr + (n ? n - 1 : 0) * 4);
                for (q = 0; q < 2; q++)
                    for (kk = 0; kk < 15; kk++) {
                        DWORD nn = rd(mis + 0x58 + kk * 4), aa = rd(mis + 0x90 + kk * 4);
                        if (nn > 8192 || !mem_ok(aa, nn * 4)) continue;
                        for (ii = 0; ii < nn; ii++)
                            if (((DWORD *)(DWORD_PTR)aa)[ii] == pick[q])
                                plog("  net entry %s (caches %lu) is list %lu [%lu]", q ? "last" : "0",
                                     rd(pick[q] + netidx_offset(pick[q])) & 0xFFFF, kk, ii);
                    }
            }
            plog("  network list check: %lu without index getter, %lu with cached index != position, offsets %lX %lX %lX %lX, "
                 "entry 0 is %s", nog, bad, offs[0], offs[1], offs[2], offs[3], class_of(o2, d, sizeof(d)) ? d : "?");
        }
        if (k == 3 || k == 13) {
            for (i = 0; i < n && i < 12; i++) {
                DWORD o = rd(arr + i * 4), rec = rd(o + 0x134), j;
                r[0] = 0;
                for (j = 1; j <= 4 && rec && !r[0]; j++) printable_str(rd(rec + j * 4), r, sizeof(r));
                plog("  [%lu] %08lX %s rec %08lX \"%s\" ctrl %s", i, o, class_of(o, d, sizeof(d)) ? d : "?", rec, r,
                     class_of(rd(o + 0x16C), c, sizeof(c)) ? c : "none");
            }
        }
    }
}

/* script manager [0x7BE7D4]: +8 count, +0xC array of script instances (see FUN_004cff10:
 * [s] record, [s+4] current element, [s+8] next name, byte [s+0x14] stop flag, [s+0x18] owner
 * actor; the runner skips the script while owner+0x11C >= 1, i.e. the owner is dead) */
static void dump_scripts(int full)
{
    DWORD mgr = rd(0x7BE7D4), n = rd(mgr + 8), arr = rd(mgr + 0xC), i, frozen = 0, idle = 0;
    char nm[64], cls[64], oc[64], on[64];
    if (!mgr || n > 4096) return;
    for (i = 0; i < n; i++) {
        DWORD sc = rd(arr + i * 4), own = rd(sc + 0x18), el = rd(sc + 4);
        LONG dead = (LONG)rd(own + 0x11C);
        if (own && dead >= 1) frozen++;
        if (!el) idle++;
        if (full && i < 60) {
            DWORD rec = rd(own + 0x134), mis = rd(0x7BE7E0), l3 = rd(mis + 0x9C), l3n = rd(mis + 0x64), j, idx = 0xFFFF;
            char ctl[64];
            nm[0] = on[0] = 0;
            printable_str(rd(rd(sc) + 0xC), nm, sizeof(nm));
            for (j = 2; j <= 8 && rec && strlen(on) < 2; j++) printable_str(rd(rec + j * 4), on, sizeof(on));
            for (j = 0; j < l3n && j < 512; j++) if (rd(l3 + j * 4) == own) { idx = j; break; }
            plog("  script %lu [%s] at %s, owner %s %08lX \"%s\" type-7 #%ld ctrl %s dead-state %ld%s", i, nm,
                 el ? (class_of(el, cls, sizeof(cls)) ? cls : "?") : "(none)",
                 own ? (class_of(own, oc, sizeof(oc)) ? oc : "?") : "none", own, on, idx == 0xFFFF ? -1L : (LONG)idx,
                 class_of(rd(own + 0x16C), ctl, sizeof(ctl)) ? ctl : "none", dead,
                 (own && dead >= 1) ? " -> FROZEN" : "");
        }
    }
    plog("scripts: %lu running, %lu frozen (owner dead), %lu between steps", n, frozen, idle);
}

static DWORD WINAPI snapshot_thread(LPVOID unused)
{
    DWORD last_mis = 0, last_steps = 0;
    (void)unused;
    for (;;) {
        DWORD mis, ng = 0x6A1A48, cam, i;
        char counts[200], *q = counts, msgs[300], *m = msgs, d[96];
        Sleep(g_snapshot_secs * 1000);
        mis = rd(0x7BE7E0);
        if (mis != last_mis) {
            plog("state: mission controller 0x%08lX -> 0x%08lX (%s)", last_mis, mis,
                 class_of(mis, d, sizeof(d)) ? d : "none");
            last_mis = mis;
            if (mis) dump_mission_lists(mis);
            if (mis && g_netlist_test) { reorder_netlist(mis); dump_mission_lists(mis); }   /* test only */
        }
        if (!mis) continue;
        for (i = 0x58; i <= 0x90; i += 4) q += sprintf(q, "%lu ", rd(mis + i));
        msgs[0] = 0;
        for (i = 0; i < 25; i++)
            if (g_msg_count[i]) m += sprintf(m, "%lu:%ld ", i, g_msg_count[i]);
        cam = rd(rd(0x7049E4) + 0xC);
        {
            float x = 0, y = 0, z = 0;
            if (mem_ok(cam + 0x30, 12)) { x = *(float *)(cam + 0x30); y = *(float *)(cam + 0x34); z = *(float *)(cam + 0x38); }
            plog("state: gt %lu, net me 0x%lX host 0x%lX present 0x%lX, view +51C %08lX +520 %08lX, camera (%.0f %.0f %.0f), "
                 "script steps %ld (+%ld), lists [%s], net msgs recv {%s}",
                 rd(VA_GAME_TYPE), rd(ng + 0x26B0), rd(ng + 0x26B4), rd(ng + 0x269C), rd(mis + 0x51C), rd(mis + 0x520),
                 x, y, z, g_steps, g_steps - (LONG)last_steps, counts, msgs);
        }
        {
            static DWORD last_n = 0xFFFFFFFF, tick;
            DWORD sn = rd(rd(0x7BE7D4) + 8);
            dump_scripts(sn != last_n || (++tick % 6) == 0);
            last_n = sn;
        }
        last_steps = (DWORD)g_steps;
    }
}

static void install_diagnostics(void)
{
    static const BYTE st_old[6] = { 0x8B, 0x01, 0x56, 0xFF, 0x50, 0x04 };
    AddVectoredExceptionHandler(1, crash_veh);
    plog("crash reporter installed (vectored handler)");
    install_jmp(0x4CFF82, st_old, 6, (void *)step_trace, "trace: mission script steps");
    if (g_snapshot_secs > 0) CloseHandle(CreateThread(NULL, 0, snapshot_thread, NULL, 0, NULL));
}

typedef VOID (WINAPI *ExitProcess_t)(UINT);
static ExitProcess_t g_real_ExitProcess;
static VOID WINAPI hook_ExitProcess(UINT code)
{
    plog("ExitProcess(%u) called from 0x%08lX", code, (DWORD)(DWORD_PTR)_ReturnAddress());
    g_real_ExitProcess(code);
}

static void install_jmp(DWORD va, const BYTE *old, int n, void *stub, const char *why)
{
    BYTE j[16];
    LONG r = (LONG)(DWORD_PTR)stub - (LONG)(va + 5);
    memset(j, 0x90, sizeof(j));
    j[0] = 0xE9;
    memcpy(j + 1, &r, 4);
    patch_bytes(va, old, j, n, why);
}

static void install_net_trace(void)
{
    static const BYTE drop_old[6] = { 0x85, 0x8E, 0x9C, 0x26, 0x00, 0x00 };
    static const BYTE closep_old[5] = { 0x55, 0x8B, 0x6C, 0x24, 0x08 };
    static const BYTE closea_old[5] = { 0x83, 0xEC, 0x08, 0x53, 0x55 };
    static const BYTE fail_old[8] = { 0x83, 0xEC, 0x18, 0xA1, 0x88, 0xE1, 0x69, 0x00 };
    static const BYTE mig_old[6] = { 0x8B, 0x8A, 0x9C, 0x26, 0x00, 0x00 };
    static const BYTE msg_old[5] = { 0x83, 0xFF, 0x18, 0x73, 0x49 };
    static const BYTE hud_old[7] = { 0x56, 0x8B, 0xB1, 0x1C, 0x05, 0x00, 0x00 };
    install_jmp(0x4FFE40, drop_old, 6, (void *)drop_trace, "trace: drop player");
    install_jmp(0x4FF0B0, closep_old, 5, (void *)close_player_trace, "trace: close player connection");
    install_jmp(0x4FFD70, closea_old, 5, (void *)close_all_trace, "trace: close all connections");
    install_jmp(0x4FE470, fail_old, 8, (void *)conn_failed_trace, "trace: connection-failed event");
    install_jmp(0x4FFCF0, mig_old, 6, (void *)migrate_trace, "trace: host migration");
    install_jmp(0x502A89, msg_old, 5, (void *)msg_trace, "trace: net message dispatch");
    install_jmp(0x44C670, hud_old, 7, (void *)hud_guard, "local player view NULL guard");
    {
        static const BYTE ent_old[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
        static const BYTE clr_old[10] = { 0xC7, 0x86, 0x20, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        static const BYTE clr_new[10] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
        static const BYTE msg_old2[12] = { 0x8B, 0x0D, 0x2C, 0x20, 0x7C, 0x00, 0x8B, 0xBF, 0x20, 0x05, 0x00, 0x00 };
        install_jmp(0x450420, ent_old, 6, (void *)netview_entry, "network local player: clear view at entry, players first in the network list");
        {
            static const BYTE sr_old[8] = { 0x83, 0xEC, 0x2C, 0xA1, 0x88, 0xE1, 0x69, 0x00 };
            static const BYTE sn_old[5] = { 0xA1, 0xE0, 0xE7, 0x7B, 0x00 };
            install_jmp(0x4DD6C0, sr_old, 8, (void *)spawn_req_guard, "spawn request: log + guard");
            install_jmp(0x4DD840, sn_old, 5, (void *)spawn_notify_guard, "spawn notify: log + guard");
            {
                static const BYTE wf_old[9] = { 0x85, 0xC0, 0x75, 0x2A, 0xBF, 0x88, 0xC0, 0x67, 0x00 };
                install_jmp(0x4587AF, wf_old, 9, (void *)weapon_fallback, "spawn weapon: campaign fallback");
            }
            {
                static const BYTE so_old[13] = { 0x83, 0xB8, 0x1C, 0x01, 0x00, 0x00, 0x01, 0x0F, 0x8D, 0xB7, 0x00, 0x00, 0x00 };
                install_jmp(0x4CFF67, so_old, 13, (void *)script_owner_check, "co-op: scripts owned by players keep running");
            }
        }
        patch_bytes(0x4506CA, clr_old, clr_new, 10, "network local player: keep view object");
        install_jmp(0x401F1F, msg_old2, 12, (void *)startmsg_guard, "level-start message NULL guard");
        {
            static const BYTE an_old[7] = { 0xF6, 0xC1, 0x10, 0xD9, 0x44, 0x24, 0x18 };
            install_jmp(0x4112E4, an_old, 7, (void *)anim_guard, "missing animation guard");
        }
        {
            static const BYTE ak_old[6] = { 0x51, 0x53, 0x55, 0x56, 0x8B, 0xF0 };
            install_jmp(0x40F980, ak_old, 6, (void *)anim_key_hook, "separate MP animation sets from campaign ones");
        }
        {
            static const BYTE sk_old[8] = { 0xA1, 0xF8, 0xE7, 0x7B, 0x00, 0x83, 0xF8, 0x04 };
            install_jmp(0x458181, sk_old, 8, (void *)skin_mode_hook, "campaign characters keep campaign skins");
        }
        {
            static const BYTE cs_old[8] = { 0xA1, 0xF8, 0xE7, 0x7B, 0x00, 0x83, 0xC4, 0x08 };
            install_jmp(0x4591EA, cs_old, 8, (void *)char_setup_hook, "campaign characters: single-player setup (weapons, visible)");
        }
        {
            static const BYTE pa_old[5] = { 0x8B, 0xC8, 0x89, 0x46, 0x18 };
            static const BYTE pb_old[5] = { 0x8B, 0xC8, 0x89, 0x46, 0x1C };
            /* Level load 0x44C9EF allocates the particle-system list [0x705BBC] with room for 128
             * (0x204 bytes) and FUN_005D7BE0 appends without a bounds check; armed campaign NPCs
             * add one per laser weapon. Room for 1024. */
            static const BYTE fl_old[5] = { 0x68, 0x04, 0x02, 0x00, 0x00 };
            static const BYTE fl_new[5] = { 0x68, 0x04, 0x10, 0x00, 0x00 };
            static const BYTE fz_old[5] = { 0xB9, 0x81, 0x00, 0x00, 0x00 };
            static const BYTE fz_new[5] = { 0xB9, 0x01, 0x04, 0x00, 0x00 };
            static const BYTE ps_old[10] = { 0x81, 0xFF, 0x2D, 0x01, 0x00, 0x00, 0x72, 0xBB, 0xEB, 0x2A };
            static const BYTE pf_old[2] = { 0x73, 0x51 }, pf_new[2] = { 0x90, 0x90 };
            static const BYTE pr_old[10] = { 0x81, 0xB9, 0x1C, 0x0E, 0x00, 0x00, 0x2C, 0x01, 0x00, 0x00 };
            static const BYTE pr_new[10] = { 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3, 0x90, 0x90, 0x90, 0x90 };
            static const BYTE fx_old[8] = { 0x56, 0x57, 0x8D, 0xB3, 0x80, 0x00, 0x00, 0x00 };
            static const BYTE vb_old[7] = { 0x8B, 0x49, 0x04, 0x8B, 0x44, 0x24, 0x04 };
            install_jmp(0x5E9C10, vb_old, 7, (void *)vb_write_guard, "vertex write: skip when the buffer lock failed");
            static const BYTE fp_old[11] = { 0x8B, 0x1C, 0x82, 0x8B, 0x01, 0x8B, 0xB3, 0x6C, 0x01, 0x00, 0x00 };
            install_jmp(0x4E0A35, fp_old, 11, (void *)fire_pkt_guard, "fire packet: skip unknown shooter");
            static const BYTE qs_old[7] = { 0x8B, 0x4E, 0x34, 0x0F, 0xAF, 0x4E, 0x38 };
            static const BYTE qp_old[5] = { 0x68, 0x00, 0x01, 0x00, 0x00 }, qp_new[5] = { 0x68, 0x00, 0x02, 0x00, 0x00 };
            install_jmp(0x5EABE2, qs_old, 7, (void *)quad_slice_guard, "quad buffer pool: wrap instead of overflow");
            patch_bytes(0x44C835, qp_old, qp_new, 5, "quad buffer pool A: 512 buffers");
            patch_bytes(0x44C881, qp_old, qp_new, 5, "quad buffer pool B: 512 buffers");
            static const BYTE bd_old[12] = { 0x8B, 0x95, 0x6C, 0x01, 0x00, 0x00, 0x8A, 0x82, 0x4D, 0x01, 0x00, 0x00 };
            install_jmp(0x45ABE8, bd_old, 12, (void *)body_draw_hook, "actor draw: MP body test only for MP player controllers");
            static const BYTE vr_old[10] = { 0x8B, 0x44, 0x03, 0x08, 0x8B, 0x08, 0x50, 0xFF, 0x51, 0x08 };
            static const BYTE ir_old[9] = { 0x8B, 0x46, 0x0C, 0x8B, 0x10, 0x50, 0xFF, 0x52, 0x08 };
            install_jmp(0x5EA31A, vr_old, 10, (void *)vb_release_guard, "buffer release: skip freed vertex buffers");
            install_jmp(0x5EA32E, ir_old, 9, (void *)ib_release_guard, "buffer release: skip freed index buffers");
            static const BYTE wp_old[7] = { 0x8B, 0x6C, 0x24, 0x0C, 0x8B, 0x45, 0x44 };
            install_jmp(0x408F52, wp_old, 7, (void *)waypoint_list_guard, "HUD waypoint: skip a NULL marker list");
            install_fire_mode_calls();
            ns_install();
            install_jmp(0x49F0F0, fx_old, 8, (void *)fx_slots_guard, "player effect slots: skip actors without them");
            install_jmp(0x5D8D6E, ps_old, 10, (void *)prim_slot_hook, "render primitives: extra nodes past 300");
            patch_bytes(0x5D8E61, pf_old, pf_new, 2, "render primitives: no 300 limit on create");
            patch_bytes(0x5D8D10, pr_old, pr_new, 10, "render primitives: room query always yes");
            install_jmp(0x4B5D8A, pa_old, 5, (void *)prim_a_hook, "laser beam primitive: share when the table is full");
            install_jmp(0x4B5DBB, pb_old, 5, (void *)prim_b_hook, "laser head primitive: share when the table is full");
            patch_bytes(0x44C9EF, fl_old, fl_new, 5, "particle-system list: room for 1024");
            patch_bytes(0x44CA02, fz_old, fz_new, 5, "particle-system list: clear 1024");
        }
        {
            /* Level load 0x44C815 sizes the animation cache 0x7C2458 (FUN_0040f690): 0x190 clips,
             * 0x40 sets, 0x30. FUN_0040f980 appends without a bounds check; a campaign level plus
             * the MP skins needed 437 clips and overflowed into the set array (host crash at
             * 0x6010D9, stricmp on a clip taken for a set). Use 0x800 clips and 0x7F sets/0x7F. */
            static const BYTE c_old[11] = { 0x6A, 0x30, 0x6A, 0x30, 0x6A, 0x40, 0xB8, 0x90, 0x01, 0x00, 0x00 };
            static const BYTE c_new[11] = { 0x6A, 0x7F, 0x6A, 0x7F, 0x6A, 0x7F, 0xB8, 0x00, 0x08, 0x00, 0x00 };
            patch_bytes(0x44C815, c_old, c_new, 11, "bigger animation cache");
        }
        {
            static const BYTE as_old[9] = { 0x8B, 0xAB, 0x6C, 0x01, 0x00, 0x00, 0x8B, 0x45, 0x00 };
            install_jmp(0x4DE699, as_old, 9, (void *)actor_state_guard, "actor state packet NULL guard");
        }
        {
            static const BYTE st_old[12] = { 0x8B, 0xB1, 0x94, 0x00, 0x00, 0x00, 0x81, 0xC6, 0x04, 0x01, 0x00, 0x00 };
            install_jmp(0x4CEB0A, st_old, 12, (void *)subtitle_guard, "subtitles go to the local player's HUD");
        }
        {
            static const BYTE hm_old[6] = { 0x8B, 0x86, 0xD8, 0x0D, 0x00, 0x00 };
            install_jmp(0x419CE0, hm_old, 6, (void *)hud_msg_guard, "HUD message with no player view: local HUD or drop");
        }
        {
            static const BYTE mp_old[12] = { 0x8B, 0xA8, 0x6C, 0x01, 0x00, 0x00, 0x8B, 0xB0, 0x70, 0x01, 0x00, 0x00 };
            install_jmp(0x4DF43F, mp_old, 12, (void *)move_pkt_guard, "actor move packet NULL guard");
            {
                static const BYTE mn_old[6] = { 0x83, 0xEC, 0x4C, 0x53, 0x8B, 0xD9 };
                install_jmp(0x4DF420, mn_old, 6, (void *)move_pkt_note, "trace: move packets (facing)");
            }
        }
        {
            static const BYTE nd_old[8] = { 0x55, 0x89, 0x7D, 0x1C, 0x8B, 0x7C, 0x24, 0x18 };
            install_jmp(0x45D832, nd_old, 8, (void *)npc_damage_hook, "co-op: damage to non-players applied locally");
        }
        {
            static const BYTE n2_old[6] = { 0x8D, 0x44, 0x24, 0x0C, 0x50, 0x56 };
            install_jmp(0x45D3AC, n2_old, 6, (void *)npc_damage_hook2, "co-op: splash damage to non-players applied locally");
        }
        {
            static const BYTE aw_old[6] = { 0x53, 0x8B, 0x5F, 0x44, 0x53, 0x51 };
            install_jmp(0x477BD2, aw_old, 6, (void *)aim_weapon_guard, "AI aim with no weapon: stand-in");
        }
        {
            static const BYTE dg_old[9] = { 0x8B, 0x3C, 0x91, 0x8B, 0x9F, 0x6C, 0x01, 0x00, 0x00 };
            install_jmp(0x4DDA16, dg_old, 9, (void *)damage_pkt_guard, "damage packet NULL guard");
        }
        {
            static const BYTE ps_old[9] = { 0x83, 0xEC, 0x44, 0xD9, 0x05, 0x3C, 0x86, 0x68, 0x00 };
            install_jmp(0x4D9370, ps_old, 9, (void *)snd_trace, "trace: script sounds and dialogue");
        }
        {
            /* Sound update FUN_005F3AA0 (FMOD wrapper) keeps its own copy of the game type at
             * 0x711E74 and, for game types 3/4, never starts the queued dialogue stream (0x5F4273
             * je skips FUN_005F6320, the stream is dropped after a timeout) and never stops a
             * finished one (0x5F3D31). That is why subtitles show but voices are silent. */
            static const BYTE v1_old[6] = { 0x0F, 0x84, 0xFE, 0x00, 0x00, 0x00 };
            static const BYTE v1_new[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
            static const BYTE v2_old[2] = { 0x74, 0x41 };
            static const BYTE v2_new[2] = { 0x90, 0x90 };
            static const BYTE v3_old[2] = { 0x74, 0x09 };
            static const BYTE v3_new[2] = { 0x90, 0x90 };
            patch_bytes(0x5F4273, v1_old, v1_new, 6, "co-op: start dialogue streams (network game)");
            patch_bytes(0x5F3D31, v2_old, v2_new, 2, "co-op: stop finished dialogue streams (network game)");
            patch_bytes(0x5F3C44, v3_old, v3_new, 2, "co-op: duck music under dialogue (network game)");
        }
        {
            static const BYTE sp_old[9] = { 0x83, 0xEC, 0x3C, 0xD9, 0x05, 0x3C, 0x86, 0x68, 0x00 };
            install_jmp(0x4D9A80, sp_old, 9, (void *)speech_trace, "trace: dialogue sounds");
        }
    }
    g_real_ExitProcess = ExitProcess;
    hook_import("kernel32.dll", "ExitProcess", (void *)hook_ExitProcess, (void **)&g_real_ExitProcess);
}

#include "coop_campaign.inc"

static void install_hooks(void)
{
    BYTE old[5], new_[5];
    install_net_trace();
    if (g_trace) install_diagnostics();
    if (g_background) {
        /* Window proc 0x5E0DB0: WM_ACTIVATE inactive / WM_ACTIVATEAPP(0) clears the active flag
         * 0x69D71C, and the main loop FUN_00401160 then skips all game and network updates. Two
         * copies on one PC: the unfocused copy froze, the other one timed it out and dropped it
         * (net msg 13 "player left"). Never clear the flag. */
        static const BYTE act_old[7] = { 0xC6, 0x05, 0x1C, 0xD7, 0x69, 0x00, 0x00 };
        static const BYTE act_new[7] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
        patch_bytes(0x5E0DEA, act_old, act_new, 7, "keep running when unfocused");
    }
    if (!g_patches) {
        plog("patches=0: log-only mode, no GameSpy/level/crash patches installed");
        return;
    }
    {
        static const BYTE qr_old[8] = { 0x83, 0xEC, 0x18, 0xA1, 0x88, 0xE1, 0x69, 0x00 };
        BYTE j[8];
        LONG r = (LONG)(DWORD_PTR)qr2_error_guard - (LONG)(VA_QR2_ERROR_CB + 5);
        j[0] = 0xE9; memcpy(j + 1, &r, 4); j[5] = 0x90; j[6] = 0x90; j[7] = 0x90;
        patch_bytes(VA_QR2_ERROR_CB, qr_old, j, 8, "GameSpy error callback guard");
    }
    {
        static const BYTE s_old[13] = { 0x8B, 0x81, 0x74, 0x01, 0x00, 0x00, 0x83, 0x88, 0x2C, 0x01, 0x00, 0x00, 0x04 };
        BYTE j[13];
        LONG r = (LONG)(DWORD_PTR)sentry_guard - (LONG)(VA_SENTRY_SITE + 5);
        memset(j, 0x90, sizeof(j));
        j[0] = 0xE9; memcpy(j + 1, &r, 4);
        patch_bytes(VA_SENTRY_SITE, s_old, j, 13, "sentry gun NULL guard");
    }
    {
        /* Level loader FUN_0044a930 (0x44B1DF) and FUN_004f2ce0 allocate the list of type-0x39
         * objects (array 0x71F478, count 0x7BEA44) only for game types 1/2. Campaign levels have
         * those objects (L01_a: 30), so in a network game (type 4) FUN_004cee10 writes through
         * a NULL array (host and client crash at 0x4CEEA2). Allocate it in network games too. */
        static const BYTE je_old[2] = { 0x74, 0x6E }, jne_old[2] = { 0x75, 0x27 }, nop2[2] = { 0x90, 0x90 };
        patch_bytes(0x44B1E2, je_old, nop2, 2, "level load: type-0x39 list for network games (1/2)");
        patch_bytes(0x44B229, jne_old, nop2, 2, "level load: type-0x39 list for network games (2/2)");
        patch_bytes(0x4F2CED, jne_old, nop2, 2, "level reset: type-0x39 list for network games");
    }
    patch_vtable_slot(22, 0x4FFA60, (void *)guard_slot22);
    patch_vtable_slot(23, 0x4FFB80, (void *)guard_slot23);
    patch_vtable_slot(33, 0x500B30, (void *)guard_slot33);
    {
        static const BYTE bind_old[5] = { 0x53, 0x8B, 0x5C, 0x24, 0x0C };
        BYTE j[5];
        LONG r = (LONG)(DWORD_PTR)bind_texture_guard - (LONG)(VA_BIND_TEXTURE + 5);
        j[0] = 0xE9;
        memcpy(j + 1, &r, 4);
        patch_bytes(VA_BIND_TEXTURE, bind_old, j, 5, "null texture guard");
    }
    LONG rel;
    old[0] = 0xE8;
    rel = (LONG)VA_SETTINGS_GETTER - (LONG)(VA_LAUNCH_GETTER_CALL + 5);
    memcpy(old + 1, &rel, 4);
    new_[0] = 0xE8;
    rel = (LONG)(DWORD_PTR)launch_settings_hook - (LONG)(VA_LAUNCH_GETTER_CALL + 5);
    memcpy(new_ + 1, &rel, 4);
    patch_bytes(VA_LAUNCH_GETTER_CALL, old, new_, 5, "launch packet level override");
    g_real_CreateFileA = CreateFileA;
    hook_import("kernel32.dll", "CreateFileA", (void *)hook_CreateFileA, (void **)&g_real_CreateFileA);
    g_real_GetFileAttributesExA = GetFileAttributesExA;
    hook_import("kernel32.dll", "GetFileAttributesExA", (void *)hook_GetFileAttributesExA,
                (void **)&g_real_GetFileAttributesExA);
    {
        HMODULE ws = LoadLibraryA("wsock32.dll");
        g_real_gethostbyname = ws ? (gethostbyname_t)GetProcAddress(ws, "gethostbyname") : NULL;
        if (g_real_gethostbyname)
            hook_import("wsock32.dll", "gethostbyname", (void *)hook_gethostbyname, (void **)&g_real_gethostbyname);
    }
    g_real_FindFirstFileA = FindFirstFileA;
    hook_import("kernel32.dll", "FindFirstFileA", (void *)hook_FindFirstFileA, (void **)&g_real_FindFirstFileA);
}

/* ------------------------------------------------------------------------------------------ */
/* admin commands                                                                             */
/* ------------------------------------------------------------------------------------------ */
static DWORD *cheat_flags(void)
{
    DWORD p = 0;
    if (!read_u32(VA_CHEAT_FLAGS_PTR, &p) || !p) return NULL;
    return (DWORD *)p;
}

static void toggle_cheat(DWORD bit, const char *name)
{
    DWORD *f = cheat_flags();
    LONG now;
    if (!f) { say("%s: cheat flags not allocated yet", name); return; }
    now = InterlockedXor((volatile LONG *)f, (LONG)bit) ^ (LONG)bit;
    say("%s %s (flags %08lX)", name, (now & bit) ? "ON" : "OFF", (DWORD)now);
}

static void print_status(void)
{
    DWORD boot = 0, gt = 0, el = 0, sp = 0, flags = 0, *f = cheat_flags();
    char lvl[17], elv[17] = "", map[17] = "";
    read_u32(VA_BOOT_MODE, &boot);
    read_u32(VA_GAME_TYPE, &gt);
    read_u32(VA_ELEMENT_PTR, &el);
    read_u32(VA_SETTINGS_PTR, &sp);
    if (f) read_u32((DWORD)f, &flags);
    __try {
        if (el) { memcpy(elv, (char *)el + 4, 16); elv[16] = 0; }
        if (sp) { memcpy(map, (char *)sp + SETTINGS_LEVEL_OFF, 16); map[16] = 0; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    get_level(lvl);
    say("proxy %s, pid %lu, boot mode %lu (%s), game type %lu", PROXY_VERSION, GetCurrentProcessId(), boot,
        boot == 11 ? "host" : boot == 10 ? "client" : "other", gt);
    say("co-op level override: %s", lvl[0] ? lvl : "(off)");
    say("MP settings map: \"%s\", active element level: \"%s\"", map, elv);
    say("cheat flags %08lX: god %s, ammo %s, oneshot %s", flags, (flags & CHEAT_INVULNERABLE) ? "on" : "off",
        (flags & CHEAT_INFINITE_AMMO) ? "on" : "off", (flags & CHEAT_ONESHOTKILL) ? "on" : "off");
}

static void list_levels(void)
{
    char pat[MAX_PATH], line[256] = "";
    WIN32_FIND_DATAA fd;
    HANDLE h;
    sprintf(pat, "%s\\Data\\levels\\*", g_game_dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { say("no Data\\levels folder"); return; }
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != '.') {
            if (strlen(line) + strlen(fd.cFileName) > 70) { say("  %s", line); line[0] = 0; }
            strcat(line, fd.cFileName);
            strcat(line, " ");
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (line[0]) say("  %s", line);
}

static void admin_command(char *line)
{
    char *cmd, *arg;
    while (*line == ' ' || *line == '/' || *line == '!') line++;
    cmd = strtok(line, " \t\r\n");
    arg = strtok(NULL, " \t\r\n");
    if (!cmd) return;
    plog("[admin] command: %s %s", cmd, arg ? arg : "");
    if (!_stricmp(cmd, "help")) {
        say("commands: status | level <name>|off | levels | god | ammo | oneshot | keys | doors | noclip | flags <hex>");
        say("          tp (to the other player) | up [m] | goto x y z | pos | npcdmg <x>");
        say("hotkeys (this window focused): F5 tp, F6 up, Ctrl+F5 keys, Ctrl+F6 noclip, Ctrl+F7 doors, Ctrl+F9 god, Ctrl+F10 ammo, Ctrl+F11 oneshot, Ctrl+F12 status");
        say("level: host only, set before you start the match (lobby -> start)");
        say("next | warp <level> | restart: host, during the match - both copies change level (Ctrl+F8 = next)");
    } else if (!_stricmp(cmd, "next") || !_stricmp(cmd, "restart")) {
        char cur[17];
        coop_current_level(cur);
        if (camp_index(cur) < 0) { say("the current level \"%s\" is not a campaign level", cur); return; }
        coop_request_level(!_stricmp(cmd, "next") ? camp_next(cur) : g_camp[camp_index(cur)]);
    } else if (!_stricmp(cmd, "warp")) {
        if (!arg || camp_index(arg) < 0) { say("usage: warp <L00..L16, e.g. L03_b> (see levels)"); return; }
        coop_request_level(g_camp[camp_index(arg)]);
    } else if (!_stricmp(cmd, "tp")) {
        tp_request(1); say("teleport to the other player requested");
    } else if (!_stricmp(cmd, "up")) {
        g_tp_arg[0] = arg ? (float)atof(arg) : 2.0f; tp_request(2); say("lift requested");
    } else if (!_stricmp(cmd, "goto")) {
        char *y = strtok(NULL, " \t\r\n"), *z = strtok(NULL, " \t\r\n");
        if (!arg || !y || !z) { say("usage: goto x y z (see pos)"); return; }
        g_tp_arg[0] = (float)atof(arg); g_tp_arg[1] = (float)atof(y); g_tp_arg[2] = (float)atof(z);
        tp_request(3); say("goto requested");
    } else if (!_stricmp(cmd, "npcdmg")) {
        if (arg) {
            float v = (float)atof(arg);
            if (v > 0) {
                char t[32];
                g_npc_dmg_mult = v;
                sprintf(t, "%.2f", v);
                WritePrivateProfileStringA("coop", "npc_damage", t, g_ini);
            }
        }
        say("NPC damage on players x%.2f (host decides; saved to coop.ini)", g_npc_dmg_mult);
    } else if (!_stricmp(cmd, "pos")) {
        tp_request(4); say("position is written to the log (coop_logs)");
    } else if (!_stricmp(cmd, "status")) {
        print_status();
    } else if (!_stricmp(cmd, "level")) {
        if (!arg) { char l[17]; get_level(l); say("co-op level: %s", l[0] ? l : "(off)"); return; }
        if (!_stricmp(arg, "off") || !_stricmp(arg, "none")) set_level("");
        else if (strlen(arg) > 16) { say("level name too long (16 max)"); return; }
        else set_level(arg);
        WritePrivateProfileStringA("coop", "level", g_level, g_ini);
        say("co-op level set to %s (saved to coop.ini)", g_level[0] ? g_level : "(off)");
    } else if (!_stricmp(cmd, "levels")) {
        list_levels();
    } else if (!_stricmp(cmd, "noclip") || !_stricmp(cmd, "fly")) {
        toggle_noclip();
    } else if (!_stricmp(cmd, "keys")) {
        keys_request();
    } else if (!_stricmp(cmd, "doors")) {
        toggle_doors();
    } else if (!_stricmp(cmd, "god")) {
        toggle_cheat(CHEAT_INVULNERABLE, "god");
    } else if (!_stricmp(cmd, "ammo")) {
        toggle_cheat(CHEAT_INFINITE_AMMO, "infinite ammo");
    } else if (!_stricmp(cmd, "oneshot")) {
        toggle_cheat(CHEAT_ONESHOTKILL, "one-shot kill");
    } else if (!_stricmp(cmd, "flags")) {
        DWORD *f = cheat_flags();
        if (!f) { say("cheat flags not allocated yet"); return; }
        if (arg) InterlockedExchange((volatile LONG *)f, (LONG)strtoul(arg, NULL, 16));
        say("cheat flags %08lX", *f);
    } else {
        say("unknown command \"%s\" (type help)", cmd);
    }
}

static DWORD WINAPI console_thread(LPVOID unused)
{
    HANDLE in;
    char buf[256];
    DWORD n;
    (void)unused;
    if (!AllocConsole()) { plog("AllocConsole failed %lu", GetLastError()); return 0; }
    sprintf(buf, "Fire Warrior co-op admin (pid %lu)", GetCurrentProcessId());
    SetConsoleTitleA(buf);
    g_con_out = GetStdHandle(STD_OUTPUT_HANDLE);
    in = GetStdHandle(STD_INPUT_HANDLE);
    say("Fire Warrior co-op proxy %s. Type help.", PROXY_VERSION);
    for (;;) {
        DWORD w;
        WriteConsoleA(g_con_out, "> ", 2, &w, NULL);
        if (!ReadConsoleA(in, buf, sizeof(buf) - 1, &n, NULL) || n == 0) { Sleep(200); continue; }
        buf[n] = 0;
        admin_command(buf);
    }
}

static int our_window_focused(void)
{
    DWORD pid = 0;
    HWND w = GetForegroundWindow();
    if (!w) return 0;
    GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId() && w != GetConsoleWindow();
}

static HHOOK g_kb_hook;
static LRESULT CALLBACK ll_kb_proc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
        if ((k->vkCode == VK_F5 || k->vkCode == VK_F6) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000) && our_window_focused())
            key_pressed(k->vkCode == VK_F5 ? 5 : 6);
    }
    return CallNextHookEx(g_kb_hook, code, wp, lp);
}
static DWORD WINAPI ll_kb_thread(LPVOID unused)
{
    MSG msg;
    (void)unused;
    g_kb_hook = SetWindowsHookExA(WH_KEYBOARD_LL, ll_kb_proc, GetModuleHandleA(NULL), 0);
    plog("keyboard hook %s (F5 teleport to the other player, F6 lift 2 m)", g_kb_hook ? "installed" : "FAILED");
    while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}

static DWORD WINAPI hotkey_thread(LPVOID unused)
{
    static const int vk[4] = { VK_F9, VK_F10, VK_F11, VK_F12 };
    int was[4] = { 0, 0, 0, 0 }, i;
    (void)unused;
    for (;;) {
        Sleep(50);
        for (i = 0; i < 4; i++) {
            int now = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(vk[i]) & 0x8000) &&
                      our_window_focused();
            if (now && !was[i]) {
                if (i == 0) toggle_cheat(CHEAT_INVULNERABLE, "god");
                else if (i == 1) toggle_cheat(CHEAT_INFINITE_AMMO, "infinite ammo");
                else if (i == 2) toggle_cheat(CHEAT_ONESHOTKILL, "one-shot kill");
                else print_status();
            }
            was[i] = now;
        }
        {
            static int w5, w6;
            int n5 = (GetAsyncKeyState(VK_F5) & 0x8000) && our_window_focused();
            int n6 = (GetAsyncKeyState(VK_F6) & 0x8000) && our_window_focused();
            if (n5 && !w5) key_pressed(5);
            if (n6 && !w6) key_pressed(6);
            w5 = n5; w6 = n6;
        }
        {
            static int w8;
            int n8 = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F8) & 0x8000) && our_window_focused();
            if (n8 && !w8 && g_coop_mode) {
                char cur[17];
                coop_current_level(cur);
                plog("hotkey Ctrl+F8 (next level), current %s", cur);
                if (camp_index(cur) >= 0) coop_request_level(camp_next(cur));
            }
            w8 = n8;
        }
        {
            static int w7;
            int n7 = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F7) & 0x8000) && our_window_focused();
            if (n7 && !w7) toggle_doors();
            w7 = n7;
        }
        {
            static int w5c;
            int n5c = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F5) & 0x8000) && our_window_focused();
            if (n5c && !w5c) keys_request();
            w5c = n5c;
        }
        {
            static int w6c;
            int n6c = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F6) & 0x8000) && our_window_focused();
            if (n6c && !w6c) toggle_noclip();
            w6c = n6c;
        }
    }
}

/* ------------------------------------------------------------------------------------------ */
/* dinput8 forwarding                                                                         */
/* ------------------------------------------------------------------------------------------ */
/* F5/F6 straight from the game's DirectInput keyboard (works whatever the cooperative level).
 * IDirectInput8A vtable: 3 CreateDevice. IDirectInputDevice8A: 9 GetDeviceState, 10
 * GetDeviceData. Keyboard state is 256 bytes; DIK_F5 0x3F, DIK_F6 0x40. */
typedef HRESULT (WINAPI *di_create_t)(void *, const void *, void **, void *);
typedef HRESULT (WINAPI *di_state_t)(void *, DWORD, void *);
typedef HRESULT (WINAPI *di_data_t)(void *, DWORD, BYTE *, DWORD *, DWORD);
static di_create_t g_di_create;
static di_state_t g_di_state;
static di_data_t g_di_data;
static void di_key(int dik, int down)
{
    static int was[2];
    int k = dik == 0x3F ? 0 : 1;
    if (down && !was[k]) key_pressed(k ? 6 : 5);
    was[k] = down;
}
static HRESULT WINAPI my_di_state(void *self, DWORD cb, void *data)
{
    HRESULT hr = g_di_state(self, cb, data);
    if (cb == 256) InterlockedIncrement(&g_frames);
    if (SUCCEEDED(hr) && cb == 256 && data) {
        di_key(0x3F, (((BYTE *)data)[0x3F] & 0x80) != 0);
        di_key(0x40, (((BYTE *)data)[0x40] & 0x80) != 0);
    }
    return hr;
}
static HRESULT WINAPI my_di_data(void *self, DWORD cbo, BYTE *rg, DWORD *n, DWORD fl)
{
    HRESULT hr = g_di_data(self, cbo, rg, n, fl);
    if (SUCCEEDED(hr) && rg && n && cbo >= 8 && !(fl & 1)) {
        DWORD i;
        for (i = 0; i < *n; i++) {
            DWORD ofs = *(DWORD *)(rg + i * cbo), dat = *(DWORD *)(rg + i * cbo + 4);
            if (ofs == 0x3F || ofs == 0x40) di_key((int)ofs, (dat & 0x80) != 0);
        }
    }
    return hr;
}
static void patch_vtbl(void **slot, void *fn, void **orig)
{
    DWORD op;
    if (*slot == fn) return;
    if (!*orig) *orig = *slot;
    if (VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &op)) {
        *slot = fn;
        VirtualProtect(slot, sizeof(void *), op, &op);
    }
}
static HRESULT WINAPI my_di_create(void *self, const void *guid, void **dev, void *outer)
{
    HRESULT hr = g_di_create(self, guid, dev, outer);
    if (SUCCEEDED(hr) && dev && *dev) {
        void **vt = *(void ***)*dev;
        patch_vtbl(&vt[9], (void *)my_di_state, (void **)&g_di_state);
        patch_vtbl(&vt[10], (void *)my_di_data, (void **)&g_di_data);
        plog("DirectInput device created: F5/F6 read from its data");
    }
    return hr;
}
static void hook_di_create_device(void *di)
{
    void **vt = *(void ***)di;
    patch_vtbl(&vt[3], (void *)my_di_create, (void **)&g_di_create);
}

typedef HRESULT (WINAPI *DirectInput8Create_t)(HINSTANCE, DWORD, const void *, void **, void *);

HRESULT WINAPI proxy_DirectInput8Create(HINSTANCE inst, DWORD ver, const void *riid, void **out, void *outer)
{
    static DirectInput8Create_t real;
    if (!real) {
        if (!g_real_dinput8) {
            char path[MAX_PATH];
            GetSystemDirectoryA(path, MAX_PATH);
            strcat(path, "\\dinput8.dll");
            g_real_dinput8 = LoadLibraryA(path);
        }
        if (g_real_dinput8) real = (DirectInput8Create_t)GetProcAddress(g_real_dinput8, "DirectInput8Create");
        plog("DirectInput8Create forwarded to system dinput8 (%s)", real ? "ok" : "MISSING");
        if (!real) return E_FAIL;
    }
    {
        HRESULT hr = real(inst, ver, riid, out, outer);
        if (SUCCEEDED(hr) && out && *out) hook_di_create_device(*out);
        return hr;
    }
}

/* ------------------------------------------------------------------------------------------ */
/* startup                                                                                    */
/* ------------------------------------------------------------------------------------------ */
static void startup(HMODULE self)
{
    char path[MAX_PATH], *p, exe[MAX_PATH];
    (void)self;
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    strcpy(g_game_dir, exe);
    p = strrchr(g_game_dir, '\\');
    if (p) *p = 0;
    sprintf(g_ini, "%s\\coop.ini", g_game_dir);
    sprintf(path, "%s\\coop_logs", g_game_dir);
    CreateDirectoryA(path, NULL);
    sprintf(path, "%s\\coop_logs\\proxy_%lu.log", g_game_dir, GetCurrentProcessId());
    g_log = fopen(path, "w");
    plog("Fire Warrior co-op proxy %s, pid %lu, exe %s", PROXY_VERSION, GetCurrentProcessId(), exe);
    plog("command line: %s", GetCommandLineA());

    GetPrivateProfileStringA("coop", "level", "", path, sizeof(path), g_ini);
    set_level(path);
    g_console = GetPrivateProfileIntA("coop", "console", 1, g_ini);
    g_hotkeys = GetPrivateProfileIntA("coop", "hotkeys", 1, g_ini);
    g_gamespy_dns = GetPrivateProfileIntA("coop", "gamespy_dns", 0, g_ini);
    g_block_resync = GetPrivateProfileIntA("coop", "block_resync", 1, g_ini);
    g_patches = GetPrivateProfileIntA("coop", "patches", 1, g_ini);
    g_background = GetPrivateProfileIntA("coop", "background", 1, g_ini);
    g_trace = GetPrivateProfileIntA("coop", "trace", 1, g_ini);
    g_snapshot_secs = GetPrivateProfileIntA("coop", "snapshot_secs", 5, g_ini);
    g_netlist_test = GetPrivateProfileIntA("coop", "netlist_test", 0, g_ini);
    {
        char mode[16];
        GetPrivateProfileStringA("coop", "mode", "", mode, sizeof(mode), g_ini);
        g_coop_mode = mode[0] ? _stricmp(mode, "versus") != 0 : g_level[0] != 0;
        g_debug = GetPrivateProfileIntA("coop", "debug", 1, g_ini);
        g_player_flip = GetPrivateProfileIntA("coop", "player_flip", 1, g_ini);
        if (!g_debug) { g_trace = 0; g_snapshot_secs = 0; g_console = 0; }
        plog("coop.ini: mode=%s debug=%d", g_coop_mode ? "coop (campaign)" : "versus (stock MP)", g_debug);
    }
    plog("coop.ini: patches=%d background=%d trace=%d snapshot_secs=%d", g_patches, g_background, g_trace, g_snapshot_secs);
    plog("coop.ini: level=\"%s\" console=%d hotkeys=%d gamespy_dns=%d block_resync=%d", g_level, g_console, g_hotkeys, g_gamespy_dns, g_block_resync);

    /* the hooks target the analysed GOG exe; patch_bytes() refuses on any other bytes */
    exe_patches();
    if (g_coop_mode) gui_prepare();
    install_hooks();
    if (g_coop_mode) coop_campaign_install();
    if (g_console) CloseHandle(CreateThread(NULL, 0, console_thread, NULL, 0, NULL));
    if (g_hotkeys) CloseHandle(CreateThread(NULL, 0, hotkey_thread, NULL, 0, NULL));
    if (g_hotkeys) CloseHandle(CreateThread(NULL, 0, ll_kb_thread, NULL, 0, NULL));
    ns_start();
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        g_self = inst;
        InitializeCriticalSection(&g_log_cs);
        startup(inst);
    } else if (reason == DLL_PROCESS_DETACH) {
        plog("unload");
        if (g_log) fclose(g_log);
    }
    return TRUE;
}
