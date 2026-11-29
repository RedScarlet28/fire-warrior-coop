/* coop_campaign.inc - campaign flow for co-op (included by fw_proxy.c after the helpers).
 *
 *   co-op menu   the Game Setup screen (CoopMod\gen\main.gui, coop_levels.inc) lists the 21
 *                campaign levels; loc_hook names the rows, tex_hook gives the Ready Room the
 *                level's picture, coop_settings_prepare keeps the host's MP settings on a level.
 *   launch       the host sends the chosen level with game type 0 and no score/time limit
 *                (launch_settings_hook in fw_proxy.c calls coop_launch_settings).
 *   level end    FUN_0044F950 (end of the "mission complete" sequence) would leave the network
 *                game. The host instead writes the next level into the running mission element's
 *                descriptor (element+4, level at +4) and sets mission state 7, which makes the main
 *                loop (0x40F208) restart the element - the stock MP "next round" path - with the new
 *                level. NS_LEVEL tells the clients to do the same; a client's own "mission complete"
 *                waits for the host.
 *   respawn      next to a living team mate, else at the last checkpoint (the checkpoint element
 *                0x4CC350 copies its position block to 0x7DFBF4, valid flag 0x7DFC14, cleared at
 *                level load), else the level start spawn points.
 *   exe patches  the FireWarrior_coop.exe changes (tools\make_patched_exe.py) done in memory, so
 *                the original FireWarrior.exe runs the mod.
 */

/* ---------------------------------------------------------------- settings block */
#define SET_GT     0x14       /* game type index 0 DM, 1 TDM, 2 CTF */
#define SET_LABEL  0x18       /* WCHAR[32] map name shown in the Ready Room */
#define SET_SCORE  0x68       /* WORD, 0 = no limit (FUN_00420960) */
#define SET_TIME   0x6A       /* WORD minutes, 0 = no limit (FUN_00420900) */
/* per game type block (0x58, at +0x150 in network games, +0x270 split-screen):
 * +0 row, +4 WCHAR label[32], +0x44 level[16], +0x54 WORD score, +0x56 WORD time */

/* FUN_005C8FE0(key), ret 4, ecx = the string table (caller loads [0x7C202C]) */
typedef DWORD (__cdecl *tex_t)(const char *name);           /* FUN_005D2010 */
static DWORD g_loc_tramp = 0x5C8FE0;
static const WCHAR *loc_lookup(const char *key)          /* the game's own text for key */
{
    const WCHAR *r = NULL;
    DWORD t = g_loc_tramp;
    if (!rd(0x7C202C)) return NULL;
    __asm {
        mov ecx, dword ptr ds:[7C202Ch]
        push key
        call t
        mov r, eax
    }
    return r;
}
static tex_t g_tex_orig = (tex_t)0x5D2010;

static int is_host(void) { return rd(VA_BOOT_MODE) == 11; }

static void set_wlabel(BYTE *dst, const char *lvl)
{
    int i = camp_index(lvl), k;
    const WCHAR *w = NULL;
    char key[16];
    memset(dst, 0, 64);
    if (i >= 0) {
        sprintf(key, "LName %d", i);
        __try { w = loc_lookup(key); } __except (EXCEPTION_EXECUTE_HANDLER) { w = NULL; }
    }
    if (w && w[0]) wcsncpy((WCHAR *)dst, w, 31);
    else for (k = 0; lvl[k] && k < 31; k++) ((WCHAR *)dst)[k] = (WCHAR)(BYTE)lvl[k];
}
static BYTE *set_block(DWORD s, int row)
{
    DWORD base = (LONG)rd(s + 0x124) == -1 ? 0x150 : 0x270;
    return (BYTE *)(DWORD_PTR)(s + base + row * 0x58);
}
static void block_level(BYTE *b, int row, const char *lvl)
{
    *(DWORD *)b = (DWORD)row;
    set_wlabel(b + 4, lvl);
    memset(b + 0x44, 0, 16);
    strncpy((char *)b + 0x44, lvl, 16);
    *(WORD *)(b + 0x54) = 0;
    *(WORD *)(b + 0x56) = 0;
}
/* the shared part (what the launch packet carries) and the block of game type gt */
static void coop_settings_set_level(DWORD s, const char *lvl, int gt)
{
    BYTE *p = (BYTE *)(DWORD_PTR)s;
    memset(p + SETTINGS_LEVEL_OFF, 0, 16);
    strncpy((char *)p + SETTINGS_LEVEL_OFF, lvl, 16);
    set_wlabel(p + SET_LABEL, lvl);
    *(DWORD *)(p + SET_GT) = (DWORD)gt;
    *(WORD *)(p + SET_SCORE) = 0;
    *(WORD *)(p + SET_TIME) = 0;
    block_level(set_block(s, gt), gt, lvl);
}

