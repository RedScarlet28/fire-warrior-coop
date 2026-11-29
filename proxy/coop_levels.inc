/* coop_levels.inc - campaign level list and the co-op files made from the player's own game data
 * (included by fw_proxy.c before the file hooks).
 *
 * Campaign order = the campaign table at the end of Data\gui\main.gui (the videos left out). In
 * Data\strings\*.loc "LName <i>" is level i's display name ("THE DROP"), and the single-player
 * level select uses the pictures levelsel<i>a / levelsel<i>b (levelsel00a/b for L00).
 *
 * Generated files, made the first time they are needed (nothing from the game ships with the mod):
 *   CoopMod\levels\<L>.des   co-op copy of a level: 7 clones of the player actor (network slots
 *                            1..7) and 8 MP spawn points around the start (port of
 *                            tools\desedit.py, which documents the format)
 *   CoopMod\gen\main.gui     the menus with a co-op Game Setup screen: 3 rows x 7 levels in place
 *                            of the 3 x 4 MP maps (rows = the game type selector, relabelled)
 */
#define CAMP_N 21
static const char *const g_camp[CAMP_N] = {
    "L00", "L01_a", "L01_b", "L02", "L03_a", "L03_b", "L04",
    "L05_a", "L05_b", "L06", "L07", "L08", "L09", "L10",
    "L11", "L12", "L13", "L14", "L15_a", "L15_b", "L16" };

static int camp_index(const char *lvl)
{
    int i;
    if (!lvl || !lvl[0]) return -1;
    for (i = 0; i < CAMP_N; i++) if (!_stricmp(lvl, g_camp[i])) return i;
    return -1;
}
/* after the last level the campaign starts again (L00 training is followed by L01_a too) */
static const char *camp_next(const char *lvl)
{
    int i = camp_index(lvl);
    return (i < 0 || i >= CAMP_N - 1) ? g_camp[1] : g_camp[i + 1];
}

static BYTE *read_file(const char *path, DWORD *size)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD n, got = 0;
    BYTE *p;
    *size = 0;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    n = GetFileSize(h, NULL);
    p = (n != INVALID_FILE_SIZE && n < 64u << 20) ? (BYTE *)malloc(n + 1) : NULL;
    if (p && (!ReadFile(h, p, n, &got, NULL) || got != n)) { free(p); p = NULL; }
    CloseHandle(h);
    if (p) { p[n] = 0; *size = n; }
    return p;
}

/* writes to <path>.tmp first, so the game never sees half a file */
static int write_file(const char *path, const void *p, DWORD n)
{
    char tmp[MAX_PATH + 24];
    HANDLE h;
    DWORD put = 0;
    BOOL ok;
    sprintf(tmp, "%s.%lu.tmp", path, GetCurrentProcessId());
    h = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    ok = WriteFile(h, p, n, &put, NULL) && put == n;
    CloseHandle(h);
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) { DeleteFileA(tmp); return 0; }
    return 1;
}

static void make_dirs(const char *sub)      /* <game>\CoopMod\<sub> */
{
    char p[MAX_PATH];
    sprintf(p, "%s\\CoopMod", g_game_dir);
    CreateDirectoryA(p, NULL);
    sprintf(p, "%s\\CoopMod\\%s", g_game_dir, sub);
    CreateDirectoryA(p, NULL);
}

#define U16AT(p, o) (*(const WORD *)((const BYTE *)(p) + (o)))
#define U32AT(p, o) (*(const DWORD *)((const BYTE *)(p) + (o)))
#define F32AT(p, o) (*(const float *)((const BYTE *)(p) + (o)))

/* ---------------------------------------------------------------- .des (level descriptor) */
typedef struct {
    BYTE *d; DWORD size, so, ro, cnt;
    DWORD *off;                     /* cnt + 1 record offsets */
    int player, first7, last7, any189;
} des_file;

