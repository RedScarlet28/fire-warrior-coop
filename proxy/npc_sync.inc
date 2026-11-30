/* npc_sync.inc - host-authoritative sync of campaign characters (included by fw_proxy.c).
 * Design, addresses and wire format: CoopMod\NPC_SYNC.md.
 *
 * Host: runs AI, damage and deaths; every 50 ms sends a snapshot of every campaign character
 *       (type-7 actor index >= 8) to the client over its own UDP socket.
 * Client: skips AI think for synced characters, draws them from the two newest snapshots
 *       (one-interval interpolation), replays host deaths through the game's death routine,
 *       sends its hits on characters to the host and ignores damage done by characters.
 */
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <winsock2.h>
#include <math.h>
#pragma comment(lib, "ws2_32.lib")

#define NS_MAGIC      0x53435746u          /* 'FWCS' */
#define NS_VERSION    1
#define NS_HELLO      1
#define NS_SNAP       2
#define NS_HIT        3
#define NS_PPOS       4                    /* sender's own player position, float[3] */
#define NS_SHOT       5                    /* a character fired: aim matrix */
#define NS_LEVEL      6                    /* host: the level ends, load this one {DWORD id; char level[16]} */
#define NS_MAX        256                  /* type-7 actors tracked */
#define NS_PER_DGRAM  14
#define NS_FIRST      8                    /* 0..7 are the player actors */

#pragma pack(push, 1)
typedef struct { DWORD magic; BYTE ver, type; WORD len; DWORD seq, ms; } ns_hdr;
typedef struct {
    WORD idx, flags; DWORD name; LONG health;
    float rot[9], pos[3];
    LONG anim0, anim1; float aspd0, aspd1;
    WORD shots, weapon; DWORD state;
} ns_rec;                                   /* 84 bytes */
typedef struct { DWORD level, snap; WORD part, count; } ns_snaphdr;
typedef struct { DWORD id; WORD idx, kind; DWORD name; LONG damage; } ns_hit;
#pragma pack(pop)

#define NSF_VISIBLE 1
#define NSF_DEAD    2
#define NSF_THINK   4
#define NSF_B154    8

static int g_ns_enabled = 1, g_ns_port = 6510, g_ns_host;     /* g_ns_host: 1 host, 0 client */
static float g_npc_dmg_mult = 2.5f;          /* coop.ini npc_damage (NPC hits on players) */
static float g_npc_hp_mult = 1.0f;           /* coop.ini npc_health (NPC health, host) */
static DWORD g_ns_hp_done[NS_MAX];           /* host: actor whose health was scaled, per slot */
static DWORD g_ns_dead_ms[NS_MAX], g_ns_dead_actor[NS_MAX];  /* client: when the death was seen */
static char g_ns_host_ip[64];
static SOCKET g_ns_sock = INVALID_SOCKET;
static struct sockaddr_in g_ns_peer;          /* host: the client (once heard); client: the host */
static volatile LONG g_ns_have_peer;
static CRITICAL_SECTION g_ns_cs;
static volatile LONG g_ns_ready;

/* client side: two newest records per actor */
/* hist samples carry the animation state too: the client shows the animation from the same
 * moment as the (delayed) position, so legs stop / start with the body (no sliding) */
typedef struct { DWORD hms; float rot[9], pos[3]; LONG a0, a1; float s0, s1; DWORD state; WORD flags; } ns_sample;
#define NS_HIST 8
typedef struct { ns_rec prev, cur; DWORD t_prev, t_cur; int have; WORD shots_done; int shots_init; DWORD dead_done;
                 LONG last_a0, last_a1; DWORD anim_actor;
                 ns_sample hist[NS_HIST]; int hn, hhead; } ns_slot;
static int arm_watch(DWORD addr, const char *label);
static volatile LONG g_ns_clock_off_set; static LONG g_ns_clock_off;    /* local ms - host ms, smallest seen */
static float g_ns_last_pos[256][3]; static DWORD g_ns_last_ms[256], g_ns_last_actor[256];
static volatile LONG g_ns_drift_n, g_ns_jump_n; static float g_ns_drift_max;
static DWORD g_ns_watch_ms;
static float g_ns_snap_iv = 50.0f;                 /* client: average ms between host snapshots */
static LONG g_ns_delay = 100;                      /* client: render this many ms behind the host */
static float g_ns_last_d[256][3];                  /* client: last per-apply displacement */
static volatile LONG g_ns_rev_n, g_ns_clamp_n, g_ns_apply_n;
static LONG g_ns_anim_delayed;                     /* client: applies that took the animation from history */
static LONG g_ns_fps_frames; static DWORD g_ns_fps_ms;
static volatile LONG g_ns_pass_n, g_ns_state_fix_n;
static volatile LONG g_ns_drive_n, g_ns_drive_miss, g_ns_drive_fault;   /* client: actor updates run by the proxy */
static DWORD g_ns_pl_upd[8], g_ns_pl_actor[8];                             /* updates seen per player slot */
static BYTE g_ns_no_drive[NS_MAX];
static volatile LONG g_ns_body_n, g_ns_body_stale, g_ns_pl_body_stale;  /* draw-time body refreshes, stale ones */
static float g_ns_body_max;   /* client: applies outside the actor update; states forced to 0 */
static ns_slot g_ns_slot[NS_MAX];
static volatile LONG g_ns_last_snap_ms;

/* host side */
static WORD g_ns_shots[NS_MAX];
static DWORD g_ns_snap_id, g_ns_seq;
typedef struct { DWORD id; WORD idx, kind; DWORD name; LONG damage; } ns_pending_hit;
typedef struct { DWORD id; WORD idx, pad; DWORD name; float m[16]; } ns_shot;
static ns_pending_hit g_ns_hitq[64];
static volatile LONG g_ns_hitq_n;
static DWORD g_ns_seen_hits[256];
static int g_ns_seen_pos;

/* stats */
static volatile LONG g_ns_tx_snap, g_ns_rx_snap, g_ns_rx_rec, g_ns_bad_name, g_ns_hits_tx, g_ns_hits_rx,
    g_ns_hits_applied, g_ns_deaths_replayed, g_ns_dropped_npc_dmg;

static DWORD ns_fnv(const char *s)
{
    DWORD h = 2166136261u;
    while (s && *s) { h ^= (BYTE)*s++; h *= 16777619u; }
    return h;
}
static DWORD ns_name_hash(DWORD actor)
{
    DWORD rec = rd(actor + 0x134), j;
    char nm[64];
    nm[0] = 0;
    for (j = 2; j <= 8 && rec && strlen(nm) < 2; j++) printable_str(rd(rec + j * 4), nm, sizeof(nm));
    return ns_fnv(nm);
}
/* Cached copy of the type-7 list and name hashes (rd() costs a VirtualQuery; the hooks run for
 * every actor every frame). Refreshed when the list changes or every 500 ms, game thread only.
 * The mission object and its list are live game memory while the mission pointer is set. */
static DWORD g_ns_list[NS_MAX], g_ns_hash[NS_MAX], g_ns_ord[NS_MAX], g_ns_n, g_ns_l3, g_ns_mis, g_ns_refresh_ms;
static int g_ns_map[NS_MAX];                 /* client: my list index -> host list index, -1 none */
static volatile LONG g_ns_mapped, g_ns_unmapped, g_ns_map_dirty, g_ns_slot_resets, g_ns_shots_tx, g_ns_shots_rx, g_ns_shots_fired;
static ns_shot g_ns_shotq[32];
static volatile LONG g_ns_shotq_n;
static void ns_client_shots(void);
static DWORD g_ns_seen_shots[64], g_ns_seen_shot_pos;
static DWORD g_ns_shot_actor[NS_MAX], g_ns_unm_logged[NS_MAX], g_ns_upd_ms[NS_MAX];          /* host: which character g_ns_shots[i] counts for */
static void ns_rebuild_map(void);
static void ns_refresh(void)
{
    DWORD mis = *(volatile DWORD *)0x7BE7E0, l3, n, i, now = GetTickCount();
    if (!mis) { g_ns_n = 0; g_ns_mis = 0; return; }
    l3 = *(volatile DWORD *)(DWORD_PTR)(mis + 0x9C);
    n = *(volatile DWORD *)(DWORD_PTR)(mis + 0x64);
    if (n > NS_MAX) n = NS_MAX;
    if (!l3) n = 0;
    if (mis == g_ns_mis && l3 == g_ns_l3 && n == g_ns_n && now - g_ns_refresh_ms < 500) {
        if (!g_ns_host && g_ns_map_dirty) { g_ns_map_dirty = 0; ns_rebuild_map(); }
        return;
    }
    g_ns_mis = mis; g_ns_l3 = l3; g_ns_refresh_ms = now;
    for (i = 0; i < n; i++) {
        DWORD a = *(volatile DWORD *)(DWORD_PTR)(l3 + 4 * i), j, k = 0;
        g_ns_list[i] = a;
        g_ns_hash[i] = a ? ns_name_hash(a) : 0;          /* recomputed: records can be reused */
        for (j = 0; j < i; j++) if (g_ns_hash[j] == g_ns_hash[i]) k++;
        g_ns_ord[i] = k;
    }
    for (; i < NS_MAX; i++) { g_ns_list[i] = 0; g_ns_hash[i] = 0; g_ns_ord[i] = 0; }
    g_ns_n = n;
    if (g_ns_host) {
        static WORD tmp[NS_MAX];
        DWORD j;
        for (i = 0; i < NS_MAX; i++) {
            DWORD a = g_ns_list[i];
            tmp[i] = 0;
            if (!a) continue;
            if (g_ns_shot_actor[i] == a) { tmp[i] = g_ns_shots[i]; continue; }
            for (j = 0; j < NS_MAX; j++) if (g_ns_shot_actor[j] == a) { tmp[i] = g_ns_shots[j]; break; }
        }
        for (i = 0; i < NS_MAX; i++) { g_ns_shots[i] = tmp[i]; g_ns_shot_actor[i] = g_ns_list[i]; }
    } else {
        g_ns_map_dirty = 0;
        ns_rebuild_map();
    }
}
static int ns_index_of(DWORD actor)
{
    DWORD i;
    if (!actor) return -1;
    ns_refresh();
    for (i = 0; i < g_ns_n; i++) if (g_ns_list[i] == actor) return (int)i;
    return -1;
}
static DWORD ns_hash_at(int idx) { return (idx >= 0 && idx < NS_MAX) ? g_ns_hash[idx] : 0; }
static int ns_active(void) { return g_ns_ready && g_ns_enabled && g_coop_level && *(volatile DWORD *)VA_GAME_TYPE == 4; }
static DWORD ns_hash_at(int idx);
static DWORD ns_level_hash(void)          /* from the cache */
{
    return g_ns_n * 2654435761u ^ ns_hash_at(NS_FIRST);
}

