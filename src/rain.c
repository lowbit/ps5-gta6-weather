/* SPDX-License-Identifier: GPL-3.0-only
 *
 * Rain fix (01.002.001). A weather type rains only when its cloud record (type +0x28, one of the
 * 0x170-byte records at [0xd796a18]) gives cloud cover. The seasons' rain and shower types and
 * SHOWER have a rain level (timecycle var 0x1f4 of the modifier named at type +0xc) but point at
 * records without clouds, one of them SUNNY's, so they never rain. Each such type gets a cloudy
 * record: RAIN's for a rain level of 0.8 or more, OVERCAST's below. Only that pointer changes: the
 * type keeps its own rain level and modifiers, and the schedule, the season and any script weather
 * stay as they are. The game reads the table every frame, so it shows within seconds.
 *
 * The data loader (0x3c686c0) builds the table again at a session start, so it is checked on every
 * poll: a planned type is written only while it still has its name and points at the exact
 * cloudless record it had. Found for VI-Patch PR #251 (2026-12-10); 24 types change on PPSA38500.
 */
#include "rain.h"

#include <string.h>
#include <unistd.h>

#include "log.h"

/* 01.002.001 eboot RVAs. */
#define RVA_TYPE_COUNT 0xd796a00u /* u32 weather types, then u32 cloud records */
#define RVA_RECORDS 0xd796a18u    /* cloud records, stride 0x170, name hash at +0 */
#define RVA_TYPES 0xd796a38u      /* weather types, stride 0x38: name +0, rain modifier +0xc, cloud record +0x28 */
#define RVA_REMAP 0xd796a54u      /* u32 count, then at +4 a pointer to {u32 base name, u32 type name} */
#define RVA_MOD_DICT 0xd797188u   /* timecycle modifiers, sorted by name: {u32 name, u32, u64 modifier} */
#define RVA_MOD_COUNT 0xd797190u  /* u16 */

#define TYPE_SIZE 0x38
#define RECORD_SIZE 0x170
#define MAX_RECORDS 64
#define MAX_REMAP 64
#define MAX_PARAMS 256
#define VAR_RAIN 0x1f4
#define HASH_RAIN 0x54a69840u     /* joaat("rain") */
#define HASH_OVERCAST 0xbb898d2du /* joaat("overcast") */
#define TRIES 40                  /* plans per table (2 minutes) before giving up until the table changes */

/* Cloud records without cloud cover (record +0 = name), measured live on records 17-24, the ones the rain types use:
 * a2db479f (17: SUNNY, spring 76), 6c98f28e (18: CLOUDS, SHOWER, spring 75), 40ef5bd1 (19: spring 72, 79),
 * 591dc3da (22: type 39, spring 73, 74, 77). */
static const uint32_t DRY[] = {0xa2db479f, 0x6c98f28e, 0x40ef5bd1, 0x591dc3da};

typedef struct
{
    uint32_t var;
    float a, b;
} Param;

_Static_assert(sizeof(Param) == 12, "modifier param");

static int read_rva(const Game *g, uint32_t rva, void *out, size_t len) { return game_read(g, g->base + rva, out, len); }

static int read_checked(const Game *g, uint64_t addr, void *out, size_t len)
{
    return !game_readable(g, addr, len) || game_read(g, addr, out, len) ? -1 : 0;
}

void rain_reset(Rain *r)
{
    memset(r, 0, sizeof(*r));
    r->n = -1;
    r->off = !access(RAIN_OFF_PATH, F_OK);
}

/* {types, type count, records, record count}; -1 while the table is not there (not loaded yet, or being built). */
static int table_key(const Game *g, uint64_t k[4])
{
    uint32_t counts[2];
    uint64_t types, records;
    if (read_rva(g, RVA_TYPE_COUNT, counts, sizeof(counts)) || read_rva(g, RVA_TYPES, &types, 8) ||
        read_rva(g, RVA_RECORDS, &records, 8))
        return -1;
    if (!types || !records || !counts[0] || counts[0] > RAIN_MAX_TYPES || !counts[1] || counts[1] > MAX_RECORDS)
        return -1;
    k[0] = types;
    k[1] = counts[0];
    k[2] = records;
    k[3] = counts[1];
    return 0;
}

