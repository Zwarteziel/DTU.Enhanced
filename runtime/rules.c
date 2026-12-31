/* Undermountain Enhanced - corrections of the AD&D rules and of the levels
   of DTU 1.3. Most of them are instruction replacements in
   recomp/instruction_replacements.sci that read the switches below
   (recomp/x64/extern.inc); this file has the parts that need C.
   Many of these defects were found and documented by ASCENT-DTU (Jon
   Tamayo, github.com/vorvek/ASCENT-DTU); each one was checked again in the
   code of DTUGAME.EXE 1.3 before it was changed here. */
#include <math.h>
#include "dtu.h"
#include <string.h>
#include <stdlib.h>

/* [rules] */
int32_t dtu_rule_thac0 = 1;         /* a new character gets the THAC0 of its class and level, not 20 (0x8BFF5) */
int32_t dtu_rule_level_hp = 1;      /* the hit points of a new level are added as whole points (0xAF8C7) */
int32_t dtu_rule_haste = 1;         /* Haste makes melee attacks faster, not slower (0x41ED7, rules_frame) */
int32_t dtu_rule_stoneskin = 1;     /* Stone Skin keeps the other spell effects (0x8FC87) */
int32_t dtu_rule_timers = 1;        /* long spells and timers across 9 h 6 min of play (0x9002C, 0x396B2, 0x8FF72, 0x8EC54) */
int32_t dtu_rule_cure = 1;          /* a cure does not take away the hit points of Aid (0x8DEE5, 0x8DFD4) */
int32_t dtu_rule_creature_str = 1;  /* a creature's strength bonus does not depend on the class of the player (0x2ACA2) */
int32_t dtu_rule_backstab = 1;      /* backstab from behind a victim that is not aware (0xB33E9) */
int32_t dtu_rule_thief_points = 1;  /* Mirt adds thief skill points to the ones left (0xABBBF) */
/* [levels] */
int32_t dtu_lvl_body = 1;           /* the player's body no wider than a human's (0x9DF44) */
int32_t dtu_lvl_drow5 = 1;          /* the dragon hatchling of DROW5 gets its hit points (0xAD2A1) */
int32_t dtu_lvl_guild = 1;          /* the Shadow Thieves leave a member of the guild alone (0xACC13, 0xAC6CC) */
int32_t dtu_lvl_keys = 1;           /* a door opened with a key does not lock again (0x94D0E) */
int32_t dtu_lvl_prison = 1;         /* the prison of the Shadow Thieves takes each item once (0xAA47B) */
int32_t dtu_lvl_scenery = 1;        /* scenery keeps its hit points when you come back to a level (0xBB01A) */
int32_t dtu_lvl_ending = 1;         /* the end sequence also runs without digital sound (0xA6A36) */
int32_t dtu_lvl_flags = 1;          /* a new character starts with the global script flags cleared (0x8C00D) */
int32_t dtu_lvl_edges = 1;          /* the edge of a wall stops a body only where the body reaches it (0x3E9EF) */

/* scratch for the replacements */
uint32_t dtu_fvi_newp, dtu_fvi_p0, dtu_fvi_p1, dtu_fvi_face, dtu_fvi_nv, dtu_fvi_rad, dtu_fvi_vl, dtu_fvi_seg, dtu_fvi_side;
int32_t dtu_fvi_dbg = 0;    /* DTU_EDGELOG: every result of check_line_to_face near the player is logged */
int32_t dtu_backstab_ok, dtu_guild_keep, dtu_mirt_level, dtu_scenery_hp, dtu_cure_before;
uint8_t dtu_prison_item[16];
int32_t dtu_prison_count;

#define OBJ_FIRST 0x2B0614
#define OBJ_SIZE  0x1DF
static int obj_index(uint32_t obj)
{
    uint32_t first = (uint32_t)(uintptr_t)DATA(OBJ_FIRST);
    if (obj < first || (obj - first) % OBJ_SIZE || (obj - first) / OBJ_SIZE >= 1000) return -1;
    return (int)((obj - first) / OBJ_SIZE);
}

