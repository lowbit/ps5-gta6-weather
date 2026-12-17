/* SPDX-License-Identifier: GPL-3.0-only
 *
 * gta6weather: fixes Grand Theft Auto VI's stuck weather (01.002.001).
 *
 * GTA VI picks each in-game day's weather from the active cycle of the active season set
 * (WINTER, SPRING, SUMMER, AUTUMN; two cycles each). The season follows the story: the game
 * keeps story progress flags, and five of them select a season and cycle (mapping found by
 * VI-Patch's ZiZc3, TaPiOn- and idarius). In 01.002.001 the season falls back to the WINTER
 * default the data loader sets, and saves keep whatever was active, so a game further on in
 * the story still runs early, mild weather.
 *
 * Season: when the game is first seen, after a save load, and when a new story flag appears,
 * this selects the season the furthest flag gives and writes what the game's own season
 * switch writes (set and cycle index, day offset 0). A season a script picks on purpose is
 * left alone until the next load or story step.
 *
 * Locks: scripts pin a weather type (missions, activities, menus) and some never release
 * it; one held clear weather in free roam with no mission running. GTA never saves during a
 * mission, so a pin is released (pinned type -1, as the game does) only when it is still on
 * SAVE_GRACE_MINUTES of running game time after a save, or after STALE_PIN_MINUTES of
 * running game time. The clock stops in menus and some activities, so that time does not count.
 *
 * Season and locks are left alone while a script holds the weather (pinned type, timed transition
 * or timed override); the Rain fix applies to scripted weather too. Which weather each day
 * gets stays Rockstar's schedule.
 *
 * Rain: rain weather types get the cloud cover they need to rain (rain.c).
 *
 * Runs until the console reboots; idle while the game is closed.
 * Log: /data/gta6weather/log.txt
 */
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "game.h"
#include "log.h"
#include "notify.h"
#include "rain.h"

#define VERSION "1.2.0"
#define POLL_SECONDS 3
#define JUMP_MINUTES 15 /* more game time than this between two polls: a save load or a time skip */
#ifndef STALE_PIN_MINUTES
#define STALE_PIN_MINUTES (24 * 60) /* a whole in-game day, about 2.6 hours of play */
#endif
#define SAVE_GRACE_MINUTES 10 /* about a minute of play after a save, for mission cleanup to finish */

/* 01.002.001 eboot RVAs. */
#define RVA_CLOCK 0xdcec6d0u
#define RVA_DAY_OFFSET 0xd796cc0u  /* i32 days + float; the game's switch zeroes both */
#define RVA_TARGET 0xd796d30u      /* weather type a scripted transition heads for, -1 none */
#define RVA_HOLD_UNTIL 0xd796d48u  /* end time of a scripted weather override, 0 none */
#define RVA_PINNED 0xd796d4cu      /* weather type a script pinned, -1 none */
#define RVA_PATTERN_COUNT 0xd7970b0u
#define RVA_SETS 0xd7970b8u
#define RVA_SET_COUNT 0xd7970c0u
#define RVA_ACTIVE 0xd7970c8u      /* u32 set index, u32 cycle index */
#define RVA_FLAG_COUNT 0xc3546b8u  /* story flag hash set: u32 slot count, then the table pointer */
#define RVA_FLAG_TABLE 0xc3546c0u

typedef struct
{
    int32_t weekday, day, month, year, hour, minute, second, ms; /* month 0-11 */
} Clock;

typedef struct
{
    uint32_t hash, pad;
    uint64_t cycles;
    uint16_t count, capacity;
    uint32_t pad2;
} SetEntry;

typedef struct
{
    uint32_t hash;
    int32_t start;
    uint64_t days;
    uint16_t count, capacity;
    uint8_t rest[20];
} CycleEntry;

typedef struct
{
    uint32_t hash, value, extra;
} FlagEntry;

_Static_assert(sizeof(SetEntry) == 0x18, "set entry");
_Static_assert(sizeof(CycleEntry) == 0x28, "cycle entry");
_Static_assert(sizeof(FlagEntry) == 12, "flag entry");

#define SET_COUNT 4
#define MAX_CYCLES 8
#define MAX_FLAG_SLOTS 65536