/* Rain level of timecycle modifier `hash` into *level (0: no modifier, or no rain var). -1 when the modifier is not
 * readable or not in the dictionary (yet). The game's reader (0x7c46960) first maps the name through a remap list
 * at 0xd797148 that is empty on 01.002.001, so that list is not followed. */
static int rain_level(const Game *g, uint32_t hash, float *level)
{
    static Param params[MAX_PARAMS];
    uint64_t dict, mod;
    uint16_t n;
    uint32_t h;
    struct
    {
        uint32_t a, n;
        uint64_t list;
    } head;
    *level = 0;
    if (!hash)
        return 0;
    if (read_rva(g, RVA_MOD_DICT, &dict, 8) || read_rva(g, RVA_MOD_COUNT, &n, 2) || !dict || !n ||
        !game_readable(g, dict, n * 16ull))
        return -1;
    uint32_t lo = 0, hi = n;
    while (lo < hi)
    {
        uint32_t mid = (lo + hi) / 2;
        if (game_read(g, dict + mid * 16ull, &h, 4))
            return -1;
        if (h < hash)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo >= n || game_read(g, dict + lo * 16ull, &h, 4) || h != hash || game_read(g, dict + lo * 16ull + 8, &mod, 8) ||
        !mod || read_checked(g, mod, &head, sizeof(head)))
        return -1;
    if (!head.n)
        return 0;
    if (!head.list || head.n > MAX_PARAMS || read_checked(g, head.list, params, head.n * sizeof(Param)))
        return -1;
    for (uint32_t i = 0; i < head.n; i++)
        if (params[i].var == VAR_RAIN)
        {
            *level = params[i].a > 0 ? params[i].a : 0;
            break;
        }
    return 0;
}

/* Record index of pointer p, -1 when it is not the start of one. */
static int record_index(uint64_t p, const uint64_t k[4])
{
    uint64_t at = p - k[2];
    return p >= k[2] && at < k[3] * RECORD_SIZE && !(at % RECORD_SIZE) ? (int)(at / RECORD_SIZE) : -1;
}

/* Which types to move, from the table as it is now: their count, or -1 with the reason in *why. */
static int plan(Rain *r, const Game *g, const uint64_t k[4], const char **why)
{
    static uint8_t types[RAIN_MAX_TYPES * TYPE_SIZE];
    static uint32_t remap[MAX_REMAP * 2];
    static float level[RAIN_MAX_TYPES];
    uint8_t dry[MAX_RECORDS] = {0};
    uint32_t nt = (uint32_t)k[1], nr = (uint32_t)k[3], rn, name, mod, to_rain = 0, to_overcast = 0;
    uint64_t remap_p, p;
    int rain = -1, overcast = -1, n = 0;
    if (read_checked(g, k[0], types, nt * TYPE_SIZE))
        return *why = "weather types not readable", -1;
    if (!game_readable(g, k[2], nr * RECORD_SIZE))
        return *why = "cloud records not readable", -1;
    for (uint32_t i = 0; i < nr; i++)
    {
        if (game_read(g, k[2] + i * (uint64_t)RECORD_SIZE, &name, 4))
            return *why = "cloud records not readable", -1;
        for (size_t d = 0; d < sizeof(DRY) / sizeof(DRY[0]); d++)
            if (name == DRY[d])
                dry[i] = 1;
    }
    if (read_rva(g, RVA_REMAP, &rn, 4) || read_rva(g, RVA_REMAP + 4, &remap_p, 8) || !rn || rn > MAX_REMAP ||
        !remap_p || read_checked(g, remap_p, remap, rn * 8))
        return *why = "weather name table not readable", -1;
    for (uint32_t i = 0; i < rn; i++)
    {
        if (remap[i * 2] == HASH_RAIN)
            to_rain = remap[i * 2 + 1];
        if (remap[i * 2] == HASH_OVERCAST)
            to_overcast = remap[i * 2 + 1];
    }
    for (uint32_t i = 0; i < nt; i++)
    {
        memcpy(&name, types + i * TYPE_SIZE, 4);
        memcpy(&p, types + i * TYPE_SIZE + 0x28, 8);
        if (to_rain && name == to_rain)
            rain = record_index(p, k);
        if (to_overcast && name == to_overcast)
            overcast = record_index(p, k);
    }
    if (rain < 0 || overcast < 0 || dry[rain] || dry[overcast])
        return *why = "RAIN or OVERCAST cloud record not found", -1;
    for (uint32_t i = 0; i < nt; i++)
    {
        memcpy(&name, types + i * TYPE_SIZE, 4);
        memcpy(&mod, types + i * TYPE_SIZE + 0xc, 4);
        memcpy(&p, types + i * TYPE_SIZE + 0x28, 8);
        int rec = record_index(p, k);
        float lv;
        if (rec < 0 || !dry[rec])
            continue;
        if (rain_level(g, mod, &lv))
            return *why = "a rain modifier is not readable yet", -1;
        if (lv == 0)
            continue; /* no rain level: sunny, clouds and fog stay as they are */
        r->type[n] = (uint16_t)i;
        r->name[n] = name;
        r->from[n] = p;
        r->to[n] = k[2] + (uint64_t)(lv >= 0.8f ? rain : overcast) * RECORD_SIZE;
        level[n] = lv;
        n++;
    }
    if (!r->logged)
    {
        for (int i = 0; i < n; i++)
            log_line("Rain fix: type %u (%08x) rain %.2f: cloud record %d -> %d", r->type[i], r->name[i],
                     (double)level[i], record_index(r->from[i], k), record_index(r->to[i], k));
        log_line("Rain fix: %d weather types to change (RAIN record %d, OVERCAST record %d)", n, rain, overcast);
        r->logged = 1;
    }
    return n;
}