/* 0xB337E (backstab check): the thief must attack from behind, i.e. on the
   back side of the victim's forward vector (+0x38). ECX = victim, EDX = the
   player. The replacement then lets only the victim itself decide whether
   it is aware (0xAC297), not every creature of the level (0xAC2F5). */
void rules_backstab(dtu_regs *r)
{
    const uint8_t *v = (const uint8_t *)PTR(ECX), *p = (const uint8_t *)PTR(EDX);
    const int32_t *vp = (const int32_t *)(v + 0x14), *pp = (const int32_t *)(p + 0x14), *fv = (const int32_t *)(v + 0x38);
    double dx = (pp[0] - vp[0]) / 65536.0, dz = (pp[2] - vp[2]) / 65536.0;
    double dot = fv[0] / 65536.0 * dx + fv[2] / 65536.0 * dz;
    dtu_backstab_ok = dot < 0;
    if (dtu_verbose >= 2) dtu_log("[rules] backstab: player %s the victim (%.2f)", dtu_backstab_ok ? "behind" : "not behind", dot);
}

/* The creature setup by name (0xAC7B2) makes the Shadow Thieves peaceful for
   a member of the guild (quest flag 67); add_npc (0xAC431), which runs next,
   made most of them hostile again. The objects made peaceful are noted here
   (with their signature, +0) and add_npc leaves them peaceful. */
static int32_t guild_sig[1000];
static uint8_t guild_set[1000];
void rules_guild_mark(dtu_regs *r)     /* ESI = the object */
{
    int i = obj_index(ESI);
    if (i < 0) return;
    guild_sig[i] = *(const int32_t *)PTR(ESI);
    guild_set[i] = 1;
}
void rules_guild_check(dtu_regs *r)    /* ECX = the object */
{
    int i = obj_index(ECX);
    dtu_guild_keep = i >= 0 && guild_set[i] && guild_sig[i] == *(const int32_t *)PTR(ECX);
    if (dtu_guild_keep && dtu_verbose >= 1) dtu_log("[rules] object %d: a Shadow Thief stays peaceful (member of the guild)", i);
}

/* Haste on the player (effect bit 0x20 of +0x89): the attack state time of
   the player's model (state_times[6], pm+0xFC) is halved while it lasts, and
   the gate of 0x41E36 no longer adds half a swing (0x41ED7, which made the
   attacks 1.5 times slower). The model's own value is restored at the end,
   unless the game has written a new one (another weapon) meanwhile. */