static float g_ns_peer_pos[3];
static volatile LONG g_ns_peer_pos_ms;
static int ns_peer_player_pos(float *out)
{
    if (!g_ns_peer_pos_ms || GetTickCount() - (DWORD)g_ns_peer_pos_ms > 3000) return 0;
    out[0] = g_ns_peer_pos[0]; out[1] = g_ns_peer_pos[1]; out[2] = g_ns_peer_pos[2];
    return 1;
}
static void ns_on_ppos(const char *buf, int n)
{
    const ns_hdr *h = (const ns_hdr *)buf;
    if (h->type != NS_PPOS || h->len != 12) return;
    memcpy(g_ns_peer_pos, buf + sizeof(ns_hdr), 12);
    InterlockedExchange(&g_ns_peer_pos_ms, (LONG)GetTickCount());
}
static void ns_send(int type, const void *payload, int len);
static void ns_send_ppos(void)
{
    DWORD mis = *(volatile DWORD *)0x7BE7E0, me = mis ? *(DWORD *)(DWORD_PTR)(mis + 0x4F8) : 0;
    if (me && mem_ok(me + 0x34, 12)) ns_send(NS_PPOS, (void *)(DWORD_PTR)(me + 0x34), 12);
}
static void coop_level_from_host(const char *lvl);
#pragma pack(push, 1)
typedef struct { DWORD id; char level[16]; } ns_level;
#pragma pack(pop)
static ns_level g_ns_lvl;
static volatile LONG g_ns_lvl_left;
static DWORD g_ns_lvl_ms, g_ns_lvl_seen;
static void ns_send(int type, const void *payload, int len);
static void ns_send_level(const char *lvl)       /* sent now and 10 more times, 250 ms apart */
{
    g_ns_lvl.id = GetTickCount() | 1;
    memset(g_ns_lvl.level, 0, 16);
    strncpy(g_ns_lvl.level, lvl, 16);
    ns_send(NS_LEVEL, &g_ns_lvl, sizeof(g_ns_lvl));
    g_ns_lvl_ms = GetTickCount();
    InterlockedExchange(&g_ns_lvl_left, 10);
    plog("npc sync: level change %s sent to the client%s", lvl, g_ns_have_peer ? "" : " (no client known yet)");
}
static void ns_send(int type, const void *payload, int len)
{
    char buf[1400];
    ns_hdr *h = (ns_hdr *)buf;
    if (g_ns_sock == INVALID_SOCKET || !g_ns_have_peer || len > (int)(sizeof(buf) - sizeof(ns_hdr))) return;
    h->magic = NS_MAGIC; h->ver = NS_VERSION; h->type = (BYTE)type; h->len = (WORD)len;
    h->seq = ++g_ns_seq; h->ms = GetTickCount();
    memcpy(buf + sizeof(ns_hdr), payload, len);
    sendto(g_ns_sock, buf, (int)sizeof(ns_hdr) + len, 0, (struct sockaddr *)&g_ns_peer, sizeof(g_ns_peer));
}

/* ---------------------------------------------------------------- host: snapshots */
static void ns_fill(ns_rec *r, DWORD a, int idx)
{
    DWORD ctl = *(DWORD *)(DWORD_PTR)(a + 0x16C), k;
    float *m = (float *)(DWORD_PTR)(a + 4);
    memset(r, 0, sizeof(*r));
    r->idx = (WORD)idx;
    r->name = ns_hash_at(idx);
    r->health = *(LONG *)(DWORD_PTR)(a + 0x1A8);
    r->flags = (WORD)((g_ns_ord[idx] & 0xFF) << 8 |
                      (*(BYTE *)(DWORD_PTR)(a + 0x200) ? NSF_VISIBLE : 0) |
                      (*(BYTE *)(DWORD_PTR)(a + 0x1B0) ? NSF_DEAD : 0) |
                      (*(BYTE *)(DWORD_PTR)(a + 0x3C4) ? NSF_THINK : 0) |
                      (*(BYTE *)(DWORD_PTR)(a + 0x154) ? NSF_B154 : 0));
    for (k = 0; k < 3; k++) {
        r->rot[k] = m[k]; r->rot[3 + k] = m[4 + k]; r->rot[6 + k] = m[8 + k]; r->pos[k] = m[12 + k];
    }
    r->anim0 = *(LONG *)(DWORD_PTR)(a + 0x148); r->anim1 = *(LONG *)(DWORD_PTR)(a + 0x14C);
    if (ctl) { r->aspd0 = *(float *)(DWORD_PTR)(ctl + 0x144); r->aspd1 = *(float *)(DWORD_PTR)(ctl + 0x148); }
    r->shots = g_ns_shots[idx];
    r->weapon = (WORD)*(DWORD *)(DWORD_PTR)(a + 0x188);
    r->state = *(DWORD *)(DWORD_PTR)(a + 0x11C);
}
static void ns_host_snapshot(void)
{
    DWORD i, lvl;
    char buf[sizeof(ns_snaphdr) + NS_PER_DGRAM * sizeof(ns_rec)];
    ns_snaphdr *sh = (ns_snaphdr *)buf;
    ns_rec *rec = (ns_rec *)(buf + sizeof(ns_snaphdr));
    WORD part = 0, cnt = 0;
    if (!g_ns_have_peer) return;
    ns_refresh();
    lvl = ns_level_hash();
    g_ns_snap_id++;
    for (i = NS_FIRST; i < g_ns_n; i++) {
        DWORD a = g_ns_list[i];
        if (!a) continue;
        if (g_ns_hp_done[i] != a && !*(BYTE *)(DWORD_PTR)(a + 0x1B0) && *(LONG *)(DWORD_PTR)(a + 0x1A8) > 0) {
            g_ns_hp_done[i] = a;                       /* difficulty: once per character */
            if (g_npc_hp_mult != 1.0f) {
                LONG hp = (LONG)(*(LONG *)(DWORD_PTR)(a + 0x1A8) * g_npc_hp_mult + 0.5f);
                *(LONG *)(DWORD_PTR)(a + 0x1A8) = hp > 0 ? hp : 1;
            }
        }
        ns_fill(&rec[cnt++], a, (int)i);
        if (cnt == NS_PER_DGRAM) {
            sh->level = lvl; sh->snap = g_ns_snap_id; sh->part = part++; sh->count = cnt;
            ns_send(NS_SNAP, buf, (int)(sizeof(ns_snaphdr) + cnt * sizeof(ns_rec)));
            cnt = 0;
        }
    }
    if (cnt) {
        sh->level = lvl; sh->snap = g_ns_snap_id; sh->part = part; sh->count = cnt;
        ns_send(NS_SNAP, buf, (int)(sizeof(ns_snaphdr) + cnt * sizeof(ns_rec)));
    }
    InterlockedIncrement(&g_ns_tx_snap);
}

static DWORD g_ns_death_info[32];               /* zeroed damage info for the death routine */
static void ns_call_death(DWORD actor)
{
    __asm {
        pushad
        mov esi, actor
        mov eax, offset g_ns_death_info
        mov ecx, 45DBC0h
        call ecx
        popad
    }
}

static void ns_host_apply_hits(void)
{
    ns_pending_hit q[64];
    LONG n, i;
    EnterCriticalSection(&g_ns_cs);
    n = g_ns_hitq_n; if (n > 64) n = 64;
    memcpy(q, g_ns_hitq, n * sizeof(q[0]));
    g_ns_hitq_n = 0;
    LeaveCriticalSection(&g_ns_cs);
    for (i = 0; i < n; i++) {
        DWORD a;
        ns_refresh();
        if (q[i].idx >= g_ns_n) continue;
        a = g_ns_list[q[i].idx];
        if (!a || ns_hash_at(q[i].idx) != q[i].name) { InterlockedIncrement(&g_ns_bad_name); continue; }
        if (*(BYTE *)(DWORD_PTR)(a + 0x1B0) || *(LONG *)(DWORD_PTR)(a + 0x1A8) <= 0) continue;
        *(LONG *)(DWORD_PTR)(a + 0x1A8) -= q[i].damage;
        InterlockedIncrement(&g_ns_hits_applied);
        if (g_ns_hits_applied <= 20)
            plog("npc sync: hit applied to #%u (%s damage %ld) -> health %ld", q[i].idx, q[i].kind ? "splash" : "direct",
                 q[i].damage, *(LONG *)(DWORD_PTR)(a + 0x1A8));
        if (*(LONG *)(DWORD_PTR)(a + 0x1A8) <= 0) ns_call_death(a);
    }
}

/* ---------------------------------------------------------------- client: identity map */
static void ns_rebuild_map(void)
{
    DWORD i, j;
    LONG ok = 0, miss = 0;
    EnterCriticalSection(&g_ns_cs);
    for (i = 0; i < NS_MAX; i++) g_ns_map[i] = -1;
    for (i = NS_FIRST; i < g_ns_n; i++) {
        if (!g_ns_list[i]) continue;
        /* same index first (the usual case), then any host record with the same name+ordinal */
        DWORD best_t = 0;
        if (g_ns_slot[i].have && g_ns_slot[i].cur.name == g_ns_hash[i] && (DWORD)(g_ns_slot[i].cur.flags >> 8) == g_ns_ord[i]
            && GetTickCount() - g_ns_slot[i].t_cur < 1000) {
            g_ns_map[i] = (int)i; ok++; continue;
        }
        for (j = NS_FIRST; j < NS_MAX; j++)
            if (g_ns_slot[j].have && g_ns_slot[j].cur.name == g_ns_hash[i] && (DWORD)(g_ns_slot[j].cur.flags >> 8) == g_ns_ord[i]
                && GetTickCount() - g_ns_slot[j].t_cur < 1000 && g_ns_slot[j].t_cur >= best_t) {
                g_ns_map[i] = (int)j; best_t = g_ns_slot[j].t_cur;
            }
        if (g_ns_map[i] < 0) {
            static int nlog;
            miss++;
            if (nlog < 80) {
                DWORD rec = rd(g_ns_list[i] + 0x134), q;
                char nm[64];
                nm[0] = 0;
                for (q = 2; q <= 8 && rec && strlen(nm) < 2; q++) printable_str(rd(rec + q * 4), nm, sizeof(nm));
                for (j = NS_FIRST; j < NS_MAX; j++) if (g_ns_slot[j].have && g_ns_slot[j].cur.name == g_ns_hash[i]) break;
                if (!(g_ns_unm_logged[i] == g_ns_list[i])) {
                    g_ns_unm_logged[i] = g_ns_list[i]; nlog++;
                    plog("npc sync: unmatched #%lu \"%s\" ord %lu dead %u health %ld - host record with that name: %s", i, nm, g_ns_ord[i],
                         *(BYTE *)(DWORD_PTR)(g_ns_list[i] + 0x1B0), *(LONG *)(DWORD_PTR)(g_ns_list[i] + 0x1A8),
                         j < NS_MAX ? (GetTickCount() - g_ns_slot[j].t_cur < 1000 ? "fresh, other ordinal" : "stale") : "none");
                }
            }
        } else ok++;
    }
    LeaveCriticalSection(&g_ns_cs);
    if (ok != g_ns_mapped || miss != g_ns_unmapped) {
        static int logged;
        if (logged++ < 60) plog("npc sync: %ld characters matched to the host, %ld without a host record", ok, miss);
    }
    InterlockedExchange(&g_ns_mapped, ok);
    InterlockedExchange(&g_ns_unmapped, miss);
}