void rain_tick(Rain *r, const Game *g)
{
    uint64_t key[4], now[4];
    if (r->off)
    {
        if (!r->said_off)
            log_line("Rain fix off (%s exists)", RAIN_OFF_PATH);
        r->said_off = 1;
        return;
    }
    if (table_key(g, key))
    {
        if (!r->nokey)
            log_line("Rain fix: no weather type table yet, waiting");
        r->nokey = 1;
        memset(r->key, 0, sizeof(r->key));
        r->n = -1;
        return;
    }
    r->nokey = 0;
    if (memcmp(key, r->key, sizeof(key)))
    {
        /* a new table: act only when it is the same on the next poll */
        memcpy(r->key, key, sizeof(key));
        r->n = -1;
        r->tries = 0;
        r->bad = 0;
        return;
    }
    if (r->n < 0)
    {
        const char *why = "";
        if (r->tries >= TRIES)
            return;
        if ((r->n = plan(r, g, key, &why)) < 0)
        {
            if (++r->tries == 1)
                log_line("Rain fix: not ready (%s), trying again", why);
            if (r->tries == TRIES)
                log_line("Rain fix: gave up (%s); again when the weather table changes", why);
            return;
        }
    }
    if (table_key(g, now) || memcmp(now, key, sizeof(now)))
    {
        memset(r->key, 0, sizeof(r->key));
        r->n = -1;
        return;
    }
    if (!r->n)
        return;
    int written = 0, bad = 0;
    if (!game_readable(g, key[0], key[1] * TYPE_SIZE))
        bad = r->n;
    else
        for (int i = 0; i < r->n; i++)
        {
            uint8_t e[0x30];
            uint32_t name;
            uint64_t current, check = 0, at = key[0] + r->type[i] * (uint64_t)TYPE_SIZE;
            if (game_read(g, at, e, sizeof(e)))
            {
                bad++;
                continue;
            }
            memcpy(&name, e, 4);
            memcpy(&current, e + 0x28, 8);
            if (name != r->name[i])
            {
                /* the types moved under the plan: plan again on the next poll */
                log_line("Rain fix: type %u is no longer %08x, planning again", r->type[i], r->name[i]);
                r->n = -1;
                break;
            }
            if (current != r->from[i])
                continue; /* already cloudy (written before, or by the game) */
            if (game_write(g, at + 0x28, &r->to[i], 8) || game_read(g, at + 0x28, &check, 8) || check != r->to[i])
            {
                bad++;
                continue;
            }
            written++;
        }
    if (bad && !r->bad)
        log_line("Rain fix: %d weather type reads or writes failed", bad);
    if (bad)
        r->bad = 1;
    if (!written)
        return;
    if (r->total)
        log_line("Rain fix: weather types loaded again, %d written again", written);
    else
        log_line("Rain fix: %d weather types now rain (cloud record changed)", written);
    r->total += written;
}