void rules_frame(void)
{
    static uint32_t h_pm;
    static int32_t h_base, h_set;
    uint32_t po = *(volatile uint32_t *)DATA(0x30DF14);
    if (dtu_verbose >= 1) {     /* the player's THAC0 (P+0x1A45) when it changes */
        static int last = -1000;
        int32_t idx = *(volatile int32_t *)DATA(0x13B924);
        int v = *(volatile int8_t *)DATA(0x1D4D78 + idx * 0x1B37);
        if (v != last) { dtu_log("[rules] THAC0 %d", v); last = v; }
    }
    if (!po) return;
    const uint8_t *o = (const uint8_t *)PTR(po);
    int32_t model = *(const int32_t *)(o + 0x162);
    if (model < 0 || model > 400) return;
    uint32_t pm = *(volatile uint32_t *)DATA(0x3880D0 + 4 * model);
    {   /* test: DTU_HASTE=1 gives the player the Haste effect */
        static int h = -1;
        if (h < 0) h = getenv("DTU_HASTE") != NULL;
        if (h) ((uint8_t *)PTR(po))[0x89] |= 0x20;
    }
    if (dtu_verbose >= 2) {     /* swings of the player */
        static int32_t lstart;
        int16_t st = *(const int16_t *)(o + 0x170);
        int32_t idx = *(volatile int32_t *)DATA(0x13B924), start = *(volatile int32_t *)DATA(0x1D3373 + idx * 0x1B37);
        if (st == 6 && start != lstart) { dtu_log("[rules] swing starts"); lstart = start; }
        if (dtu_verbose >= 3) { static unsigned long n; if (++n % 15 == 0) dtu_log("[rules] state %d frame %d start %.2f now %.2f model %d t6 %.2f", st, *(const int32_t *)(o + 0x172), start / 65536.0, *(volatile int32_t *)DATA(0x13CD30) / 65536.0, *(const int32_t *)(o + 0x162), *(int32_t *)PTR(*(volatile uint32_t *)DATA(0x3880D0 + 4 * *(const int32_t *)(o + 0x162)) + 0xFC) / 65536.0); }
    }
    int hasted = dtu_rule_haste && (o[0x89] & 0x20);
    if (h_pm && (h_pm != pm || !hasted)) {             /* end of Haste or another model: put the old value back */
        int32_t *t = (int32_t *)PTR(h_pm + 0xFC);
        if (*t == h_set) *t = h_base;
        h_pm = 0;
    }
    if (hasted && pm) {
        int32_t *t = (int32_t *)PTR(pm + 0xFC);
        if (h_pm == pm && *t != h_set) h_pm = 0;      /* the game wrote a new time (weapon change) */
        if (!h_pm && *t > 0) { h_pm = pm; h_base = *t; h_set = *t / 2; *t = h_set;
            if (dtu_verbose >= 1) dtu_log("[rules] Haste: attack time %.2f -> %.2f s", h_base / 65536.0, h_set / 65536.0); }
    }
}

/* check_line_to_face (0x3E8FD) asks check_sphere_to_face (0x3E7D9) about the
   point where the sphere touches the plane of a face. A point out of the face
   is a hit when it lies within the radius of an edge, in the plane, even if
   the sphere never comes that near the edge. Two leaning walls whose planes
   cross an opening close it: IBBALAR segment 496, the way out of the cell of
   the Ruby of Kossuth (planes 3.54 from the axis, the player's wall radius is
   larger). With dtu_lvl_edges such an edge hit counts only when the sphere
   reaches an edge of the face on its way from p0 to p1 (as in ASCENT,
   Dtu_fix_face_edge); the hit point is then the place of that contact.
   Only for a radius of 2.0 and more (the player 4.19 and 4.59, creatures);
   the lines of sight of the creatures (1.0) keep the test of the game.
   EAX = 2 (IT_EDGE) on entry; the arguments were saved by the replacements. */
static double sweep_edge(const int32_t *p0, const int32_t *p1, const int32_t *v0, const int32_t *v1, double r)
{
    double e[3], m[3], w[3], wp[3], mp[3], len = 0, we = 0, me = 0;
    for (int i = 0; i < 3; i++) {
        e[i] = (v1[i] - v0[i]) / 65536.0; m[i] = (p1[i] - p0[i]) / 65536.0; w[i] = (p0[i] - v0[i]) / 65536.0;
        len += e[i] * e[i];
    }
    len = sqrt(len);
    if (len < 1e-6) return -1;
    for (int i = 0; i < 3; i++) { e[i] /= len; we += w[i] * e[i]; me += m[i] * e[i]; }
    double a = 0, b = 0, c = -r * r, t;
    for (int i = 0; i < 3; i++) {
        wp[i] = w[i] - we * e[i]; mp[i] = m[i] - me * e[i];
        a += mp[i] * mp[i]; b += 2 * wp[i] * mp[i]; c += wp[i] * wp[i];
    }
    if (c <= 0) { if (b >= 0) return -1; t = 0; }     /* on the edge at p0: a hit only when moving toward it */
    else {
        if (a < 1e-9 || b >= 0) return -1;
        double disc = b * b - 4 * a * c;
        if (disc < 0) return -1;
        t = (-b - sqrt(disc)) / (2 * a);
        if (t < 0 || t > 1) return -1;
    }
    double s = we + t * me;                             /* an end of the edge is no hit */
    return (s < 0 || s > len) ? -1 : t;
}

