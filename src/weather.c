/* SPDX-License-Identifier: GPL-3.0-only
 *
 * gta6weather: keeps Grand Theft Auto VI's weather season on Rockstar's own calendar.
 *
 * GTA VI 01.002.001 picks each in-game day's weather pattern from the active cycle of the
 * active season set (WINTER, SPRING, SUMMER, AUTUMN; two cycles each). Every cycle in the
 * game data carries its start day of the year, but in practice the season never leaves the
 * WINTER default the data loader sets, and saves keep it, so a July game plays winter
 * weather (clear, cloudy, light rain, mist; no storms) for good.
 *
 * This payload does what a season script would. When the game is first seen, after a save
 * load or time skip, and at each new in-game day, it selects the cycle whose start day is
 * the latest on or before the in-game date (wrapping around the year), read live from the
 * game's tables, and writes what the game's own season switch writes: the set and cycle
 * index and a zero day offset. It never acts while a script holds a weather (a pinned type
 * or a timed transition), so missions, activities and cutscenes keep theirs. Which weather
 * each day gets stays Rockstar's schedule.
 *
 * Scripts also leave weather pins behind: one held clear weather in free roam with no
 * mission running, and nothing re-applied it once released. A pin held for
 * STALE_PIN_MINUTES of running in-game time (the clock stops in menus and some activities)
 * is released the way the game releases it: the pinned type set to -1.
 *
 * Runs until the console reboots; idle while the game is closed.
 * Log: /data/gta6weather/log.txt
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "game.h"
#include "notify.h"

#define LOG_DIR "/data/gta6weather"
#define LOG_PATH LOG_DIR "/log.txt"
#define POLL_SECONDS 3
#define JUMP_MINUTES 15 /* more game time than this between two polls: a save load or a time skip */
#ifndef STALE_PIN_MINUTES
#define STALE_PIN_MINUTES (8 * 60) /* about 50 minutes of play; missions rarely hold a weather that long */
#endif

/* 01.002.001 eboot RVAs. */
#define RVA_CLOCK 0xdcec6d0u
#define RVA_DAY_OFFSET 0xd796cc0u  /* i32 days + float; the game's switch zeroes both */
#define RVA_TARGET 0xd796d30u      /* weather type a scripted transition heads for, -1 none */
#define RVA_FORCED 0xd796d48u
#define RVA_PINNED 0xd796d4cu      /* weather type a script pinned, -1 none */
#define RVA_PATTERN_COUNT 0xd7970b0u
#define RVA_SETS 0xd7970b8u
#define RVA_SET_COUNT 0xd7970c0u
#define RVA_ACTIVE 0xd7970c8u      /* u32 set index, u32 cycle index */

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
    int32_t start; /* day of the year the cycle begins */
    uint64_t days;
    uint16_t count, capacity;
    uint8_t rest[20];
} CycleEntry;

_Static_assert(sizeof(SetEntry) == 0x18, "set entry");
_Static_assert(sizeof(CycleEntry) == 0x28, "cycle entry");

#define SET_COUNT 4
#define MAX_CYCLES 8

typedef struct
{
    uint32_t set, cycle, set_hash;
    int32_t start;
} Season;

static const char *const MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static void log_line(const char *fmt, ...)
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
static const char *season_name(uint32_t hash)
{
    switch (hash)
    {
    case 0x3eac282a: return "WINTER";
    case 0x6a4fdbc9: return "SPRING";
    case 0x91f6d955: return "SUMMER";
    case 0x6c51f409: return "AUTUMN";
    default: return NULL;
    }
}

static int read_rva(const Game *g, uint32_t rva, void *out, size_t len) { return game_read(g, g->base + rva, out, len); }

static int clock_valid(const Clock *c)
{
    return c->month >= 0 && c->month < 12 && c->day >= 1 && c->day <= 31 && c->hour >= 0 && c->hour < 24 &&
           c->minute >= 0 && c->minute < 60 && c->year > 1900 && c->year < 2600;
}