/* ---------------------------------------------------------------- client: apply */
static void ns_lerp_rec(const ns_rec *a, const ns_rec *b, float t, float *rot, float *pos)
{
    int k;
    for (k = 0; k < 9; k++) rot[k] = a->rot[k] + (b->rot[k] - a->rot[k]) * t;
    for (k = 0; k < 3; k++) pos[k] = a->pos[k] + (b->pos[k] - a->pos[k]) * t;
    for (k = 0; k < 3; k++) {                       /* renormalise each row */
        float *r = rot + 3 * k, l = (float)sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        if (l > 1e-4f) { r[0] /= l; r[1] /= l; r[2] /= l; }
    }
}
/* Animation layers actor+0x148 / +0x14C index the actor's animation set (+0x144); the set keeps
 * per layer the playing animation, its time and blend (set+8+layer*0xE8, FUN_004113F0). Writing
 * the index alone left the set playing the old animation (stuck poses). Change layers the way the
 * AI does: FUN_0045DD20(anim, 0, layer), edi = actor. With actor+0x126 set for the call it starts
 * the animation at once (forced) and skips the stand/crouch hand-off to the AI controller, which
 * does not think on the client. -1 = layer off. */
static volatile LONG g_ns_anim_calls;
static void ns_sync_anim(DWORD a, int layer, LONG anim)
{
    LONG cur = *(LONG *)(DWORD_PTR)(a + 0x148 + 4 * layer);
    BYTE old;
    DWORD set = *(DWORD *)(DWORD_PTR)(a + 0x144);
    if (anim == cur || !set) return;
    if (anim < 0) { *(LONG *)(DWORD_PTR)(a + 0x148 + 4 * layer) = -1; return; }
    if (anim >= *(LONG *)(DWORD_PTR)(set + 0x1D8)) return;           /* not in this character's set */
    old = *(BYTE *)(DWORD_PTR)(a + 0x126);
    *(BYTE *)(DWORD_PTR)(a + 0x126) = 1;
    __asm {
        pushad
        mov edi, a
        push layer
        push 0
        push anim
        mov eax, 45DD20h
        call eax
        popad
    }
    *(BYTE *)(DWORD_PTR)(a + 0x126) = old;
    InterlockedIncrement(&g_ns_anim_calls);
}
/* FUN_004118C0 (called by the AI movement FUN_0048EB70) turns the walk animation's root motion
 * into the character's movement and then zeroes the root bone's x/z translation in the pose
 * ([shape+0x1C] + bone*0x40 + 0x30 / +0x38, bone = **(set+0x1E8)). The client does not run the AI
 * for synced characters, so the root drift stayed in the drawn body: it walked ahead of its
 * position and snapped back every cycle. Do the zeroing here (after the animation step 0x459E6E,
 * before the bone build at 0x459FE4). */
static volatile LONG g_ns_root_n;
static void ns_strip_root_motion(DWORD a)
{
    DWORD set = *(DWORD *)(DWORD_PTR)(a + 0x144), shape, bl, bone;
    float *b;
    if (!set || (!*(DWORD *)(DWORD_PTR)(set + 0x68) && !*(DWORD *)(DWORD_PTR)(set + 0x68 + 0xE8))) return;
    shape = *(DWORD *)(DWORD_PTR)(set + 4);
    bl = *(DWORD *)(DWORD_PTR)(set + 0x1E8);
    if (!shape || !bl || !*(DWORD *)(DWORD_PTR)(shape + 0x1C)) return;
    bone = *(DWORD *)(DWORD_PTR)bl;
    if (bone > 255) return;
    b = (float *)(DWORD_PTR)(*(DWORD *)(DWORD_PTR)(shape + 0x1C) + bone * 0x40);
    if (b[12] != 0.0f || b[14] != 0.0f) InterlockedIncrement(&g_ns_root_n);
    b[12] = 0.0f;
    b[14] = 0.0f;
}
static void ns_client_apply(DWORD a, int myidx)
{
    ns_slot s;
    int idx = g_ns_map[myidx];                  /* host slot */
    DWORD now = GetTickCount(), ctl, w;
    float rot[9], pos[3], t;
    float *m = (float *)(DWORD_PTR)(a + 4);
    int k;
    LONG an0, an1; float sp0, sp1; DWORD st; WORD fl;
    if (idx < 0) return;
    EnterCriticalSection(&g_ns_cs);
    s = g_ns_slot[idx];
    LeaveCriticalSection(&g_ns_cs);
    if (!s.have || now - s.t_cur > 2000) return;
    if (s.cur.name != ns_hash_at(myidx)) { InterlockedIncrement(&g_ns_bad_name); g_ns_map_dirty = 1; return; }
    *(BYTE *)(DWORD_PTR)(a + 0x200) = (s.cur.flags & NSF_VISIBLE) ? 1 : 0;
    if (s.cur.flags & NSF_DEAD) {
        if (g_ns_dead_actor[myidx] != a) { g_ns_dead_actor[myidx] = a; g_ns_dead_ms[myidx] = now; }
        if (!*(BYTE *)(DWORD_PTR)(a + 0x1B0) && g_ns_slot[idx].dead_done != a) {
            g_ns_slot[idx].dead_done = a;
            *(LONG *)(DWORD_PTR)(a + 0x1A8) = s.cur.health > 0 ? 0 : s.cur.health;
            ns_call_death(a);
            InterlockedIncrement(&g_ns_deaths_replayed);
            if (g_ns_deaths_replayed <= 20) plog("npc sync: death of #%d replayed from the host", idx);
        }
        return;                                       /* corpses keep their own death animation */
    }
    if (*(BYTE *)(DWORD_PTR)(a + 0x1B0)) return;     /* dead here but not on the host: cannot revive */
    ns_strip_root_motion(a);
    *(LONG *)(DWORD_PTR)(a + 0x1A8) = s.cur.health;
    an0 = s.cur.anim0; an1 = s.cur.anim1; sp0 = s.cur.aspd0; sp1 = s.cur.aspd1; st = s.cur.state; fl = s.cur.flags;
    if (s.hn >= 2 && g_ns_clock_off_set) {
        /* render 100 ms (two snapshots) behind the host, between the two samples around that time */
        DWORD rt = now - (DWORD)g_ns_clock_off - (DWORD)g_ns_delay;
        int n = s.hn, q, newest = (s.hhead + NS_HIST - 1) % NS_HIST, oldest = (s.hhead + NS_HIST - n) % NS_HIST;
        const ns_sample *A = &s.hist[oldest], *B = A;
        if ((LONG)(rt - s.hist[newest].hms) >= 0) { A = B = &s.hist[newest]; InterlockedIncrement(&g_ns_clamp_n); }
        else if ((LONG)(rt - s.hist[oldest].hms) > 0) {
            for (q = 1; q < n; q++) {
                const ns_sample *b = &s.hist[(oldest + q) % NS_HIST];
                if ((LONG)(b->hms - rt) >= 0) { B = b; A = &s.hist[(oldest + q - 1) % NS_HIST]; break; }
            }
        }
        t = (B->hms != A->hms) ? (float)(LONG)(rt - A->hms) / (float)(LONG)(B->hms - A->hms) : 1.0f;
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        {
            ns_rec ra, rb;
            memcpy(ra.rot, A->rot, sizeof(ra.rot)); memcpy(ra.pos, A->pos, sizeof(ra.pos));
            memcpy(rb.rot, B->rot, sizeof(rb.rot)); memcpy(rb.pos, B->pos, sizeof(rb.pos));
            ns_lerp_rec(&ra, &rb, t, rot, pos);
        }
        {   /* animation from the sample nearest the shown moment */
            const ns_sample *S = t < 0.5f ? A : B;
            an0 = S->a0; an1 = S->a1; sp0 = S->s0; sp1 = S->s1; st = S->state; fl = S->flags;
            g_ns_anim_delayed++;
        }
    } else {
        t = (s.have > 1 && s.t_cur > s.t_prev) ? (float)(now - s.t_cur) / (float)(s.t_cur - s.t_prev) : 1.0f;
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        ns_lerp_rec(s.have > 1 ? &s.prev : &s.cur, &s.cur, t, rot, pos);
    }
    /* diagnostics: did anything else move this character since our last write? did our target jump? */
    if (myidx < 256 && g_ns_last_actor[myidx] == a && now - g_ns_last_ms[myidx] < 250) {
        float *lp = g_ns_last_pos[myidx], dx = m[12] - lp[0], dy = m[13] - lp[1], dz = m[14] - lp[2];
        float drift = (float)sqrt(dx * dx + dy * dy + dz * dz);
        float jx = pos[0] - lp[0], jy = pos[1] - lp[1], jz = pos[2] - lp[2], jump = (float)sqrt(jx * jx + jy * jy + jz * jz);
        if (drift > 0.25f) {
            LONG c = InterlockedIncrement(&g_ns_drift_n);
            if (drift > g_ns_drift_max) g_ns_drift_max = drift;
            if (c <= 25) plog("npc sync: #%d (host #%d) was moved %.2f m by something else since our write %lu ms ago", myidx, idx, drift, now - g_ns_last_ms[myidx]);
            if (now - g_ns_watch_ms > 8000 && arm_watch(a + 0x34, "npc position")) {
                g_ns_watch_ms = now;
                plog("npc sync: watching writes to #%d's position for 1 s", myidx);
            }
        }
        InterlockedIncrement(&g_ns_apply_n);
        {
            /* back-and-forth: this step points against the last one */
            float *ld = g_ns_last_d[myidx], l1 = (float)sqrt(ld[0] * ld[0] + ld[1] * ld[1] + ld[2] * ld[2]);
            if (jump > 0.15f && l1 > 0.15f && (jx * ld[0] + jy * ld[1] + jz * ld[2]) < -0.5f * jump * l1) {
                LONG c = InterlockedIncrement(&g_ns_rev_n);
                if (c <= 25) plog("npc sync: #%d (host #%d) stepped back %.2f m after %.2f m (samples %d, t %.2f, delay %ld ms, snapshot every %.0f ms)",
                                  myidx, idx, jump, l1, s.hn, t, g_ns_delay, g_ns_snap_iv);
            }
            ld[0] = jx; ld[1] = jy; ld[2] = jz;
        }
        if (jump > 0.75f && InterlockedIncrement(&g_ns_jump_n) <= 25)
            plog("npc sync: #%d (host #%d) target jumped %.2f m in %lu ms (samples %d, t %.2f, record ms %lu)",
                 myidx, idx, jump, now - g_ns_last_ms[myidx], s.hn, t, s.t_cur - s.t_prev);
    }
    for (k = 0; k < 3; k++) { m[k] = rot[k]; m[4 + k] = rot[3 + k]; m[8 + k] = rot[6 + k]; m[12 + k] = pos[k]; }
    memcpy((void *)(DWORD_PTR)(a + 0x48), (void *)(DWORD_PTR)(a + 4), 0x40);
    if (myidx < 256) {
        g_ns_last_pos[myidx][0] = pos[0]; g_ns_last_pos[myidx][1] = pos[1]; g_ns_last_pos[myidx][2] = pos[2];
        g_ns_last_ms[myidx] = now; g_ns_last_actor[myidx] = a;
    }
    ns_sync_anim(a, 0, an0);
    ns_sync_anim(a, 1, an1);
    *(BYTE *)(DWORD_PTR)(a + 0x154) = (fl & NSF_B154) ? 1 : 0;
    *(DWORD *)(DWORD_PTR)(a + 0x11C) = st;
    ctl = *(DWORD *)(DWORD_PTR)(a + 0x16C);
    if (ctl) { *(float *)(DWORD_PTR)(ctl + 0x144) = sp0; *(float *)(DWORD_PTR)(ctl + 0x148) = sp1; }
    if (s.cur.weapon < 4 && *(DWORD *)(DWORD_PTR)(a + 0x174 + 4 * s.cur.weapon)) *(DWORD *)(DWORD_PTR)(a + 0x188) = s.cur.weapon;
    /* shots: one trigger pull per frame until caught up with the host's counter */
    if (!s.shots_init) { g_ns_slot[idx].shots_done = s.cur.shots; g_ns_slot[idx].shots_init = 1; }
    else if (s.shots_done != s.cur.shots) {
        DWORD cw = *(DWORD *)(DWORD_PTR)(a + 0x188);
        w = cw < 4 ? *(DWORD *)(DWORD_PTR)(a + 0x174 + 4 * cw) : 0;
        (void)w;                                  /* shots come as NS_SHOT events (aim matrix) */
        g_ns_slot[idx].shots_done++;
    }
}