static const char *des_str(const des_file *f, DWORD o)
{
    DWORD slen = f->ro - f->so;
    if (o >= slen) return "";
    if (!memchr(f->d + f->so + o, 0, slen - o)) return "";
    return (const char *)f->d + f->so + o;
}
static DWORD des_u32(const des_file *f, DWORD i, DWORD o)     /* 0 past the record's end */
{
    return o + 4 <= U16AT(f->d, f->off[i] + 4) ? U32AT(f->d, f->off[i] + o) : 0;
}
static void des_free(des_file *f) { free(f->d); free(f->off); memset(f, 0, sizeof(*f)); }
static int des_parse(des_file *f, const char *path, char *why)
{
    DWORD i, o;
    memset(f, 0, sizeof(*f));
    f->player = f->first7 = f->last7 = -1;
    f->d = read_file(path, &f->size);
    if (!f->d) { strcpy(why, "cannot read the file"); return 0; }
    if (f->size < 16) { strcpy(why, "file too short"); return 0; }
    f->so = U32AT(f->d, 4); f->ro = U32AT(f->d, 8); f->cnt = U32AT(f->d, 12);
    if (U32AT(f->d, 0) != 1 || f->so != 0x10 || f->ro < f->so || f->ro > f->size || f->cnt > 200000) {
        strcpy(why, "unexpected header"); return 0;
    }
    f->off = (DWORD *)malloc((f->cnt + 1) * sizeof(DWORD));
    if (!f->off) { strcpy(why, "out of memory"); return 0; }
    for (i = 0, o = f->ro; i < f->cnt; i++) {
        DWORD sz, t;
        if (o + 6 > f->size) { strcpy(why, "record past the end"); return 0; }
        sz = U16AT(f->d, o + 4);
        if (sz < 6 || o + sz > f->size) { strcpy(why, "bad record size"); return 0; }
        f->off[i] = o;
        t = U32AT(f->d, o);
        if (t == 7) {
            if (f->first7 < 0) f->first7 = (int)i;
            f->last7 = (int)i;
            if (f->player < 0 && sz >= 0x70 && !strcmp(des_str(f, U32AT(f->d, o + 0x6C)), "PlayerActorBase"))
                f->player = (int)i;
        } else if (t == 189) f->any189 = 1;
        o += sz;
    }
    f->off[f->cnt] = o;
    if (o != f->size) { strcpy(why, "records do not end at the end of the file"); return 0; }
    return 1;
}

/* the weapon a co-op player spawns with: the level's own player weapon, else a Tau gun */
static void des_pick_weapon(const des_file *f, char *out, int cap)
{
    static const char *const pref[] = { "pulse", "tau", "carbine", "rail", "burst", "player" };
    const char *pw = "", *first = "";
    DWORD i, k;
    out[0] = 0;
    if (f->player >= 0 && U16AT(f->d, f->off[f->player] + 4) >= 0x54)
        pw = des_str(f, U32AT(f->d, f->off[f->player] + 0x50));
    for (k = 0; k <= sizeof(pref) / sizeof(pref[0]); k++) {
        for (i = 0; i < f->cnt; i++) {
            const char *nm;
            char low[64];
            int j;
            if (U32AT(f->d, f->off[i]) != 0x96) continue;
            nm = des_str(f, des_u32(f, i, 8));
            if (!nm[0]) continue;
            if (!first[0]) first = nm;
            if (k == 0) { if (pw[0] && !strcmp(nm, pw)) goto found; continue; }
            for (j = 0; j < 63 && nm[j]; j++) low[j] = (char)tolower((unsigned char)nm[j]);
            low[j] = 0;
            if (strstr(low, pref[k - 1])) goto found;
            continue;
        found:
            strncpy(out, nm, cap - 1); out[cap - 1] = 0;
            return;
        }
    }
    strncpy(out, first, cap - 1); out[cap - 1] = 0;
}