void frame_face_edge(dtu_regs *r)
{
    if (dtu_fvi_dbg > 0) {
        uint32_t po = *(volatile uint32_t *)DATA(0x30DF14);
        const int32_t *pp = po ? (const int32_t *)((uint8_t *)PTR(po) + 0x14) : NULL, *q0 = (const int32_t *)PTR(dtu_fvi_p0), *q1 = (const int32_t *)PTR(dtu_fvi_p1);
        if (pp && abs(q0[0] - pp[0]) < 0x20000 && abs(q0[2] - pp[2]) < 0x20000 && EAX)
            dtu_log("[fvi] seg %d side %d face %d rad %.2f p0 %.2f %.2f %.2f p1 %.2f %.2f %.2f -> %d", (int)((dtu_fvi_seg - ADDR(DATA(0x2206A4))) / 0x218), dtu_fvi_side, dtu_fvi_face,
                (int32_t)dtu_fvi_rad / 65536.0, q0[0] / 65536.0, q0[1] / 65536.0, q0[2] / 65536.0, q1[0] / 65536.0, q1[1] / 65536.0, q1[2] / 65536.0, (int)EAX);
        if (EAX != 2 || !dtu_lvl_edges) return;
    }
    int32_t rad = (int32_t)dtu_fvi_rad;
    int nv = (int)dtu_fvi_nv, f = (int)dtu_fvi_face;
    if (rad < 0x20000 || nv < 3 || nv > 4 || f < 0 || f > 1) return;     /* bodies only: not the rays of sight (1.0) or small shots */
    const int32_t *vl = (const int32_t *)PTR(dtu_fvi_vl);
    const int32_t *p0 = (const int32_t *)PTR(dtu_fvi_p0), *p1 = (const int32_t *)PTR(dtu_fvi_p1);
    const int32_t *verts = (const int32_t *)DATA(0x215D84);
    double best = 2;
    for (int k = 0; k < nv; k++) {
        int a = vl[f * 3 + k], b = vl[f * 3 + (k + 1) % nv];
        if (a < 0 || b < 0 || a >= 4000 || b >= 4000) return;
        double t = sweep_edge(p0, p1, verts + a * 3, verts + b * 3, rad / 65536.0);
        if (t >= 0 && t < best) best = t;
    }
    {   static int lg = -1, n;
        if (lg < 0) lg = getenv("DTU_EDGELOG") != NULL;
        if (lg && n++ < 4000) dtu_log("[edge] rad %.2f face %d nv %d p0 %.2f %.2f %.2f p1 %.2f %.2f %.2f -> %s %.3f", rad / 65536.0, f, nv,
            p0[0] / 65536.0, p0[1] / 65536.0, p0[2] / 65536.0, p1[0] / 65536.0, p1[1] / 65536.0, p1[2] / 65536.0, best > 1 ? "none" : "hit", best);
    }
    if (best > 1) { EAX = 0; return; }                  /* IT_NONE */
    int32_t *np = (int32_t *)PTR(dtu_fvi_newp);
    for (int i = 0; i < 3; i++) np[i] = p0[i] + (int32_t)lround((double)(p1[i] - p0[i]) * best);
}

/* MakePlayer (0x8BEBC) clears the 19 mission flags (0x5ADC9) but not the 256
   global script flags in the player record (P+0x1A33, 0x1D4D4F), so a new
   character made after another one in the same session inherited its story
   (D-078; ASCENT Dtu_fix_script_new_char). */
void rules_new_character(void)
{
    int32_t idx = *(volatile int32_t *)DATA(0x13B924);
    if (idx < 0 || idx > 7) return;
    memset(DATA(0x1D4D4F + idx * 0x1B37), 0, 32);
    if (dtu_verbose >= 1) dtu_log("[rules] new character: global script flags cleared");
}
