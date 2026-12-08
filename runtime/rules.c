/* Undermountain Enhanced - corrections of the AD&D rules and of the levels
   of DTU 1.3. Most of them are instruction replacements in
   recomp/instruction_replacements.sci that read the switches below
   (recomp/x64/extern.inc); this file has the parts that need C.
   Many of these defects were found and documented by ASCENT-DTU (Jon
   Tamayo, github.com/vorvek/ASCENT-DTU); each one was checked again in the
   code of DTUGAME.EXE 1.3 before it was changed here. */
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

/* scratch for the replacements */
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