static void default_level(char *out)
{
    get_level(out);
    if (camp_index(out) < 0) strcpy(out, "L01_a");
    strcpy(out, g_camp[camp_index(out)]);          /* canonical spelling */
}

/* host, entering the Ready Room or Game Setup: the settings name a campaign level, the game
 * type row is that level's row, every row's block names a level of its row */
static void __cdecl coop_settings_prepare(void)
{
    DWORD s = rd(VA_SETTINGS_PTR);
    char lvl[17];
    int row, r;
    if (!g_coop_mode || !is_host() || !s || !mem_ok(s, 0x394)) return;
    memcpy(lvl, (char *)(DWORD_PTR)s + SETTINGS_LEVEL_OFF, 16); lvl[16] = 0;
    if (camp_index(lvl) < 0) default_level(lvl);
    else strcpy(lvl, g_camp[camp_index(lvl)]);
    row = camp_index(lvl) / 7;
    coop_settings_set_level(s, lvl, row);
    for (r = 0; r < 3; r++) {
        BYTE *b = set_block(s, r);
        char bl[17];
        memcpy(bl, b + 0x44, 16); bl[16] = 0;
        if (r != row && (camp_index(bl) < 0 || camp_index(bl) / 7 != r)) block_level(b, r, g_camp[r * 7]);
    }
}
static __declspec(naked) void game_setup_enter(void)      /* GameSetup vtable slot 0 (0x4F59D0) */
{
    __asm {
        pushad
        call coop_settings_prepare
        popad
        push 4F59D0h
        ret
    }
}
static __declspec(naked) void ready_room_enter(void)      /* ReadyRoom vtable slot 0 (0x4F7280) */
{
    __asm {
        pushad
        call coop_settings_prepare
        popad
        push 4F7280h
        ret
    }
}

/* host, building the launch packet (s = the settings block about to be copied) */
static void coop_launch_settings(BYTE *s)
{
    char lvl[17];
    memcpy(lvl, s + SETTINGS_LEVEL_OFF, 16); lvl[16] = 0;
    if (camp_index(lvl) < 0) {
        char d[17];
        default_level(d);
        plog("co-op launch: menu map \"%s\" is not a campaign level -> %s", lvl, d);
        strcpy(lvl, d);
    } else strcpy(lvl, g_camp[camp_index(lvl)]);
    coop_settings_set_level((DWORD)(DWORD_PTR)s, lvl, 0);
    set_level(lvl);
    WritePrivateProfileStringA("coop", "level", lvl, g_ini);
    plog("co-op launch: %s, game type deathmatch rules, no score or time limit", lvl);
}

