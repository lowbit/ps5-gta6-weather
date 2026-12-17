/* Rain fix: rain weather types get a cloud record with cloud cover, so they rain. */
#pragma once

#include <stdint.h>

#include "game.h"
#include "log.h"

#define RAIN_OFF_PATH LOG_DIR "/no-rain-fix" /* this file present: the Rain fix stays off */
#define RAIN_MAX_TYPES 512

typedef struct
{
    int off, said_off;    /* turned off by RAIN_OFF_PATH, and whether the log says so yet */
    int n;                /* planned types, -1 when there is no plan for the current table */
    int tries, logged, total, nokey, bad;
    uint64_t key[4];      /* types pointer, type count, records pointer, record count */
    uint16_t type[RAIN_MAX_TYPES];
    uint32_t name[RAIN_MAX_TYPES];
    uint64_t from[RAIN_MAX_TYPES], to[RAIN_MAX_TYPES];
} Rain;

/* New game session: forgets the plan and reads the off switch again. */
void rain_reset(Rain *r);

/* Call on each poll once the version and the season tables have been checked. */
void rain_tick(Rain *r, const Game *g);