#define DES_PLAYERS 8
#define DES_SPACING 0.4
static int des_generate(const char *src, const char *dst, char *why)
{
    des_file f;
    BYTE *out = NULL, *q, newstr[1024], clone_rec[512], spawns[DES_PLAYERS][48];
    DWORD slen, end, nlen = 0, psz, tablen, total, i, k, nclones = 0, cnt2, o;
    DWORD clone_name[DES_PLAYERS];
    const BYTE *prec;
    double px, py, pz, yaw, rad;
    if (!des_parse(&f, src, why)) { des_free(&f); return 0; }
    if (f.player < 0) { strcpy(why, "no PlayerActorBase actor"); des_free(&f); return 0; }
    if (f.any189) { strcpy(why, "already has MP spawn points"); des_free(&f); return 0; }
    for (i = (DWORD)f.first7; i <= (DWORD)f.last7; i++)
        if (U32AT(f.d, f.off[i]) != 7) { strcpy(why, "type-7 records are not one block"); des_free(&f); return 0; }
    slen = f.ro - f.so;
    end = slen;
    while (end > 0 && f.d[f.so + end - 1] == 0) end--;
    end++;                                       /* keep the last string's terminator */
    if (end > slen) end = slen;
    prec = f.d + f.off[f.player];
    psz = U16AT(prec, 4);
    if (psz > sizeof(clone_rec)) { strcpy(why, "player record too big"); des_free(&f); return 0; }

    /* new strings at the end of the table (an existing identical string is reused) */
#define ADD_STRING(text, res) do {                                                         \
        const char *t_ = (text);                                                           \
        size_t tl_ = strlen(t_);                                                           \
        DWORD p_;                                                                          \
        (res) = 0xFFFFFFFF;                                                                \
        for (p_ = 0; p_ + tl_ + 1 < end; p_++)                                             \
            if (f.d[f.so + p_] == 0 && !memcmp(f.d + f.so + p_ + 1, t_, tl_) &&           \
                f.d[f.so + p_ + 1 + tl_] == 0) { (res) = p_ + 1; break; }                  \
        if ((res) == 0xFFFFFFFF) {                                                         \
            (res) = end + nlen;                                                            \
            memcpy(newstr + nlen, t_, tl_ + 1); nlen += (DWORD)tl_ + 1;                    \
        }                                                                                  \
    } while (0)

    for (k = 1; k < DES_PLAYERS; k++) {
        char nm[16];
        int exists = 0;
        sprintf(nm, "Player%03lu", k);
        for (i = (DWORD)f.first7; i <= (DWORD)f.last7; i++)
            if (!strcmp(des_str(&f, des_u32(&f, i, 8)), nm)) exists = 1;
        if (exists) continue;
        ADD_STRING(nm, clone_name[nclones]);
        nclones++;
    }
    px = F32AT(prec, 0x10); py = F32AT(prec, 0x14); pz = F32AT(prec, 0x18); yaw = F32AT(prec, 0x24);
    rad = yaw * 3.14159265358979323846 / 180.0;
    for (k = 0; k < DES_PLAYERS; k++) {
        char nm[16];
        DWORD so_;
        double lat = ((double)k - (DES_PLAYERS - 1) / 2.0) * DES_SPACING;
        float v[9];
        BYTE *r = spawns[k];
        sprintf(nm, "MP Spawn %lu", k + 1);
        ADD_STRING(nm, so_);
        memset(r, 0, 48);
        *(DWORD *)(r + 0) = 189; *(WORD *)(r + 4) = 48; *(WORD *)(r + 6) = 1;
        *(DWORD *)(r + 8) = so_; *(LONG *)(r + 0xC) = -1;
        v[0] = (float)(px + cos(rad) * lat); v[1] = (float)py; v[2] = (float)(pz - sin(rad) * lat);
        v[3] = 1.0f; v[4] = 0.0f; v[5] = (float)yaw; v[6] = 0.0f; v[7] = 1.0f;
        memcpy(r + 0x10, v, 8 * sizeof(float));
    }