/* ---------------------------------------------------------------- menu text and pictures */
static const WCHAR *__stdcall loc_override(const char *key)   /* NULL = the game's text */
{
    if (g_coop_mode && key) {
        if (key[0] == 'C' && !strncmp(key, "COOP_GT", 7) && !key[8]) {
            switch (key[7]) {
            case '0': return L"Campaign";
            case '1': return L"Part 1: L00-L04";
            case '2': return L"Part 2: L05-L10";
            case '3': return L"Part 3: L11-L16";
            }
        }
        if (key[0] == 'M' && !strncmp(key, "M_GS_", 5) && !key[7] &&
            ((key[5] == '0' && (key[6] == '8' || key[6] == '9')) || (key[5] == '1' && key[6] == '0')))
            return L"Co-op campaign";                     /* Deathmatch / Team DM / CTF names */
    }
    return NULL;
}
static __declspec(naked) void loc_hook(void)              /* 0x5C8FE0: ecx table, [esp+4] key */
{
    __asm {
        push ecx
        push dword ptr [esp+8]
        call loc_override
        pop ecx
        test eax, eax
        jz original
        ret 4
    original:
        jmp dword ptr [g_loc_tramp]
    }
}
static DWORD __cdecl tex_hook(const char *name)
{
    DWORD t = g_tex_orig(name);
    if (!t && g_coop_mode && name) {
        int i;
        __try { i = camp_index(name); } __except (EXCEPTION_EXECUTE_HANDLER) { i = -1; }
        if (i >= 0) {
            char nm[16];
            if (i == 0) strcpy(nm, "levelsel00a"); else sprintf(nm, "levelsel%da", i);
            t = g_tex_orig(nm);
        }
    }
    return t;
}

/* ---------------------------------------------------------------- level change */
static DWORD g_go_mis;                 /* the mission a level change was started for */
static volatile LONG g_go_req;         /* admin: 1 = change to g_go_target */
static char g_go_target[17];
static volatile LONG g_pending;        /* client: the host's NS_LEVEL is waiting for the game thread */
static char g_pending_level[17];
static DWORD g_pending_ms;
static void ns_send_level(const char *lvl);

static void coop_current_level(char *out)
{
    DWORD el = rd(0x7BE808), desc = el ? rd(el + 4) : 0, s = rd(VA_SETTINGS_PTR);
    out[0] = 0;
    if (desc && mem_ok(desc + 4, 16)) { memcpy(out, (char *)(DWORD_PTR)desc + 4, 16); out[16] = 0; }
    if (!out[0] && s && mem_ok(s + SETTINGS_LEVEL_OFF, 16)) { memcpy(out, (char *)(DWORD_PTR)s + SETTINGS_LEVEL_OFF, 16); out[16] = 0; }
}

/* the running network mission ends and the element restarts with level lvl (game thread) */
static int coop_go_level(const char *lvl, const char *why)
{
    DWORD mis = rd(0x7BE7E0), el = rd(0x7BE808), desc = el ? rd(el + 4) : 0, s = rd(VA_SETTINGS_PTR);
    char cur[17] = "";
    if (!mis || !desc || !mem_ok(desc, 0x14) || rd(desc) != 2) {
        plog("level change to %s (%s): no running network mission (element %08lX, descriptor %08lX type %lu)",
             lvl, why, el, desc, desc ? rd(desc) : 0);
        return 0;
    }
    if (g_go_mis == mis) return 0;                       /* already changing */
    g_go_mis = mis;
    memcpy(cur, (char *)(DWORD_PTR)desc + 4, 16); cur[16] = 0;
    plog("level change: %s -> %s (%s), mission %08lX state %lu, +0xCC %lu", cur, lvl, why, mis, rd(mis + 0x524), rd(mis + 0xCC));
    memset((char *)(DWORD_PTR)desc + 4, 0, 16);
    strncpy((char *)(DWORD_PTR)desc + 4, lvl, 16);
    if (s && mem_ok(s, 0x394)) coop_settings_set_level(s, lvl, 0);
    set_level(lvl);
    if (is_host()) {
        WritePrivateProfileStringA("coop", "level", lvl, g_ini);
        ns_send_level(lvl);
    }
    MemoryBarrier();
    *(volatile DWORD *)(DWORD_PTR)(mis + 0x524) = 7;     /* main loop: restart the element */
    return 1;
}