static int day_of_year(const Clock *c)
{
    static const int before[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    int y = c->year, leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return before[c->month] + c->day + (leap && c->month >= 2);
}

/* Monotonic for comparisons only (31-day months). */
static int64_t clock_minutes(const Clock *c)
{
    return (((int64_t)c->year * 12 + c->month) * 31 + c->day) * 1440 + c->hour * 60 + c->minute;
}

/* The cycle the game's data gives for the clock's date, after checking that the tables look
 * exactly as expected (four known seasons, sane cycles, active indices in range).
 * 0 on success, -1 while the data is not loaded, -2 when the tables do not match. */
static int expected_season(const Game *g, const Clock *c, const uint32_t active[2], Season *out)
{
    uint64_t sets_p;
    uint16_t set_count, pattern_count;
    SetEntry sets[SET_COUNT];
    if (read_rva(g, RVA_SETS, &sets_p, 8) || read_rva(g, RVA_SET_COUNT, &set_count, 2) ||
        read_rva(g, RVA_PATTERN_COUNT, &pattern_count, 2) || !set_count || !pattern_count)
        return -1; /* weather data not loaded yet */
    if (set_count != SET_COUNT)
        return -2;
    if (!game_readable(g, sets_p, sizeof(sets)) || game_read(g, sets_p, sets, sizeof(sets)))
        return -1;
    int today = day_of_year(c), found = 0;
    Season best = {.start = -1}, latest = {.start = -1};
    for (uint32_t s = 0; s < SET_COUNT; s++)
    {
        CycleEntry cycles[MAX_CYCLES];
        uint16_t n = sets[s].count;
        if (!season_name(sets[s].hash) || !n || n > MAX_CYCLES)
            return -2;
        if (!game_readable(g, sets[s].cycles, n * sizeof(CycleEntry)) ||
            game_read(g, sets[s].cycles, cycles, n * sizeof(CycleEntry)))
            return -1;
        if (s == active[0] && active[1] >= n)
            return -2;
        for (uint32_t i = 0; i < n; i++)
        {
            Season here = {s, i, sets[s].hash, cycles[i].start};
            if (cycles[i].start < 1 || cycles[i].start > 366 || !cycles[i].count || cycles[i].count > pattern_count * 4u)
                return -2;
            if (cycles[i].start <= today && cycles[i].start > best.start)
                best = here, found = 1;
            if (cycles[i].start > latest.start)
                latest = here;
        }
    }
    if (active[0] >= SET_COUNT)
        return -2;
    *out = found ? best : latest; /* before the first start day, last year's final cycle still runs */
    return 0;
}

typedef struct
{
    pid_t pid;
    int have_last, pending, idle;
    int64_t last_minutes, pin_since;
    int32_t last_day, pin_type;
} Session;

/* Releases a pin that stayed on for STALE_PIN_MINUTES of running game time. 1 when released. */
static int release_stale_pin(Session *s, const Game *g, const Clock *c, int64_t minutes, int jumped, int32_t pinned,
                             int32_t target, int32_t forced)
{
    if (pinned < 0 || target >= 0 || forced != 0)
    {
        s->pin_type = -1;
        return 0;
    }
    if (pinned != s->pin_type || jumped)
    {
        s->pin_type = pinned;
        s->pin_since = minutes;
        return 0;
    }
    if (minutes - s->pin_since < STALE_PIN_MINUTES)
        return 0;
    int32_t none = -1, check = 0;
    if (game_write(g, g->base + RVA_PINNED, &none, 4) || read_rva(g, RVA_PINNED, &check, 4) || check != -1)
    {
        log_line("releasing pinned weather type %d failed", pinned);
        return 0;
    }
    log_line("%d %s %02d: released weather type %d, pinned for %lld in-game minutes", c->year, MONTHS[c->month], c->day,
             pinned, (long long)(minutes - s->pin_since));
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
        memset(s, 0, sizeof(*s));
        return;
    }
    if (g.pid != s->pid)
    {
        memset(s, 0, sizeof(*s));
        s->pid = g.pid;
        s->pending = 1;
        log_line("GTA VI running: %s %s, pid %d", g.title, g.version, (int)g.pid);
    }
    if (s->idle)
        return;
    if (strcmp(g.version, GTA6_VERSION))
        return idle(s, "game version is not " GTA6_VERSION, &g);
    if (g.size < RVA_CLOCK + sizeof(Clock))
        return idle(s, "game executable is not the expected one", &g);
    Clock c;
    Season want;
    uint32_t active[2];
    int32_t pinned, target, forced;
    if (read_rva(&g, RVA_CLOCK, &c, sizeof(c)) || !clock_valid(&c) || read_rva(&g, RVA_ACTIVE, active, sizeof(active)) ||
        read_rva(&g, RVA_PINNED, &pinned, 4) || read_rva(&g, RVA_TARGET, &target, 4) || read_rva(&g, RVA_FORCED, &forced, 4))
        return;
    int r = expected_season(&g, &c, active, &want);
    if (r == -2)
        return idle(s, "weather tables do not match this build", &g);
    if (r)
        return;
    int64_t minutes = clock_minutes(&c);
    int jumped = !s->have_last || minutes < s->last_minutes || minutes - s->last_minutes > JUMP_MINUTES;
    if (jumped || c.day != s->last_day)
        s->pending = 1; /* first sight, save load or skip, or a new in-game day */
    s->have_last = 1;
    s->last_minutes = minutes;
    s->last_day = c.day;
    if (release_stale_pin(s, &g, &c, minutes, jumped, pinned, target, forced))
        pinned = -1;
    if (!s->pending)
        return;
    if (active[0] == want.set && active[1] == want.cycle)
    {
        s->pending = 0;
        return;
    }
    if (pinned >= 0 || target >= 0 || forced != 0)
        return; /* a script holds the weather: wait until it lets go */
    uint32_t now[2] = {want.set, want.cycle}, check[2];
    uint64_t zero = 0;
    if (game_write(&g, g.base + RVA_ACTIVE, now, sizeof(now)) || game_write(&g, g.base + RVA_DAY_OFFSET, &zero, 8) ||
        read_rva(&g, RVA_ACTIVE, check, sizeof(check)) || memcmp(now, check, sizeof(now)))
    {
        log_line("switch to set %u cycle %u failed", want.set, want.cycle);
        return;
    }
    s->pending = 0;
    log_line("%d %s %02d: set %u cycle %u -> %s (set %u) cycle %u, start day %d", c.year, MONTHS[c.month], c.day,
             active[0], active[1], season_name(want.set_hash), want.set, want.cycle, want.start);
    notify("GTA VI weather: %s for %d %s", season_name(want.set_hash), c.day, MONTHS[c.month]);
}

int main(void)
{
    syscall(SYS_thr_set_name, -1, "gta6weather.elf");
    mkdir(LOG_DIR, 0777);
    log_line("started");
    notify("GTA VI weather fix is running.");
    Session s = {0};
    for (;;)
    {
        poll_game(&s);
        sleep(POLL_SECONDS);
    }
}