#undef ADD_STRING

    tablen = end + nlen;
    tablen += (DWORD)(-(LONG)(f.so + tablen)) & 15;
    if (tablen < slen) tablen = slen;
    total = 16 + tablen + (f.size - f.ro) + nclones * psz + DES_PLAYERS * 48;
    out = (BYTE *)calloc(1, total);
    if (!out) { strcpy(why, "out of memory"); des_free(&f); return 0; }
    cnt2 = f.cnt + nclones + DES_PLAYERS;
    *(DWORD *)(out + 0) = 1; *(DWORD *)(out + 4) = f.so; *(DWORD *)(out + 8) = f.so + tablen; *(DWORD *)(out + 12) = cnt2;
    memcpy(out + 16, f.d + f.so, end);
    memcpy(out + 16 + end, newstr, nlen);
    q = out + 16 + tablen;
    /* records: [0, first7) | player | clones | the other type-7 actors | the rest | spawn points */
    memcpy(q, f.d + f.off[0], f.off[f.first7] - f.off[0]); q += f.off[f.first7] - f.off[0];
    memcpy(q, prec, psz); q += psz;
    for (k = 0; k < nclones; k++) {
        memcpy(clone_rec, prec, psz);
        *(DWORD *)(clone_rec + 8) = clone_name[k];
        memcpy(q, clone_rec, psz); q += psz;
    }
    for (i = (DWORD)f.first7; i <= (DWORD)f.last7; i++) {
        DWORD sz = f.off[i + 1] - f.off[i];
        if ((int)i == f.player) continue;
        memcpy(q, f.d + f.off[i], sz); q += sz;
    }
    memcpy(q, f.d + f.off[f.last7 + 1], f.size - f.off[f.last7 + 1]); q += f.size - f.off[f.last7 + 1];
    for (k = 0; k < DES_PLAYERS; k++) { memcpy(q, spawns[k], 48); q += 48; }
    /* self-check: the new file parses end to end */
    for (i = 0, o = f.so + tablen; i < cnt2 && o + 8 <= total; i++) o += U16AT(out, o + 4);
    if ((DWORD)(q - out) != total || i != cnt2 || o != total) {
        strcpy(why, "self-check failed"); free(out); des_free(&f); return 0;
    }
    k = write_file(dst, out, total);
    if (!k) strcpy(why, "cannot write the co-op copy");
    else plog("co-op level file made: %s (%lu records, +%lu player clones, +%d spawn points)", dst, cnt2, nclones, DES_PLAYERS);
    free(out);
    des_free(&f);
    return (int)k;
}

/* ---------------------------------------------------------------- main.gui (menus) */
#define GUI_HDR  0x80
#define GUI_ELEM 0x224
static int g_gui_ready;                 /* CoopMod\gen\main.gui made for this run */
static char g_gui_path[MAX_PATH];