/* FUN_0044F950 (ecx mission): 1 = handled here */
static DWORD __cdecl coop_mission_complete(DWORD mis)
{
    static DWORD logged;
    char cur[17];
    if (!g_coop_mode || !g_coop_level || rd(VA_GAME_TYPE) != 4) return 0;
    if (is_host()) {
        coop_current_level(cur);
        if (logged != mis) { logged = mis; plog("level complete: %s", cur); }
        coop_go_level(camp_next(cur), "level complete");
        return 1;
    }
    if (logged != mis) { logged = mis; plog("level complete on this client: waiting for the host to change the level"); }
    return 1;
}
static __declspec(naked) void mission_complete_hook(void)  /* 0x44F950, ecx mission */
{
    __asm {
        pushad
        push ecx
        call coop_mission_complete
        add esp, 4
        mov dword ptr [esp+1Ch], eax
        popad
        test eax, eax
        jnz handled
        mov eax, dword ptr [ecx+0CCh]
        push 44F956h
        ret
    handled:
        ret
    }
}

/* network thread: the host says the level ends */
static void coop_level_from_host(const char *lvl)
{
    if (is_host()) return;
    plog("host: change the level to %s", lvl);
    strncpy(g_pending_level, lvl, 16); g_pending_level[16] = 0;
    g_pending_ms = GetTickCount();
    InterlockedExchange(&g_pending, 1);
}
/* game thread (game_thread_tick), and the network thread after 1.5 s if the game thread is quiet */
static void coop_tick(int game_thread)
{
    if (g_go_req && game_thread) {
        char t[17];
        memcpy(t, g_go_target, 17);
        InterlockedExchange(&g_go_req, 0);
        g_go_mis = 0;
        coop_go_level(t, "admin");
    }
    if (g_pending && (game_thread || GetTickCount() - g_pending_ms > 1500)) {
        char t[17];
        memcpy(t, g_pending_level, 17);
        InterlockedExchange(&g_pending, 0);
        g_go_mis = 0;
        if (!coop_go_level(t, game_thread ? "host" : "host, from the network thread")) set_level(t);
    }
}
static void coop_request_level(const char *lvl)     /* admin: next / warp / restart (host) */
{
    if (!is_host()) { say("only the host changes the level"); return; }
    strncpy(g_go_target, lvl, 16); g_go_target[16] = 0;
    InterlockedExchange(&g_go_req, 1);
    say("changing the level to %s (both copies load it)", g_go_target);
}