/* ---------------------------------------------------------------- engine hook entry points */
/* 0x459F54 hook: nonzero = run the AI think for this actor */
static DWORD __cdecl ns_should_think(DWORD actor)
{
    int idx;
    if (!ns_active() || g_ns_host) return 1;
    idx = ns_index_of(actor);
    if (idx < NS_FIRST || g_ns_map[idx] < 0) return 1;          /* no host record: own AI */
    idx = g_ns_map[idx];
    if (!g_ns_slot[idx].have || GetTickCount() - g_ns_slot[idx].t_cur > 2000) return 1;   /* host silent: fall back */
    if (g_ns_slot[idx].cur.name != ns_hash_at(ns_index_of(actor))) return 1;               /* map out of date */
    return 0;
}
/* 0x459F71 hook: after the actor's movement step */
static void game_thread_tick(void);
static void noclip_after_move(DWORD actor);
/* Client: the game leaves dormant characters out of its update (the host's encounter triggers
 * woke the human squads; the client's copies of those triggers never fire), so their body
 * transform and animation clock never ran - only the position moved (pop back, sliding legs).
 * Run their own actor update (cActor vtable 3); the AI think inside stays off for them. */
static volatile LONG g_ns_corpse_n;
static int ns_drive_update(DWORD a, int i)
{
    int h = g_ns_map[i], before = g_ns_upd_ms[i];
    DWORD fn;
    if (h < 0 || g_ns_no_drive[i] || !g_ns_slot[h].have) return 0;
    if ((g_ns_slot[h].cur.flags & NSF_DEAD) || *(BYTE *)(DWORD_PTR)(a + 0x1B0)) {
        /* a character the game does not update here never played its death animation (T-pose):
         * keep running its update for 8 s after the death so the animation plays and settles */
        if (g_ns_dead_actor[i] != a || GetTickCount() - g_ns_dead_ms[i] > 8000) return 0;
        if (InterlockedIncrement(&g_ns_corpse_n) <= 10)
            plog("npc sync: driving #%d's death animation (state %ld, layers %ld %ld)", i,
                 *(LONG *)(DWORD_PTR)(a + 0x11C), *(LONG *)(DWORD_PTR)(a + 0x148), *(LONG *)(DWORD_PTR)(a + 0x14C));
    } else if (g_ns_slot[h].cur.state != 0) return 0;
    fn = *(DWORD *)(DWORD_PTR)(*(DWORD *)(DWORD_PTR)a + 0xC);
    if (fn != 0x4597C0) { g_ns_no_drive[i] = 1; return 0; }        /* only plain cActor updates */
    __try {
        __asm {
            pushad
            mov ecx, a
            mov eax, 4597C0h
            call eax
            popad
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_ns_no_drive[i] = 1;
        if (InterlockedIncrement(&g_ns_drive_fault) <= 10) plog("npc sync: driving #%d's update faulted - left to the position pass", i);
        return 0;
    }
    InterlockedIncrement(&g_ns_drive_n);
    if ((int)g_ns_upd_ms[i] == before) { InterlockedIncrement(&g_ns_drive_miss); return 0; }   /* never reached the apply */
    return 1;
}
/* Facing diagnostics: every bone's heading relative to the actor's heading (the most horizontal of
 * the bone's world axes). A bone that follows the body keeps its value from sample to sample while
 * the player turns; a bone held in world space changes by the turn. Debug builds only. */
static void ns_bone_dump(DWORD pa, DWORD slot)
{
    static int axis_of[2][64];
    static BYTE axis_set[2][64];
    DWORD set, shape, skel, n, i, names;
    float *pm = (float *)(DWORD_PTR)(pa + 4), *wr, ah;
    char line[2600];
    int len = 0;
    if (!g_debug || slot > 1) return;
    set = *(DWORD *)(DWORD_PTR)(pa + 0x144);
    shape = set ? *(DWORD *)(DWORD_PTR)(set + 4) : 0;
    if (!shape || *(DWORD *)(DWORD_PTR)(shape + 0x28) || !*(DWORD *)(DWORD_PTR)(shape + 0x24)) return;
    skel = *(DWORD *)(DWORD_PTR)(shape + 4);
    n = *(DWORD *)(DWORD_PTR)(shape + 0x18);
    if (n > 64) n = 64;
    names = skel && mem_ok(skel + 0x28, 4) ? *(DWORD *)(DWORD_PTR)(skel + 0x28) : 0;
    wr = (float *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(shape + 0x24);
    if (!mem_ok((DWORD)(DWORD_PTR)wr, 0x40 * (n + 1))) return;
    ah = (float)atan2(pm[8], pm[10]);
    for (i = 0; i < n && len < (int)sizeof(line) - 80; i++) {
        float *w = wr + 16 * (i + 1), rel;
        const char *nm = "?";
        int ax;
        if (names && mem_ok(names + 4 * i, 4)) {
            DWORD e = *(DWORD *)(DWORD_PTR)(names + 4 * i);
            if (e && mem_ok(e + 4, 4) && *(DWORD *)(DWORD_PTR)(e + 4) && mem_ok(*(DWORD *)(DWORD_PTR)(e + 4), 4))
                nm = (const char *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(e + 4);
        }
        if (!axis_set[slot][i]) {                /* fix the axis once per bone so samples compare */
            float a0 = (float)fabs(w[1]), a1 = (float)fabs(w[5]), a2 = (float)fabs(w[9]);
            axis_of[slot][i] = a0 <= a1 && a0 <= a2 ? 0 : (a1 <= a2 ? 4 : 8);
            axis_set[slot][i] = 1;
        }
        ax = axis_of[slot][i];
        rel = ((float)atan2(w[ax], w[ax + 2]) - ah) * 57.29578f;
        while (rel > 180.0f) rel -= 360.0f;
        while (rel < -180.0f) rel += 360.0f;
        len += _snprintf(line + len, sizeof(line) - len, " %lu:%.12s/%c%.0f", i, nm, "x?y?z"[ax / 2], rel);
    }
    line[sizeof(line) - 1] = 0;
    plog("    bones of player %lu (heading %.0f, %lu bones, list[0..4] %ld %ld %ld %ld %ld):%s", slot, ah * 57.29578f, n,
         set && *(DWORD *)(DWORD_PTR)(set + 0x1E8) ? ((LONG *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(set + 0x1E8))[0] : -9,
         set && *(DWORD *)(DWORD_PTR)(set + 0x1E8) ? ((LONG *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(set + 0x1E8))[1] : -9,
         set && *(DWORD *)(DWORD_PTR)(set + 0x1E8) ? ((LONG *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(set + 0x1E8))[2] : -9,
         set && *(DWORD *)(DWORD_PTR)(set + 0x1E8) ? ((LONG *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(set + 0x1E8))[3] : -9,
         set && *(DWORD *)(DWORD_PTR)(set + 0x1E8) ? ((LONG *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(set + 0x1E8))[4] : -9, line);
}
static void __cdecl ns_after_move(DWORD actor)
{
    static DWORD last_snap, last_stat, last_ppos;
    static int in_pass;
    DWORD now = GetTickCount();
    int idx;
    {
        DWORD mis = *(volatile DWORD *)0x7BE7E0, l3 = mis ? *(DWORD *)(DWORD_PTR)(mis + 0x9C) : 0, j;
        for (j = 0; l3 && j < 8; j++) if (*(DWORD *)(DWORD_PTR)(l3 + 4 * j) == actor) {
            if (g_ns_pl_actor[j] != actor) { g_ns_pl_actor[j] = actor; g_ns_pl_upd[j] = 0; }
            g_ns_pl_upd[j]++;
            if (g_debug && j < 2 && actor != *(DWORD *)(DWORD_PTR)(mis + 0x4F8)) {   /* remote player turned: sample its bones */
                static float last_h[2] = { 999.0f, 999.0f };
                static DWORD last_ms[2], dumps;
                float *m = (float *)(DWORD_PTR)(actor + 4), h = (float)atan2(m[8], m[10]) * 57.29578f, d = h - last_h[j];
                while (d > 180.0f) d -= 360.0f;
                while (d < -180.0f) d += 360.0f;
                if ((d > 50.0f || d < -50.0f) && now - last_ms[j] > 1500 && dumps < 60) {
                    last_h[j] = h; last_ms[j] = now; dumps++;
                    ns_bone_dump(actor, j);
                }
            }
        }
    }
    noclip_after_move(actor);
    game_thread_tick();
    if (now - last_ppos >= 200 && g_ns_have_peer && *(volatile DWORD *)VA_GAME_TYPE == 4) { last_ppos = now; ns_send_ppos(); }
    if (!ns_active()) return;
    if (g_ns_host) {
        if (g_ns_hitq_n) ns_host_apply_hits();
        if (now - last_snap >= 50) { last_snap = now; ns_host_snapshot(); }
    } else {
        static DWORD last_pass;
        idx = ns_index_of(actor);
        if (idx >= NS_FIRST) { ns_client_apply(actor, idx); g_ns_upd_ms[idx] = now; }
        if (g_ns_shotq_n) ns_client_shots();
        if (now - last_pass >= 15 && !in_pass) {   /* once per frame: characters the game does not update */
            DWORD i;
            last_pass = now;
            in_pass = 1;
            for (i = NS_FIRST; i < g_ns_n; i++)
                if (g_ns_list[i] && g_ns_list[i] != actor && g_ns_map[i] >= 0 && now - g_ns_upd_ms[i] > 50) {
                    if (ns_drive_update(g_ns_list[i], (int)i)) continue;
                    if (now - g_ns_upd_ms[i] > 150) {
                        InterlockedIncrement(&g_ns_pass_n);
                        ns_client_apply(g_ns_list[i], (int)i);
                    }
                }
            in_pass = 0;
        }
    }
    if (now - last_stat >= 10000) {
        DWORD i, k = 0;
        float fps = 0;
        LONG fr = g_frames;
        if (g_ns_fps_ms && now > g_ns_fps_ms) fps = (float)(fr - g_ns_fps_frames) * 1000.0f / (float)(now - g_ns_fps_ms);
        g_ns_fps_frames = fr; g_ns_fps_ms = now;
        last_stat = now;
        for (i = NS_FIRST; i < g_ns_n && k < 4; i++) {          /* animation state of the first visible living characters */
            DWORD a = g_ns_list[i], set;
            if (!a || !*(BYTE *)(DWORD_PTR)(a + 0x200) || *(BYTE *)(DWORD_PTR)(a + 0x1B0)) continue;
            set = *(DWORD *)(DWORD_PTR)(a + 0x144);
            if (!set || !mem_ok(set + 8, 0x1D0)) continue;
            k++;
            plog("  anim #%lu %08lX: layers %ld %ld pending %ld b154 %u | set L0 play %ld next %ld time %.3f data %08lX | L1 play %ld time %.3f",
                 i, g_ns_hash[i], *(LONG *)(DWORD_PTR)(a + 0x148), *(LONG *)(DWORD_PTR)(a + 0x14C), *(LONG *)(DWORD_PTR)(a + 0x158),
                 *(BYTE *)(DWORD_PTR)(a + 0x154),
                 *(LONG *)(DWORD_PTR)(set + 8 + 0x70), *(LONG *)(DWORD_PTR)(set + 8 + 0x78), *(float *)(DWORD_PTR)(set + 8 + 0x74),
                 *(DWORD *)(DWORD_PTR)(set + 8 + 0x88),
                 *(LONG *)(DWORD_PTR)(set + 8 + 0xE8 + 0x70), *(float *)(DWORD_PTR)(set + 8 + 0xE8 + 0x74));
        }
        {
            DWORD mis = *(volatile DWORD *)0x7BE7E0, l3 = mis ? *(DWORD *)(DWORD_PTR)(mis + 0x9C) : 0, me = mis ? *(DWORD *)(DWORD_PTR)(mis + 0x4F8) : 0, j;
            for (j = 0; l3 && j < 2; j++) {
                DWORD pa = *(DWORD *)(DWORD_PTR)(l3 + 4 * j), mv;
                float *pm;
                if (!pa) continue;
                pm = (float *)(DWORD_PTR)(pa + 4);
                mv = *(DWORD *)(DWORD_PTR)(pa + 0x170);
                plog("  player %lu%s: state %ld spawned %u, updates %lu in 10 s, facing %.0f deg (fwd %.2f %.2f), pos (%.1f %.1f %.1f), "
                     "move input yaw %.3f pitch %.3f",
                     j, pa == me ? " (me)" : "", (LONG)*(DWORD *)(DWORD_PTR)(pa + 0x11C), *(BYTE *)(DWORD_PTR)(pa + 0x200),
                     g_ns_pl_actor[j] == pa ? g_ns_pl_upd[j] : 0,
                     atan2(pm[8], pm[10]) * 57.29578, pm[8], pm[10], pm[12], pm[13], pm[14],
                     mv && mem_ok(mv + 0x40C, 0x20) ? *(float *)(DWORD_PTR)(mv + 0x410) : -999.0f,
                     mv && mem_ok(mv + 0x40C, 0x20) ? *(float *)(DWORD_PTR)(mv + 0x414) : -999.0f);
                g_ns_pl_upd[j] = 0;
                if (j == 0) {
                    DWORD p1 = *(DWORD *)(DWORD_PTR)(l3 + 4), w0, w1, q, r;
                    char wc[64];
                    for (q = 0; p1 && q < 4; q++) for (r = 0; r < 4; r++) {
                        w0 = *(DWORD *)(DWORD_PTR)(pa + 0x174 + 4 * q); w1 = *(DWORD *)(DWORD_PTR)(p1 + 0x174 + 4 * r);
                        if (w0 && w0 == w1)
                            plog("    SHARED WEAPON %08lX (%s, net id %u, owner %08lX): player 0 slot %lu = player 1 slot %lu",
                                 w0, class_of(w0, wc, sizeof(wc)) ? wc : "?", *(WORD *)(DWORD_PTR)(w0 + 0x19C),
                                 *(DWORD *)(DWORD_PTR)(w0 + 0x124), q, r);
                    }
                }
                {
                    char mc[64];
                    DWORD mvo = *(DWORD *)(DWORD_PTR)(pa + 0x170);
                    float *iv = mvo && mem_ok(mvo + 0x40C, 0x1F0) ? (float *)(DWORD_PTR)(mvo + 0x40C) : NULL;
                    plog("    motion model %s %08lX: +428 yaw %.3f pitch %.3f | input +40C %08lX %.3f %.3f %.3f %.3f %.3f %.3f | sim +59C %.3f %.3f %.3f %.3f",
                         mvo && class_of(mvo, mc, sizeof(mc)) ? mc : "-", mvo,
                         iv ? iv[7] : 0.0f, iv ? iv[8] : 0.0f,
                         iv ? *(DWORD *)iv : 0, iv ? iv[1] : 0.0f, iv ? iv[2] : 0.0f, iv ? iv[3] : 0.0f, iv ? iv[4] : 0.0f, iv ? iv[5] : 0.0f, iv ? iv[6] : 0.0f,
                         iv ? iv[0x64] : 0.0f, iv ? iv[0x65] : 0.0f, iv ? iv[0x66] : 0.0f, iv ? iv[0x67] : 0.0f);
                }
                ns_bone_dump(pa, j);
                if (pa != me) {
                    DWORD set = *(DWORD *)(DWORD_PTR)(pa + 0x144), shape = set ? *(DWORD *)(DWORD_PTR)(set + 4) : 0;
                    DWORD bl = set ? *(DWORD *)(DWORD_PTR)(set + 0x1E8) : 0, bone = bl ? *(DWORD *)(DWORD_PTR)bl : 0;
                    plog("    actor rows: x (%.2f %.2f %.2f) y (%.2f %.2f %.2f) z (%.2f %.2f %.2f), layers %ld %ld, flag126 %u, set \"%s\"",
                         pm[0], pm[1], pm[2], pm[4], pm[5], pm[6], pm[8], pm[9], pm[10],
                         *(LONG *)(DWORD_PTR)(pa + 0x148), *(LONG *)(DWORD_PTR)(pa + 0x14C), *(BYTE *)(DWORD_PTR)(pa + 0x126),
                         set && *(DWORD *)(DWORD_PTR)set && mem_ok(*(DWORD *)(DWORD_PTR)set, 4) ? (const char *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)set : "?");
                    if (shape && *(DWORD *)(DWORD_PTR)(shape + 0x1C) && *(DWORD *)(DWORD_PTR)(shape + 0x24) && bone < 256) {
                        float *lb = (float *)(DWORD_PTR)(*(DWORD *)(DWORD_PTR)(shape + 0x1C) + bone * 0x40);
                        float *wr = (float *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(shape + 0x24);
                        float *wb = wr + 16 * (bone + 1);
                        plog("    root bone %lu local z (%.2f %.2f %.2f) t (%.2f %.2f %.2f) | model root z (%.2f %.2f %.2f) | bone world z (%.2f %.2f %.2f) x (%.2f %.2f %.2f)",
                             bone, lb[8], lb[9], lb[10], lb[12], lb[13], lb[14], wr[8], wr[9], wr[10], wb[8], wb[9], wb[10], wb[0], wb[1], wb[2]);
                        {
                            static DWORD watched;
                            if (watched != pa && arm_watch((DWORD)(DWORD_PTR)&lb[0], "remote player root bone rotation")) {
                                watched = pa;
                                plog("    watching writes to the remote player's root bone rotation for 1 s");
                            }
                        }
                    }
                }
            }
        }
        plog("npc sync %s: snapshots tx %ld rx %ld, records rx %ld, name mismatches %ld, hits tx %ld rx %ld applied %ld, "
             "deaths replayed %ld, NPC damage dropped %ld, matched %ld unmatched %ld, slot resets %ld, animation changes %ld, "
             "shots tx %ld rx %ld fired %ld, moved by others %ld (max %.1f m), target jumps %ld, back-steps %ld, past newest %ld of %ld, "
             "delay %ld ms (animation from history %ld), snapshot every %.0f ms, %.1f fps, applies outside the update %ld, states forced to 0 %ld, "
             "updates driven %ld (no apply %ld, faults %ld), bodies refreshed %ld (stale npc %ld, player %ld, max %.1f m), root motion stripped %ld, peer %s",
             g_ns_host ? "host" : "client", g_ns_tx_snap, g_ns_rx_snap, g_ns_rx_rec, g_ns_bad_name, g_ns_hits_tx,
             g_ns_hits_rx, g_ns_hits_applied, g_ns_deaths_replayed, g_ns_dropped_npc_dmg, g_ns_mapped, g_ns_unmapped, g_ns_slot_resets, g_ns_anim_calls,
             g_ns_shots_tx, g_ns_shots_rx, g_ns_shots_fired, g_ns_drift_n, g_ns_drift_max, g_ns_jump_n, g_ns_rev_n, g_ns_clamp_n, g_ns_apply_n,
             g_ns_delay, g_ns_anim_delayed, g_ns_snap_iv, fps, g_ns_pass_n, g_ns_state_fix_n, g_ns_drive_n, g_ns_drive_miss, g_ns_drive_fault, g_ns_body_n, g_ns_body_stale, g_ns_pl_body_stale, g_ns_body_max, g_ns_root_n, g_ns_have_peer ? "yes" : "no");
    }
}
/* host: an NPC weapon fired */
static void ns_note_npc_shot(DWORD owner)
{
    int idx;
    if (!ns_active() || !g_ns_host) return;
    idx = ns_index_of(owner);
    if (idx >= NS_FIRST && idx < NS_MAX) g_ns_shots[idx]++;
}
/* host: a character fired with aim matrix m (the matrix its fire function spawns the shot from) */
static void ns_note_npc_fire(DWORD owner, DWORD weapon, const float *m)
{
    static DWORD shot_id;
    ns_shot sh;
    int idx;
    (void)weapon;
    if (!ns_active() || !g_ns_host || !m || !g_ns_have_peer) return;
    idx = ns_index_of(owner);
    if (idx < NS_FIRST || idx >= NS_MAX || !mem_ok((DWORD)(DWORD_PTR)m, 64)) return;
    sh.id = ++shot_id; sh.idx = (WORD)idx; sh.pad = 0; sh.name = ns_hash_at(idx);
    memcpy(sh.m, m, 64);
    ns_send(NS_SHOT, &sh, sizeof(sh));
    ns_send(NS_SHOT, &sh, sizeof(sh));
    InterlockedIncrement(&g_ns_shots_tx);
}
/* client: fire the character's current weapon through its own fire function (vtable +0x34,
 * thiscall (matrix, 0)) - the same call the game's fire packet makes */
typedef void (__fastcall *ns_fire_t)(DWORD self, DWORD unused, const float *m, DWORD arg);
static void ns_client_shots(void)
{
    ns_shot q[32];
    LONG n, i;
    EnterCriticalSection(&g_ns_cs);
    n = g_ns_shotq_n; if (n > 32) n = 32;
    memcpy(q, g_ns_shotq, n * sizeof(q[0]));
    g_ns_shotq_n = 0;
    LeaveCriticalSection(&g_ns_cs);
    for (i = 0; i < n; i++) {
        DWORD j, a = 0, cw, w, vt;
        for (j = NS_FIRST; j < g_ns_n; j++)
            if (g_ns_map[j] == (int)q[i].idx && g_ns_hash[j] == q[i].name) { a = g_ns_list[j]; break; }
        if (!a || *(BYTE *)(DWORD_PTR)(a + 0x1B0)) continue;
        cw = *(DWORD *)(DWORD_PTR)(a + 0x188);
        w = cw < 4 ? *(DWORD *)(DWORD_PTR)(a + 0x174 + 4 * cw) : 0;
        if (!w || !mem_ok(w, 4)) continue;
        vt = *(DWORD *)(DWORD_PTR)w;
        ((ns_fire_t)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(vt + 0x34))(w, 0, q[i].m, 0);
        InterlockedIncrement(&g_ns_shots_fired);
    }
}
/* damage hooks: nonzero = skip this damage entirely */
static DWORD __cdecl ns_filter_damage(DWORD victim, DWORD info, DWORD damage, DWORD kind)
{
    DWORD wpn, owner;
    int vi, oi;
    if (!ns_active() || g_ns_host) return 0;
    wpn = (info > 0x10000) ? *(DWORD *)(DWORD_PTR)(info + 8) : 0;
    owner = (wpn > 0x10000) ? *(DWORD *)(DWORD_PTR)(wpn + 0x124) : 0;
    oi = owner ? ns_index_of(owner) : -1;
    if (oi >= NS_FIRST) {                         /* a character's shot on the client: visual only */
        if (InterlockedIncrement(&g_ns_dropped_npc_dmg) <= 5) plog("npc sync: dropped damage from NPC #%d (host decides)", oi);
        return 1;
    }
    vi = ns_index_of(victim);
    if (vi >= NS_FIRST) {
        /* Characters take no damage on the client. Hits by this client's own player go to the
         * host; anything else (scripted explosions, which run on both copies) the host already
         * applies itself, so forwarding it would count twice. */
        DWORD mine = *(volatile DWORD *)0x7BE7E0 ? *(DWORD *)(DWORD_PTR)(*(volatile DWORD *)0x7BE7E0 + 0x4F8) : 0;
        if (!owner || owner != mine || !g_ns_have_peer || g_ns_map[vi] < 0) {
            static volatile LONG nl;
            if (InterlockedIncrement(&nl) <= 30)
                plog("npc sync: damage %lu on #%d not sent: weapon %08lX owner %08lX (my player %08lX, owner list #%d), peer %ld, map %d",
                     damage, vi, wpn, owner, mine, oi, g_ns_have_peer, g_ns_map[vi]);
            return 1;
        }
    }
    if (vi >= NS_FIRST) {                         /* the client's player hit a character: the host applies it */
        ns_hit h;
        static DWORD hit_id;
        if (g_ns_map[vi] < 0) return 1;
        h.id = (GetCurrentProcessId() << 20) ^ ++hit_id; h.idx = (WORD)g_ns_map[vi]; h.kind = (WORD)kind;
        h.name = ns_hash_at(vi); h.damage = (LONG)damage;
        ns_send(NS_HIT, &h, sizeof(h)); ns_send(NS_HIT, &h, sizeof(h)); ns_send(NS_HIT, &h, sizeof(h));
        if (InterlockedIncrement(&g_ns_hits_tx) <= 20) plog("npc sync: hit sent: #%d %s damage %lu", vi, kind ? "splash" : "direct", damage);
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- network thread */
static void ns_on_packet(const char *buf, int n, const struct sockaddr_in *from)
{
    const ns_hdr *h = (const ns_hdr *)buf;
    if (n < (int)sizeof(ns_hdr) || h->magic != NS_MAGIC || h->ver != NS_VERSION || h->len != n - (int)sizeof(ns_hdr)) return;
    ns_on_ppos(buf, n);
    if (g_ns_host) {
        if (!g_ns_have_peer || g_ns_peer.sin_addr.s_addr != from->sin_addr.s_addr || g_ns_peer.sin_port != from->sin_port) {
            g_ns_peer = *from;
            InterlockedExchange(&g_ns_have_peer, 1);
            plog("npc sync: client connected from %s:%u", inet_ntoa(from->sin_addr), ntohs(from->sin_port));
        }
        if (h->type == NS_HIT && h->len == sizeof(ns_hit)) {
            const ns_hit *hit = (const ns_hit *)(buf + sizeof(ns_hdr));
            int i, dup = 0;
            for (i = 0; i < 256; i++) if (g_ns_seen_hits[i] == hit->id) { dup = 1; break; }
            if (dup) return;
            g_ns_seen_hits[g_ns_seen_pos++ & 255] = hit->id;
            InterlockedIncrement(&g_ns_hits_rx);
            EnterCriticalSection(&g_ns_cs);
            if (g_ns_hitq_n < 64) {
                ns_pending_hit *q = &g_ns_hitq[g_ns_hitq_n++];
                q->id = hit->id; q->idx = hit->idx; q->kind = hit->kind; q->name = hit->name; q->damage = hit->damage;
            }
            LeaveCriticalSection(&g_ns_cs);
        }
        return;
    }
    if (h->type == NS_LEVEL && h->len == sizeof(ns_level)) {
        const ns_level *lv = (const ns_level *)(buf + sizeof(ns_hdr));
        char l[17];
        if (lv->id == g_ns_lvl_seen) return;
        g_ns_lvl_seen = lv->id;
        memcpy(l, lv->level, 16); l[16] = 0;
        coop_level_from_host(l);
        return;
    }
    if (h->type == NS_SHOT && h->len == sizeof(ns_shot)) {
        const ns_shot *sh = (const ns_shot *)(buf + sizeof(ns_hdr));
        int i, dup = 0;
        for (i = 0; i < 64; i++) if (g_ns_seen_shots[i] == sh->id) { dup = 1; break; }
        if (dup) return;
        g_ns_seen_shots[g_ns_seen_shot_pos++ & 63] = sh->id;
        InterlockedIncrement(&g_ns_shots_rx);
        EnterCriticalSection(&g_ns_cs);
        if (g_ns_shotq_n < 32) g_ns_shotq[g_ns_shotq_n++] = *sh;
        LeaveCriticalSection(&g_ns_cs);
        return;
    }
    if (h->type == NS_SNAP && h->len >= (int)sizeof(ns_snaphdr)) {
        const ns_snaphdr *sh = (const ns_snaphdr *)(buf + sizeof(ns_hdr));
        const ns_rec *r = (const ns_rec *)(sh + 1);
        DWORD now = GetTickCount(), i;
        static DWORD last_snap;
        if (h->len != (int)(sizeof(ns_snaphdr) + sh->count * sizeof(ns_rec))) return;
        if (last_snap && (LONG)(sh->snap - last_snap) < 0) return;        /* older than one already applied */
        if (sh->snap != last_snap) {
            static DWORD last_hms;
            if (last_hms && h->ms - last_hms < 1000) {
                float iv = (float)(h->ms - last_hms);
                g_ns_snap_iv += (iv - g_ns_snap_iv) * 0.1f;
                /* two intervals plus margin: a slow host frame must not run the history dry */
                g_ns_delay = (LONG)(g_ns_snap_iv * 2.0f + 25.0f);
                if (g_ns_delay < 90) g_ns_delay = 90;
                if (g_ns_delay > 400) g_ns_delay = 400;
            }
            last_hms = h->ms;
            last_snap = sh->snap; InterlockedIncrement(&g_ns_rx_snap);
        }
        if (!g_ns_last_snap_ms) plog("npc sync: first snapshot from the host (%u records in part %u)", sh->count, sh->part);
        {
            LONG off = (LONG)(now - h->ms);
            if (!g_ns_clock_off_set || off < g_ns_clock_off) { g_ns_clock_off = off; g_ns_clock_off_set = 1; }
        }
        InterlockedExchange(&g_ns_last_snap_ms, (LONG)now);
        EnterCriticalSection(&g_ns_cs);
        for (i = 0; i < sh->count; i++) {
            ns_slot *s;
            if (r[i].idx >= NS_MAX) continue;
            s = &g_ns_slot[r[i].idx];
            if (s->have && (s->cur.name != r[i].name || (s->cur.flags >> 8) != (r[i].flags >> 8))) {
                memset(s, 0, sizeof(*s));                 /* host list shifted: another character now */
                g_ns_map_dirty = 1;
                InterlockedIncrement(&g_ns_slot_resets);
            }
            if (!s->have) g_ns_map_dirty = 1;
            if (s->have) { s->prev = s->cur; s->t_prev = s->t_cur; }
            s->cur = r[i]; s->t_cur = now;
            {
                ns_sample *hs;
                DWORD q;
                if (s->hn && (LONG)(h->ms - s->hist[(s->hhead + NS_HIST - 1) % NS_HIST].hms) <= 0) goto nohist;  /* same or older */
                hs = &s->hist[s->hhead];
                hs->hms = h->ms;
                for (q = 0; q < 9; q++) hs->rot[q] = r[i].rot[q];
                for (q = 0; q < 3; q++) hs->pos[q] = r[i].pos[q];
                hs->a0 = r[i].anim0; hs->a1 = r[i].anim1; hs->s0 = r[i].aspd0; hs->s1 = r[i].aspd1;
                hs->state = r[i].state; hs->flags = r[i].flags;
                s->hhead = (s->hhead + 1) % NS_HIST;
                if (s->hn < NS_HIST) s->hn++;
            nohist:;
            }
            if (s->have < 2) s->have++;
            InterlockedIncrement(&g_ns_rx_rec);
        }
        LeaveCriticalSection(&g_ns_cs);
    }
}
static DWORD WINAPI ns_thread(LPVOID unused)
{
    WSADATA wd;
    struct sockaddr_in me;
    DWORD tmo = 500, last_hello = 0;
    (void)unused;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) { plog("npc sync: WSAStartup failed"); return 0; }
    g_ns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_ns_sock == INVALID_SOCKET) { plog("npc sync: socket failed (%d)", WSAGetLastError()); return 0; }
    setsockopt(g_ns_sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof(tmo));
    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    me.sin_port = htons((u_short)(g_ns_host ? g_ns_port : 0));
    if (bind(g_ns_sock, (struct sockaddr *)&me, sizeof(me))) {
        plog("npc sync: bind to UDP %d failed (%d) - sync off", g_ns_host ? g_ns_port : 0, WSAGetLastError());
        return 0;
    }
    if (g_ns_host) plog("npc sync: host listening on UDP %d", g_ns_port);
    else {
        memset(&g_ns_peer, 0, sizeof(g_ns_peer));
        g_ns_peer.sin_family = AF_INET;
        g_ns_peer.sin_addr.s_addr = inet_addr(g_ns_host_ip);
        g_ns_peer.sin_port = htons((u_short)g_ns_port);
        InterlockedExchange(&g_ns_have_peer, 1);
        plog("npc sync: client -> %s:%d", g_ns_host_ip, g_ns_port);
    }
    InterlockedExchange(&g_ns_ready, 1);
    for (;;) {
        char buf[1500];
        struct sockaddr_in from;
        int fl = sizeof(from), n;
        DWORD now = GetTickCount();
        if (!g_ns_host && now - last_hello >= 1000 && (!g_ns_last_snap_ms || now - (DWORD)g_ns_last_snap_ms > 2000)) {
            DWORD hello[2];
            last_hello = now;
            hello[0] = ns_level_hash(); hello[1] = g_ns_n;
            ns_send(NS_HELLO, hello, sizeof(hello));
        }
        if (g_ns_host && g_ns_lvl_left > 0 && now - g_ns_lvl_ms >= 250) {
            g_ns_lvl_ms = now;
            InterlockedDecrement(&g_ns_lvl_left);
            ns_send(NS_LEVEL, &g_ns_lvl, sizeof(g_ns_lvl));
        }
        coop_tick(0);
        n = recvfrom(g_ns_sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (n > 0) ns_on_packet(buf, n, &from);
    }
}
static void ns_start(void)
{
    const char *cl = GetCommandLineA(), *p;
    g_ns_enabled = GetPrivateProfileIntA("coop", "npc_sync", 1, g_ini);
    g_ns_port = GetPrivateProfileIntA("coop", "sync_port", 6510, g_ini);
    {
        /* difficulty (the host's setting decides): NPC damage on players / NPC health.
         * npc_damage / npc_health in coop.ini override the preset when present. */
        static const struct { const char *k; float dmg, hp; } dt[5] = {
            { "easy", 1.5f, 0.75f }, { "normal", 2.5f, 1.0f }, { "hard", 3.5f, 1.5f },
            { "veryhard", 5.0f, 2.0f }, { "insane", 7.0f, 3.0f } };
        char v[32], d[32];
        int k, pick = 1;
        GetPrivateProfileStringA("coop", "difficulty", "normal", d, sizeof(d), g_ini);
        for (k = 0; k < 5; k++) if (!_stricmp(d, dt[k].k)) pick = k;
        g_npc_dmg_mult = dt[pick].dmg; g_npc_hp_mult = dt[pick].hp;
        GetPrivateProfileStringA("coop", "npc_damage", "", v, sizeof(v), g_ini);
        if (v[0] && atof(v) > 0) g_npc_dmg_mult = (float)atof(v);
        GetPrivateProfileStringA("coop", "npc_health", "", v, sizeof(v), g_ini);
        if (v[0] && atof(v) > 0) g_npc_hp_mult = (float)atof(v);
        plog("difficulty %s: NPC damage on players x%.2f, NPC health x%.2f (the host's values count)",
             dt[pick].k, g_npc_dmg_mult, g_npc_hp_mult);
    }
    InitializeCriticalSection(&g_ns_cs);
    { int i; for (i = 0; i < NS_MAX; i++) g_ns_map[i] = -1; }
    if (!g_ns_enabled) { plog("npc sync: off (coop.ini npc_sync=0)"); return; }
    if (strstr(cl, "-host")) g_ns_host = 1;
    else if ((p = strstr(cl, "-client")) != NULL) {
        int k = 0;
        p += 7;
        while (*p == ' ') p++;
        while (*p && *p != ' ' && *p != '"' && k < 63) g_ns_host_ip[k++] = *p++;
        g_ns_host_ip[k] = 0;
        GetPrivateProfileStringA("coop", "sync_host", g_ns_host_ip, g_ns_host_ip, sizeof(g_ns_host_ip), g_ini);
        if (!g_ns_host_ip[0]) strcpy(g_ns_host_ip, "127.0.0.1");
    } else { plog("npc sync: not a -host / -client launch - off"); return; }
    CloseHandle(CreateThread(NULL, 0, ns_thread, NULL, 0, NULL));
}

/* ---------------------------------------------------------------- NPC hits on players */
/* FUN_0045D880 (game type 4, victim ebp, attacker edi, packet at esp+0Ch) only delivers damage
 * when the attacker's controller is local (vtable +0x24), i.e. a human player; campaign
 * characters failed that test, so their hits did nothing. For them: no attacker in the packet
 * (kill credit would index a network slot they do not have), damage x npc_damage, then apply
 * here if the victim is local or send it to the victim's machine (FUN_0041FEE0, slot
 * victim+0x120) like a player's hit. */
static DWORD __cdecl ns_is_npc(DWORD actor)
{
    DWORD mis = *(volatile DWORD *)0x7BE7E0, l3, n, i;
    if (!actor || !mis || !g_coop_level) return 0;
    l3 = *(DWORD *)(DWORD_PTR)(mis + 0x9C); n = *(DWORD *)(DWORD_PTR)(mis + 0x64);
    if (!l3) return 0;
    for (i = 0; i < n && i < 8; i++) if (*(DWORD *)(DWORD_PTR)(l3 + 4 * i) == actor) return 0;
    return 1;
}
static volatile LONG g_npc_hits_on_players;
static void __cdecl ns_scale_npc_damage(LONG *dmg, DWORD victim, DWORD local)
{
    LONG before = *dmg;
    *dmg = (LONG)(before * g_npc_dmg_mult + 0.5f);
    if (InterlockedIncrement(&g_npc_hits_on_players) <= 20)
        plog("npc hit on player %08lX: damage %ld x %.2f = %ld (%s)", victim, before, g_npc_dmg_mult, *dmg,
             local ? "applied here" : "sent to the player's machine");
}
static __declspec(naked) void npc_attacker_hook(void)  /* 0x45D921: edi attacker, ebp victim */
{
    __asm {
        pushad
        push edi
        call ns_is_npc
        add esp, 4
        test eax, eax
        popad
        jz orig
        or byte ptr [esp+0Ch+16h], 40h      /* packet: no attacker */
        and byte ptr [esp+0Ch+15h], 0Fh
        mov ecx, [ebp+16Ch]
        test ecx, ecx
        jz na_done
        mov edx, [ecx]
        call dword ptr [edx+24h]             /* victim local? */
        movzx eax, al
        pushad
        push eax
        push ebp
        lea ecx, [esp+28h+0Ch+18h]           /* packet damage (8 pushed + pushad) */
        push ecx
        call ns_scale_npc_damage
        add esp, 0Ch
        popad
        test eax, eax
        jz remote
        lea ecx, [esp+0Ch]
        mov eax, 4DD9E0h
        call eax
        jmp na_done
    remote:
        mov ecx, [ebp+120h]
        lea esi, [esp+0Ch]
        mov eax, 41FEE0h
        call eax
    na_done:
        push 45D945h
        ret
    orig:
        mov eax, [edi+16Ch]
        test eax, eax
        push 45D929h
        ret
    }
}

/* ---------------------------------------------------------------- naked stubs */
static __declspec(naked) void ns_think_hook(void)     /* 0x459F54: ebp actor, ecx controller */
{
    __asm {
        mov al, [ebp+3C4h]
        test al, al
        jz skip
        pushad
        push ebp
        call ns_should_think
        add esp, 4
        test eax, eax
        popad
        jz skip
        push 459F5Eh
        ret
    skip:
        push 459F63h
        ret
    }
}
/* 0x459A1A in the actor update (cActor vtable 3): "mov eax,[ebp+11Ch]" - state 0 runs the
 * animation clock, AI think, movement, the 0x459F71 apply and the body transform (0x459FE4);
 * any other state skips all of it. On the client something put synced NPCs back into a non-zero
 * state between applies, so their bodies stayed where they were last drawn while the position
 * moved on (pop back) and the walk cycle stopped (sliding). For a character the host has in
 * state 0, the client uses 0. */
static DWORD __cdecl ns_effective_state(DWORD actor)
{
    DWORD raw = *(DWORD *)(DWORD_PTR)(actor + 0x11C), hs;
    int idx, h;
    if (!raw || g_ns_host || !ns_active()) return raw;
    idx = ns_index_of(actor);
    if (idx < NS_FIRST || (h = g_ns_map[idx]) < 0) return raw;
    if (!g_ns_slot[h].have || GetTickCount() - g_ns_slot[h].t_cur > 2000) return raw;
    if (g_ns_slot[h].cur.name != ns_hash_at(idx) || (g_ns_slot[h].cur.flags & NSF_DEAD)) return raw;
    hs = g_ns_slot[h].cur.state;
    if (hs != 0 || *(BYTE *)(DWORD_PTR)(actor + 0x1B0)) return raw;
    if (InterlockedIncrement(&g_ns_state_fix_n) <= 20)
        plog("npc sync: #%d (host #%d) had state %ld here, host has 0 - updated as 0", idx, h, (LONG)raw);
    *(DWORD *)(DWORD_PTR)(actor + 0x11C) = 0;
    return 0;
}
static __declspec(naked) void ns_state_hook(void)     /* 0x459A1A: ebp actor */
{
    __asm {
        pushad
        push ebp
        call ns_effective_state
        add esp, 4
        mov dword ptr [esp+1Ch], eax
        popad
        push 459A20h
        ret
    }
}
/* Actor draw (cActor vtable 5, 0x45AAC0): in a network game the body is drawn from the model's
 * own root transform ([[actor+0x144]+4]+0x24), which only the actor update refreshes (FUN_005D5880
 * at 0x459FE4, from the actor matrix). Characters whose update the client does not run kept a
 * stale body (NPCs popped back, legs still) and remote players' bodies kept one facing. Right
 * before the draw, set the body from the actor matrix the way the update does (same pi flip). */
static void __cdecl ns_before_draw(DWORD a)
{
    DWORD mis, l3, me, set, shape, rec, j;
    int pl = -1, idx;
    float mat[16], *root;
    if (!g_coop_level || *(volatile DWORD *)VA_GAME_TYPE != 4 || !a) return;
    mis = *(volatile DWORD *)0x7BE7E0;
    if (!mis) return;
    l3 = *(DWORD *)(DWORD_PTR)(mis + 0x9C);
    me = *(DWORD *)(DWORD_PTR)(mis + 0x4F8);
    for (j = 0; l3 && j < 8; j++) if (*(DWORD *)(DWORD_PTR)(l3 + 4 * j) == a) pl = (int)j;
    if (pl >= 0) { if (a == me) return; }
    else {
        if (g_ns_host || !ns_active()) return;
        idx = ns_index_of(a);
        if (idx < NS_FIRST || g_ns_map[idx] < 0) return;
    }
    if (*(DWORD *)(DWORD_PTR)(a + 0x11C) != 0) return;               /* the draw only uses the body in state 0 */
    set = *(DWORD *)(DWORD_PTR)(a + 0x144);
    if (!set) return;
    if (*(LONG *)(DWORD_PTR)(a + 0x148) == -1 && *(LONG *)(DWORD_PTR)(a + 0x14C) == -1) return;
    shape = *(DWORD *)(DWORD_PTR)(set + 4);
    if (!shape || *(DWORD *)(DWORD_PTR)(shape + 0x28) != 0 || !*(DWORD *)(DWORD_PTR)(shape + 0x24)) return;
    memcpy(mat, (void *)(DWORD_PTR)(a + 4), sizeof(mat));
    rec = *(DWORD *)(DWORD_PTR)(a + 0x138);
    if (rec && *(DWORD *)(DWORD_PTR)(rec + 0x84)) {
        float *pm = mat;
        __asm {
            pushad
            push 40490FDBh
            mov ecx, pm
            mov eax, 426940h
            call eax
            popad
        }
    }
    /* Remote players in a campaign level were drawn turned 180 deg (they follow their facing
     * but look backwards; stock DM is right). Turn the body half a turn (same as the update, ns_bone_build) (coop.ini player_flip). */
    if (pl >= 0 && g_player_flip) {
        float *pm = mat;
        __asm {
            pushad
            push 40490FDBh
            mov ecx, pm
            mov eax, 426940h
            call eax
            popad
        }
    }
    root = (float *)(DWORD_PTR)*(DWORD *)(DWORD_PTR)(shape + 0x24);
    {
        float dx = root[12] - mat[12], dy = root[13] - mat[13], dz = root[14] - mat[14];
        float d = (float)sqrt(dx * dx + dy * dy + dz * dz);
        float dot = root[8] * mat[8] + root[10] * mat[10];
        float l1 = (float)sqrt(root[8] * root[8] + root[10] * root[10]) * (float)sqrt(mat[8] * mat[8] + mat[10] * mat[10]);
        InterlockedIncrement(&g_ns_body_n);
        if (d > 0.3f || (l1 > 0.01f && dot < 0.94f * l1)) {                 /* > 0.3 m or > ~20 deg off */
            LONG c = InterlockedIncrement(pl >= 0 ? &g_ns_pl_body_stale : &g_ns_body_stale);
            if (d > g_ns_body_max) g_ns_body_max = d;
            if (c <= 15) plog("body refresh: %s %08lX was drawn %.2f m / facing %.0f deg off its actor", pl >= 0 ? "player" : "npc", a, d,
                              l1 > 0.01f ? acos(dot / l1 > 1.0f ? 1.0f : dot / l1) * 57.29578 : 0.0);
        }
    }
    {
        float *pm = mat;
        __asm {
            pushad
            push pm
            mov ecx, shape
            mov eax, 5D5880h
            call eax
            popad
        }
    }
}
static __declspec(naked) void ns_draw_hook(void)      /* 0x45AAC0: ecx actor */
{
    __asm {
        pushad
        push ecx
        call ns_before_draw
        add esp, 4
        popad
        sub esp, 44h
        push ebx
        push ebp
        push 45AAC5h
        ret
    }
}
/* The actor update builds the bones at 0x459FE4 (FUN_005D5880(shape, &matrix)); the carried
 * weapons are placed from those bones right after (0x459FE9). Remote players get the same half
 * turn there, so the gun follows the flipped body. ebp = actor. */
static void __cdecl ns_bone_flip(DWORD a, float *mat)
{
    DWORD mis, l3, me, j;
    if (!g_player_flip || !g_coop_level || *(volatile DWORD *)VA_GAME_TYPE != 4 || !a || !mat) return;
    mis = *(volatile DWORD *)0x7BE7E0;
    if (!mis) return;
    l3 = *(DWORD *)(DWORD_PTR)(mis + 0x9C);
    me = *(DWORD *)(DWORD_PTR)(mis + 0x4F8);
    if (a == me || !l3) return;
    for (j = 0; j < 8; j++) if (*(DWORD *)(DWORD_PTR)(l3 + 4 * j) == a) break;
    if (j == 8) return;
    __asm {
        pushad
        push 40490FDBh
        mov ecx, mat
        mov eax, 426940h
        call eax
        popad
    }
}
static __declspec(naked) void ns_bone_build(void)     /* call at 0x459FE4: ecx shape, [esp+4] matrix */
{
    __asm {
        pushad
        push dword ptr [esp+24h]
        push ebp
        call ns_bone_flip
        add esp, 8
        popad
        mov eax, 5D5880h
        jmp eax
    }
}
static __declspec(naked) void ns_move_hook(void)      /* 0x459F71: ebp actor */
{
    __asm {
        pushad
        push ebp
        call ns_after_move
        add esp, 4
        popad
        mov edx, [ebp+138h]
        push 459F77h
        ret
    }
}
static void ns_install(void)
{
    static const BYTE th_old[10] = { 0x8A, 0x85, 0xC4, 0x03, 0x00, 0x00, 0x84, 0xC0, 0x74, 0x05 };
    static const BYTE mv_old[6] = { 0x8B, 0x95, 0x38, 0x01, 0x00, 0x00 };
    install_jmp(0x459F54, th_old, 10, (void *)ns_think_hook, "npc sync: AI think (client skips synced characters)");
    install_jmp(0x459F71, mv_old, 6, (void *)ns_move_hook, "npc sync: after movement (host snapshot / client apply)");
    {
        static const BYTE st_old[6] = { 0x8B, 0x85, 0x1C, 0x01, 0x00, 0x00 };
        install_jmp(0x459A1A, st_old, 6, (void *)ns_state_hook, "npc sync: client runs the full update for characters alive on the host");
    }
    {
        static const BYTE dr_old[5] = { 0x83, 0xEC, 0x44, 0x53, 0x55 };
        install_jmp(0x45AAC0, dr_old, 5, (void *)ns_draw_hook, "body drawn where the actor is (remote players, synced NPCs)");
    }
    {
        BYTE old[5], nw[5];
        LONG rel = (LONG)(0x5D5880 - (0x459FE4 + 5));
        old[0] = 0xE8; memcpy(old + 1, &rel, 4);
        rel = (LONG)((DWORD_PTR)ns_bone_build - (0x459FE4 + 5));
        nw[0] = 0xE8; memcpy(nw + 1, &rel, 4);
        patch_bytes(0x459FE4, old, nw, 5, "remote players: body and gun turned half a turn (player_flip)");
    }
    {
        static const BYTE na_old[8] = { 0x8B, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x85, 0xC0 };
        install_jmp(0x45D921, na_old, 8, (void *)npc_attacker_hook, "NPC hits on players: deliver (x npc_damage)");
    }
}