static void put_str(BYTE *rec, DWORD off, DWORD cap, const char *s)
{
    memset(rec + off, 0, cap);
    strncpy((char *)rec + off, s, cap - 1);
}
static int gui_generate(const char *src, const char *dst, char *why)
{
    DWORD size, nscr, o, i, gs = 0, sl = 0, gsn = 0, sln = 0, total, k;
    BYTE *d = read_file(src, &size), *out, *q, *rec;
    if (!d) { strcpy(why, "cannot read Data\\gui\\main.gui"); return 0; }
    nscr = size >= 0x2C ? U32AT(d, 4) : 0;
    for (i = 0, o = 0x2C; i < nscr && o + GUI_HDR <= size; i++) {
        DWORD t = U32AT(d, o), n = U32AT(d, o + 0x54);
        const char *nm = (const char *)d + o + 4;
        if (n > 512) break;
        if (t == 0x71 && !strncmp(nm, "GameSetup", 32)) { gs = o; gsn = n; }
        if (t == 2 && !strncmp(nm, "SelLevel", 32)) { sl = o; sln = n; }
        o += GUI_HDR + n * GUI_ELEM;
    }
    if (!gs || !sl || o > size) { strcpy(why, "Game Setup / level select screen not found"); free(d); return 0; }
    if (gsn != 21 || U32AT(d, gs + 0x4C) != 4 || U32AT(d, gs + 0x50) != 3 || U32AT(d, gs + GUI_HDR + GUI_ELEM + 0) != 18) {
        strcpy(why, "Game Setup screen is not the expected 3 x 4 map grid"); free(d); return 0;
    }
    total = size + (CAMP_N - 12) * GUI_ELEM;
    out = (BYTE *)malloc(total);
    if (!out) { strcpy(why, "out of memory"); free(d); return 0; }
    memcpy(out, d, gs);
    q = out + gs;
    memcpy(q, d + gs, GUI_HDR);
    *(DWORD *)(q + 0x4C) = 7;                         /* columns: 7 levels per row */
    *(DWORD *)(q + 0x50) = 3;                         /* rows: one per game type entry */
    *(DWORD *)(q + 0x54) = 1 + CAMP_N + 8;
    q += GUI_HDR;
    /* element 0: the game type selector, its entries relabelled (see loc_hook) */
    memcpy(q, d + gs + GUI_HDR, GUI_ELEM);
    put_str(q, 8, 0x100, "COOP_GT0,COOP_GT1,COOP_GT2,COOP_GT3");
    q += GUI_ELEM;
    /* 21 map buttons cloned from the first MP map button, with the level select's pictures */
    for (k = 0; k < CAMP_N; k++) {
        const BYTE *srec = NULL;
        memcpy(q, d + gs + GUI_HDR + GUI_ELEM, GUI_ELEM);
        for (i = 0; i < sln; i++) {
            const BYTE *r = d + sl + GUI_HDR + i * GUI_ELEM;
            if (!_strnicmp((const char *)r + 0x138, g_camp[k], 16)) { srec = r; break; }
        }
        if (!srec) { sprintf(why, "level select has no %s", g_camp[k]); free(out); free(d); return 0; }
        memcpy(q + 8, srec + 8, 0x100);               /* label key "LName <i>" */
        memcpy(q + 0x108, srec + 0x108, 0x30);        /* pictures: selected, normal, disabled */
        put_str(q, 0x138, 16, g_camp[k]);             /* the level */
        *(DWORD *)(q + 0x17C) = 64;                   /* drawn 64 x 64 (128 x 128 pictures) */
        *(DWORD *)(q + 0x180) = 64;
        q += GUI_ELEM;
    }
    /* the rest of the screen (name, sliders, accept, ...) unchanged */
    rec = d + gs + GUI_HDR + 13 * GUI_ELEM;
    memcpy(q, rec, 8 * GUI_ELEM);
    for (k = 0; k < 8; k++) {
        /* M_PS_01 names the elements it works with by index ("14 13" = VK, NAME_EDIT): renumber */
        BYTE *e = q + k * GUI_ELEM;
        char *v = (char *)e + 0x138, buf[16] = "", *tok, tmp[17];
        int digits = v[0] != 0;
        for (i = 0; i < 16 && v[i]; i++) if (!isdigit((unsigned char)v[i]) && v[i] != ' ') digits = 0;
        if (!digits) continue;
        memcpy(tmp, v, 16); tmp[16] = 0;
        for (tok = strtok(tmp, " "); tok; tok = strtok(NULL, " ")) {
            DWORD ix = (DWORD)atoi(tok);
            if (ix >= 13) ix += CAMP_N - 12;
            sprintf(buf + strlen(buf), "%s%lu", buf[0] ? " " : "", ix);
        }
        put_str(e, 0x138, 16, buf);
    }
    q += 8 * GUI_ELEM;
    o = gs + GUI_HDR + gsn * GUI_ELEM;
    memcpy(q, d + o, size - o); q += size - o;
    k = (DWORD)(q - out) == total && write_file(dst, out, total);
    if (!k) strcpy(why, "cannot write CoopMod\\gen\\main.gui");
    free(out);
    free(d);
    return (int)k;
}

static int gui_redirect(const char *path, char *out)
{
    size_t n;
    if (!g_gui_ready || !path) return 0;
    n = strlen(path);
    if (n < 13 || (_stricmp(path + n - 13, "\\gui\\main.gui") && _stricmp(path + n - 13, "/gui/main.gui"))) return 0;
    strcpy(out, g_gui_path);
    return 1;
}

static void gui_prepare(void)
{
    char src[MAX_PATH], why[128] = "";
    sprintf(src, "%s\\Data\\gui\\main.gui", g_game_dir);
    sprintf(g_gui_path, "%s\\CoopMod\\gen\\main.gui", g_game_dir);
    make_dirs("gen");
    g_gui_ready = gui_generate(src, g_gui_path, why);
    if (g_gui_ready) plog("co-op menu: %s (Game Setup lists the 21 campaign levels)", g_gui_path);
    else plog("co-op menu NOT made (%s) - the stock MP menu is used", why);
}