/* Story flag -> season and cycle name hashes, furthest in the story first (VI-Patch's mapping). */
static const struct
{
    uint32_t flag, set, cycle;
    const char *name;
} STORY[] = {
    {0x98175b29, 0x6c51f409, 0xb0f34e0c, "AUTUMN cycle 0"},
    {0x47b03a5c, 0x91f6d955, 0xe402eeea, "SUMMER cycle 0"},
    {0x35c1167e, 0x6a4fdbc9, 0x6f9d6d8a, "SPRING cycle 1"},
    {0x63f7f2eb, 0x6a4fdbc9, 0x011cfbc6, "SPRING cycle 0"},
    {0x01612dbb, 0x3eac282a, 0xd74c17e3, "WINTER cycle 1"},
};
#define STORY_COUNT (int)(sizeof(STORY) / sizeof(STORY[0]))

void log_line(const char *fmt, ...)
{
    struct stat st;
    if (!stat(LOG_PATH, &st) && st.st_size > 256 * 1024)
        rename(LOG_PATH, LOG_PATH ".1");
    FILE *f = fopen(LOG_PATH, "a");
    if (!f)
        return;
    time_t now = time(NULL);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(f, "%s ", stamp);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* joaat of the set names; any other hash means the tables are not the ones this was built for. */
static int known_season(uint32_t hash)
{
    return hash == 0x3eac282a || hash == 0x6a4fdbc9 || hash == 0x91f6d955 || hash == 0x6c51f409;
}

static int read_rva(const Game *g, uint32_t rva, void *out, size_t len) { return game_read(g, g->base + rva, out, len); }

static int clock_valid(const Clock *c)
{
    return c->month >= 0 && c->month < 12 && c->day >= 1 && c->day <= 31 && c->hour >= 0 && c->hour < 24 &&
           c->minute >= 0 && c->minute < 60 && c->year > 1900 && c->year < 2600;
}

/* Monotonic for comparisons only (31-day months). */
static int64_t clock_minutes(const Clock *c)
{
    return (((int64_t)c->year * 12 + c->month) * 31 + c->day) * 1440 + c->hour * 60 + c->minute;
}

/* Game time in seconds since 1970, the scale the game stores weather hold end times in
 * (0x14eee66 writes them, 0x151f8a6 compares them). */
static int64_t clock_seconds(const Clock *c, int32_t day_offset)
{
    int64_t y = c->year - (c->month < 2), m = c->month + 1, era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400, doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + c->day - 1;
    int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468 + day_offset;
    return days * 86400 + c->hour * 3600 + c->minute * 60 + c->second;
}

/* Index into STORY of the furthest story flag the game has set, STORY_COUNT when none. -1 on a read failure. */
static int story_step(const Game *g)
{
    uint32_t slots;
    uint64_t table;
    static FlagEntry flags[MAX_FLAG_SLOTS];
    if (read_rva(g, RVA_FLAG_COUNT, &slots, 4) || read_rva(g, RVA_FLAG_TABLE, &table, 8))
        return -1;
    if (!slots || !table)
        return STORY_COUNT;
    if (slots > MAX_FLAG_SLOTS || (slots & (slots - 1)) || !game_readable(g, table, slots * sizeof(FlagEntry)) ||
        game_read(g, table, flags, slots * sizeof(FlagEntry)))
        return -1;
    int best = STORY_COUNT;
    for (uint32_t i = 0; i < slots; i++)
        for (int k = 0; k < best; k++)
            if (flags[i].hash == STORY[k].flag)
                best = k;
    return best;
}

/* Finds set and cycle indices for STORY[step] in the game's tables, after checking that the
 * tables look as expected (four known seasons, sane cycles, active indices in range).
 * 0 on success, -1 while the data is not loaded, -2 when the tables do not match. */
static int story_season(const Game *g, int step, const uint32_t active[2], uint32_t out[2])
{
    uint64_t sets_p;
    uint16_t set_count, pattern_count;
    SetEntry sets[SET_COUNT];
    if (read_rva(g, RVA_SETS, &sets_p, 8) || read_rva(g, RVA_SET_COUNT, &set_count, 2) ||
        read_rva(g, RVA_PATTERN_COUNT, &pattern_count, 2) || !set_count || !pattern_count)
        return -1; /* weather data not loaded yet */
    if (set_count != SET_COUNT || active[0] >= SET_COUNT)
        return -2;
    if (!game_readable(g, sets_p, sizeof(sets)) || game_read(g, sets_p, sets, sizeof(sets)))
        return -1;
    int found = 0;
    for (uint32_t s = 0; s < SET_COUNT; s++)
    {
        CycleEntry cycles[MAX_CYCLES];
        uint16_t n = sets[s].count;
        if (!known_season(sets[s].hash) || !n || n > MAX_CYCLES)
            return -2;
        if (!game_readable(g, sets[s].cycles, n * sizeof(CycleEntry)) ||
            game_read(g, sets[s].cycles, cycles, n * sizeof(CycleEntry)))
            return -1;
        if (s == active[0] && active[1] >= n)
            return -2;
        for (uint32_t i = 0; i < n; i++)
        {
            if (!cycles[i].count || cycles[i].count > pattern_count * 4u)
                return -2;
            if (step < STORY_COUNT && sets[s].hash == STORY[step].set && cycles[i].hash == STORY[step].cycle)
            {
                out[0] = s;
                out[1] = i;
                found = 1;
            }
        }
    }
    return step < STORY_COUNT && !found ? -2 : 0;
}

typedef struct
{
    pid_t pid;
    int have_last, pending, idle, step, have_active;
    uint32_t last_active[2], written[2];
    int64_t last_minutes, pin_since, saved_at, last_save;
    int32_t pin_type;
    Rain rain;
} Session;

static void session_reset(Session *s, pid_t pid)
{
    memset(s, 0, sizeof(*s));
    s->pid = pid;
    s->step = -1;
    s->pin_type = -1;
    s->saved_at = -1;
    s->last_save = -1; /* no baseline yet: saves older than the first poll do not count */
    s->written[0] = s->written[1] = UINT32_MAX;
    rain_reset(&s->rain);
}

/* Newest write time of the game's save slots (sdimg_SAVEDATASARC*) across all users, 0 if none. */
static int64_t latest_save(const char *title)
{
    int64_t newest = 0;
    DIR *home = opendir("/user/home");
    if (!home)
        return 0;
    for (struct dirent *u; (u = readdir(home));)
    {
        char dir[160], path[320];
        if (u->d_name[0] == '.')
            continue;
        snprintf(dir, sizeof(dir), "/user/home/%s/savedata_prospero/%.9s", u->d_name, title);
        DIR *d = opendir(dir);
        if (!d)
            continue;
        for (struct dirent *e; (e = readdir(d));)
        {
            struct stat st;
            if (strncmp(e->d_name, "sdimg_SAVEDATASARC", 18))
                continue;
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            if (!stat(path, &st) && st.st_mtime > newest)
                newest = st.st_mtime;
        }
        closedir(d);
    }
    closedir(home);
    return newest;
}

/* Releases a pin a script left behind: still on SAVE_GRACE_MINUTES after a save, or on for
 * STALE_PIN_MINUTES, both in running game time. 1 when released. */
static int release_stale_pin(Session *s, const Game *g, const Clock *c, int64_t minutes, int jumped, int32_t pinned,
                             int held)
{
    int64_t save = latest_save(g->title);
    int saved = s->last_save >= 0 && save > s->last_save;
    if (save > s->last_save)
        s->last_save = save;
    if (pinned < 0 || held)
    {
        s->pin_type = -1;
        return 0;
    }
    if (pinned != s->pin_type || jumped)
    {
        s->pin_type = pinned;
        s->pin_since = minutes;
        s->saved_at = saved && !jumped ? minutes : -1;
        return 0;
    }
    if (saved)
        s->saved_at = minutes; /* a save while this pin is on: no mission owns it */
    const char *why = s->saved_at >= 0 && minutes - s->saved_at >= SAVE_GRACE_MINUTES ? "still on after a save"
                      : minutes - s->pin_since >= STALE_PIN_MINUTES                  ? "on for a whole in-game day"
                                                                                     : NULL;
    if (!why)
        return 0;
    int32_t none = -1, check = 0;
    if (game_write(g, g->base + RVA_PINNED, &none, 4) || read_rva(g, RVA_PINNED, &check, 4) || check != -1)
    {
        log_line("releasing pinned weather type %d failed", pinned);
        return 0;
    }
    log_line("%d-%02d-%02d %02d:%02d: released weather type %d (%s), pinned for %lld in-game minutes", c->year,
             c->month + 1, c->day, c->hour, c->minute, pinned, why, (long long)(minutes - s->pin_since));
    notify("GTA VI weather: released a weather lock a script left behind");
    s->pin_type = -1;
    return 1;
}

static void idle(Session *s, const char *why, const Game *g)
{
    if (s->idle)
        return;
    s->idle = 1;
    log_line("%s %s: %s, doing nothing", g->title, g->version, why);
    notify("GTA VI weather fix: %s, so it does nothing.", why);
}

static void poll_game(Session *s)
{
    Game g;
    if (game_find(&g))
    {
        if (s->pid)
            log_line("GTA VI closed");
        session_reset(s, 0);
        return;
    }
    if (g.pid != s->pid)
    {
        session_reset(s, g.pid);
        log_line("GTA VI running: %s %s, pid %d", g.title, g.version, (int)g.pid);
    }
    if (s->idle)
        return;
    if (strcmp(g.version, GTA6_VERSION))
        return idle(s, "game version is not " GTA6_VERSION, &g);
    if (g.size < RVA_CLOCK + sizeof(Clock))
        return idle(s, "game executable is not the expected one", &g);
    Clock c;
    uint32_t active[2], want[2] = {0, 0};
    int32_t pinned, target, hold_until, day_offset;
    if (read_rva(&g, RVA_CLOCK, &c, sizeof(c)) || !clock_valid(&c) || read_rva(&g, RVA_ACTIVE, active, sizeof(active)) ||
        read_rva(&g, RVA_PINNED, &pinned, 4) || read_rva(&g, RVA_TARGET, &target, 4) ||
        read_rva(&g, RVA_HOLD_UNTIL, &hold_until, 4) || read_rva(&g, RVA_DAY_OFFSET, &day_offset, 4))
        return;
    /* The game keeps a timed hold while its end time is not past and zeroes it after; that
     * clean-up does not always run, so an expired hold is cleared here the same way. */
    if (hold_until > 0 && hold_until < clock_seconds(&c, day_offset))
    {
        int32_t zero = 0;
        if (!game_write(&g, g.base + RVA_HOLD_UNTIL, &zero, 4))
        {
            log_line("%d-%02d-%02d %02d:%02d: cleared an expired weather hold", c.year, c.month + 1, c.day, c.hour,
                     c.minute);
            hold_until = 0;
        }
    }
    int step = story_step(&g);
    if (step < 0)
        return;
    int r = story_season(&g, step, active, want);
    if (r == -2)
        return idle(s, "weather tables do not match this build", &g);
    if (r)
        return;
    rain_tick(&s->rain, &g);

    int64_t minutes = clock_minutes(&c);
    int jumped = s->have_last && (minutes < s->last_minutes || minutes - s->last_minutes > JUMP_MINUTES);
    int changed = s->have_active && (active[0] != s->last_active[0] || active[1] != s->last_active[1]);
    int ours = active[0] == s->written[0] && active[1] == s->written[1];
    if (!s->have_last || jumped || step != s->step)
        s->pending = 1; /* first sight, a save load or skip, or a new story step */
    else if (changed && !ours)
        s->pending = 0; /* a script picked this season on purpose: leave it until the next load or step */
    s->have_last = 1;
    s->last_minutes = minutes;
    s->step = step;
    s->have_active = 1;
    s->last_active[0] = active[0];
    s->last_active[1] = active[1];

    int held = target >= 0 || hold_until != 0;
    if (release_stale_pin(s, &g, &c, minutes, jumped, pinned, held))
        pinned = -1;
    if (!s->pending)
        return;
    if (step == STORY_COUNT || (active[0] == want[0] && active[1] == want[1]))
    {
        s->pending = 0; /* no story flag yet (the default season is right), or already there */
        return;
    }
    if (pinned >= 0 || held)
        return; /* a script holds the weather: wait until it lets go */
    uint64_t zero = 0;
    uint32_t check[2];
    if (game_write(&g, g.base + RVA_ACTIVE, want, sizeof(want)) || game_write(&g, g.base + RVA_DAY_OFFSET, &zero, 8) ||
        read_rva(&g, RVA_ACTIVE, check, sizeof(check)) || memcmp(want, check, sizeof(want)))
    {
        log_line("switch to %s failed", STORY[step].name);
        return;
    }
    s->pending = 0;
    s->written[0] = want[0];
    s->written[1] = want[1];
    s->last_active[0] = want[0];
    s->last_active[1] = want[1];
    log_line("%d-%02d-%02d %02d:%02d: story step %d: set %u cycle %u -> %s", c.year, c.month + 1, c.day, c.hour,
             c.minute, STORY_COUNT - step, active[0], active[1], STORY[step].name);
    notify("GTA VI weather: %s, as the story stands", STORY[step].name);
}

int main(void)
{
    syscall(SYS_thr_set_name, -1, "gta6weather.elf");
    mkdir(LOG_DIR, 0777);
    log_line("started, version " VERSION);
    notify("GTA VI weather fix " VERSION " is running.");
    static Session s;
    session_reset(&s, 0);
    for (;;)
    {
        poll_game(&s);
        sleep(POLL_SECONDS);
    }
}