/* ---------------------------------------------------------------- respawn position */
static BYTE g_respawn_rec[0x30];
static DWORD g_spawned[8], g_spawned_mis;           /* player actors that spawned this level */
static DWORD __cdecl respawn_record(DWORD actor, DWORD rec)
{
    DWORD mis, l3, n, i, mate = 0;
    char who[64];
    if (!g_coop_mode || !g_coop_level || rd(VA_GAME_TYPE) != 4 || !rec || !mem_ok(rec, 0x30)) return rec;
    mis = rd(0x7BE7E0); l3 = rd(mis + 0x9C); n = rd(mis + 0x64);
    if (mis != g_spawned_mis) { memset(g_spawned, 0, sizeof(g_spawned)); g_spawned_mis = mis; }
    for (i = 0; l3 && i < n && i < 8; i++) {
        DWORD a = rd(l3 + 4 * i), k, sp = 0;
        for (k = 0; k < 8; k++) if (g_spawned[k] == a) sp = 1;
        if (!a || a == actor || !sp || !rd(a + 0x16C) || rd(a + 0x11C) != 0 || (LONG)rd(a + 0x1A8) <= 0) continue;
        if (!mem_ok(a + 4, 0x40)) continue;
        mate = a;
        break;
    }
    for (i = 0; l3 && i < n && i < 8; i++) if (rd(l3 + 4 * i) == actor) g_spawned[i] = actor;
    memcpy(g_respawn_rec, (void *)(DWORD_PTR)rec, 0x30);
    if (mate) {
        const float *m = (const float *)(DWORD_PTR)(mate + 4);
        float *p = (float *)(g_respawn_rec + 0x10);
        float fx = m[8], fz = m[10], len = (float)sqrt(fx * fx + fz * fz);
        p[0] = m[12]; p[1] = m[13]; p[2] = m[14];
        if (len > 0.01f && len < 100.0f) { p[0] -= fx / len * 0.8f; p[2] -= fz / len * 0.8f; }
        plog("respawn %08lX next to the team mate %s (%.1f %.1f %.1f)", actor,
             class_of(mate, who, sizeof(who)) ? who : "?", p[0], p[1], p[2]);
        return (DWORD)(DWORD_PTR)g_respawn_rec;
    }
    if (*(volatile BYTE *)0x7DFC14) {
        memcpy(g_respawn_rec + 0x10, (void *)0x7DFBF4, 0x20);
        plog("respawn %08lX at the last checkpoint (%.1f %.1f %.1f)", actor,
             ((float *)(g_respawn_rec + 0x10))[0], ((float *)(g_respawn_rec + 0x10))[1], ((float *)(g_respawn_rec + 0x10))[2]);
        return (DWORD)(DWORD_PTR)g_respawn_rec;
    }
    plog("respawn %08lX at the level start (no team mate alive, no checkpoint yet)", actor);
    return rec;
}
static __declspec(naked) void respawn_hook(void)          /* 0x4DD880: ebx actor, ebp spawn point */
{
    __asm {
        pushad
        push dword ptr [ebp+0A0h]
        push ebx
        call respawn_record
        add esp, 8
        mov dword ptr [esp+1Ch], eax
        popad
        push 4DD886h
        ret
    }
}

