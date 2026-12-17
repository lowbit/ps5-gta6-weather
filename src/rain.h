/* Rain fix: rain weather types get a cloud record with cloud cover, so they rain. */
#pragma once

#include <stdint.h>

#include "game.h"
#include "log.h"

#define RAIN_OFF_PATH LOG_DIR "/no-rain-fix" /* this file present: the Rain fix stays off */
#define RAIN_MAX_TYPES 512

typedef struct
{
    int off, said;        /* turned off by RAIN_OFF_PATH; whether the log says on or off yet */
    int n;                /* planned types, -1 when there is no plan for the current table */
    int tries, nokey, bad, waiting;
    int mods;             /* timecycle modifier count at the last poll: plans wait until it is the same twice */
    int empty;            /* types the last plan left out because their rain modifier had no values yet */
    int again, replans;   /* plan again on the next poll for those, at most TRIES times per table */
    int total, plan_written;
    uint64_t key[4];      /* types pointer, type count, records pointer, record count */
    uint16_t type[RAIN_MAX_TYPES];
    uint32_t name[RAIN_MAX_TYPES];
    uint64_t from[RAIN_MAX_TYPES], to[RAIN_MAX_TYPES];
    uint8_t done[RAIN_MAX_TYPES]; /* written at least once for this plan */
} Rain;

/* New game session: forgets the plan and reads the off switch again. */
void rain_reset(Rain *r);

/* Call on each poll once the version and the season tables have been checked. */
void rain_tick(Rain *r, const Game *g);