/* ---------------------------------------------------------------- exe patches in memory */
static int poke(DWORD va, const void *p, DWORD n)
{
    DWORD prot;
    if (!VirtualProtect((void *)(DWORD_PTR)va, n, PAGE_EXECUTE_READWRITE, &prot)) return 0;
    memcpy((void *)(DWORD_PTR)va, p, n);
    VirtualProtect((void *)(DWORD_PTR)va, n, prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), (void *)(DWORD_PTR)va, n);
    return 1;
}
static void put_rel(BYTE *b, DWORD at, DWORD target) { *(LONG *)b = (LONG)target - (LONG)(at + 4); }
static void exe_patches(void)
{
    const BYTE *cave = (const BYTE *)0x7E3000;
    DWORD i, a, next = 0x7E3000, sites = 0, nth = 0, slots[96], at[96];
    if (*(volatile BYTE *)0x401800 == 0xC3) { plog("exe: co-op changes already in the file (FireWarrior_coop.exe)"); return; }
    if (*(volatile WORD *)0x401800 != 0xEC81 || !mem_ok(0x7E3000, 0x1000)) { plog("exe: unexpected build - in-memory exe changes skipped"); return; }
    for (i = 0; i < 0x300; i++) if (cave[i]) { plog("exe: code cave 0x7E3000 not empty - in-memory exe changes skipped"); return; }
    /* 1. DEP: calls through the removed-DRM stub (0x400140 / 0x401000, in the PE header) go to
     *    "jmp [import]" thunks in the RWX section at 0x7E3000 */
    for (a = 0x40093C; rd(a) && a > 0x400100; a -= 8) {
        DWORD ret = rd(a), slot = rd(a - 4), site = ret - 5, tgt, th = 0, k;
        BYTE call[5], thunk[8];
        if (!mem_ok(site, 5) || *(BYTE *)(DWORD_PTR)site != 0xE8) break;
        tgt = site + 5 + *(LONG *)(DWORD_PTR)(site + 1);
        if (tgt != 0x400140 && tgt != 0x401000) { plog("exe: stub table %08lX: %08lX is not a stub call - stopped", a, site); break; }
        for (k = 0; k < nth; k++) if (slots[k] == slot) th = at[k];
        if (!th) {
            if (nth >= 64) { plog("exe: too many import thunks - stopped"); break; }
            thunk[0] = 0xFF; thunk[1] = 0x25; *(DWORD *)(thunk + 2) = slot; thunk[6] = 0xCC; thunk[7] = 0xCC;
            poke(next, thunk, 8);
            slots[nth] = slot; at[nth] = next; nth++;
            th = next; next += 8;
        }
        call[0] = 0xE8; put_rel(call + 1, site + 1, th);
        poke(site, call, 5);
        sites++;
    }
    plog("exe: DEP fix, %lu stub calls -> %lu import thunks", sites, nth);
    {   /* 2. -client binds local port 0 (the host may already use -port on this PC) */
        static const BYTE old_site[11] = { 0x8B, 0x55, 0x14, 0x52, 0x8D, 0x84, 0x24, 0x98, 0x00, 0x00, 0x00 };
        BYTE c[32], j[11];
        DWORD n = 0, cv = 0x7E3200;
        if (!memcmp((void *)0x4FEB7F, old_site, 11)) {
            memcpy(c + n, "\x8B\x55\x14", 3); n += 3;                         /* mov edx,[ebp+14h] */
            memcpy(c + n, "\x83\x3D\xD0\xE8\x7B\x00\x0A", 7); n += 7;         /* cmp dword [7BE8D0h],10 */
            memcpy(c + n, "\x75\x02\x33\xD2\x52", 5); n += 5;                 /* jne +2; xor edx,edx; push edx */
            memcpy(c + n, "\x8D\x84\x24\x98\x00\x00\x00", 7); n += 7;         /* lea eax,[esp+98h] */
            c[n] = 0xE9; put_rel(c + n + 1, cv + n + 1, 0x4FEB8A); n += 5;
            poke(cv, c, n);
            memset(j, 0x90, sizeof(j)); j[0] = 0xE9; put_rel(j + 1, 0x4FEB80, cv);
            poke(0x4FEB7F, j, 11);
            plog("exe: -client binds :0");
        } else plog("exe: client bind site not as expected - skipped");
    }
    {   /* 3. a second copy on the same PC (FUN_00401800 single-instance check returns at once) */
        BYTE r = 0xC3;
        poke(0x401800, &r, 1);
        plog("exe: single-instance check off");
    }
    {   /* 4. -client: no GameSpy NAT negotiation (natneg servers are gone) */
        BYTE c[96], cl[5];
        DWORD n = 0, cv = 0x7E3240;
        LONG want = (LONG)0x517BE0 - (LONG)0x501711;
        if (*(BYTE *)0x50170C == 0xE8 && *(LONG *)0x50170D == want) {
            memcpy(c + n, "\x83\x3D\xD0\xE8\x7B\x00\x0A\x74\x05", 9); n += 9;    /* cmp [7BE8D0h],10; je client */
            c[n] = 0xE9; put_rel(c + n + 1, cv + n + 1, 0x517BE0); n += 5;        /* jmp original */
            memcpy(c + n, "\x83\xEC\x10", 3); n += 3;                              /* sub esp,10h */
            memcpy(c + n, "\x66\xC7\x04\x24\x02\x00", 6); n += 6;                  /* mov word [esp],AF_INET */
            memcpy(c + n, "\x0F\xB7\x05\x74\xFC\x69\x00", 7); n += 7;              /* movzx eax,word [69FC74h] */
            memcpy(c + n, "\x86\xC4", 2); n += 2;                                  /* xchg ah,al */
            memcpy(c + n, "\x66\x89\x44\x24\x02", 5); n += 5;                      /* mov [esp+2],ax */
            memcpy(c + n, "\xFF\x35\x28\x44\x71\x00", 6); n += 6;                  /* push [714428h] (ip) */
            memcpy(c + n, "\xFF\x15\xF0\x02\x65\x00", 6); n += 6;                  /* call [inet_addr] */
            memcpy(c + n, "\x89\x44\x24\x04", 4); n += 4;                          /* mov [esp+4],eax */
            memcpy(c + n, "\xC7\x44\x24\x08\x00\x00\x00\x00", 8); n += 8;
            memcpy(c + n, "\xC7\x44\x24\x0C\x00\x00\x00\x00", 8); n += 8;
            memcpy(c + n, "\x8B\xC4", 2); n += 2;                                  /* mov eax,esp */
            memcpy(c + n, "\xFF\x74\x24\x28", 4); n += 4;                          /* push [esp+28h] (entry) */
            c[n++] = 0x50;                                                         /* push eax */
            memcpy(c + n, "\xFF\x74\x24\x1C", 4); n += 4;                          /* push [esp+1Ch] (socket) */
            memcpy(c + n, "\x6A\x00", 2); n += 2;                                  /* push 0 */
            c[n] = 0xE8; put_rel(c + n + 1, cv + n + 1, 0x5015F0); n += 5;        /* call 0x5015F0 */
            memcpy(c + n, "\x83\xC4\x20\x33\xC0\xC3", 6); n += 6;                  /* add esp,20h; xor eax,eax; ret */
            poke(cv, c, n);
            cl[0] = 0xE8; put_rel(cl + 1, 0x50170D, cv);
            poke(0x50170C, cl, 5);
            plog("exe: -client skips GameSpy NAT negotiation");
        } else plog("exe: natneg call not as expected - skipped");
    }
}

/* ---------------------------------------------------------------- install */
static void coop_campaign_install(void)
{
    static const BYTE loc_old[5] = { 0x8B, 0x44, 0x24, 0x04, 0x50 };
    static const BYTE tex_old[7] = { 0x8B, 0x4C, 0x24, 0x04, 0x83, 0xEC, 0x24 };
    static const BYTE mc_old[6] = { 0x8B, 0x81, 0xCC, 0x00, 0x00, 0x00 };
    static const BYTE rs_old[6] = { 0x8B, 0x85, 0xA0, 0x00, 0x00, 0x00 };
    DWORD t;
    if (!memcmp((void *)0x5C8FE0, loc_old, 5) && (t = make_tramp(0x5C8FE0, 5)) != 0) {
        g_loc_tramp = t;
        install_jmp(0x5C8FE0, loc_old, 5, (void *)loc_hook, "co-op menu: text lookup (row names)");
    }
    if (!memcmp((void *)0x5D2010, tex_old, 7) && (t = make_tramp(0x5D2010, 7)) != 0) {
        g_tex_orig = (tex_t)(DWORD_PTR)t;
        install_jmp(0x5D2010, tex_old, 7, (void *)tex_hook, "co-op menu: level pictures in the Ready Room");
    }
    {
        DWORD prot;
        DWORD *gs = (DWORD *)0x685944, *rr = (DWORD *)0x685AEC;
        if (*gs == 0x4F59D0 && *rr == 0x4F7280 && VirtualProtect((void *)0x685944, 0x200, PAGE_READWRITE, &prot)) {
            *gs = (DWORD)(DWORD_PTR)game_setup_enter;
            *rr = (DWORD)(DWORD_PTR)ready_room_enter;
            VirtualProtect((void *)0x685944, 0x200, prot, &prot);
            plog("co-op menu: host settings kept on a campaign level (Ready Room / Game Setup)");
        } else plog("co-op menu: screen vtables not as expected - settings not prepared");
    }
    install_jmp(0x44F950, mc_old, 6, (void *)mission_complete_hook, "level end: host moves everyone to the next level");
    install_jmp(0x4DD880, rs_old, 6, (void *)respawn_hook, "respawn next to the team mate / at the last checkpoint");
}
