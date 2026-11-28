/* Finding Grand Theft Auto VI on PS5 and reading and writing its memory. */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define GTA6_VERSION "01.002.001"

typedef struct
{
    pid_t pid;
    uintptr_t base, size; /* eboot mapping */
    char title[10];       /* PPSA38500 AU/NZ, PPSA01547 worldwide, PPSA29660 Japan */
    char version[32];
} Game;

/* 0 when GTA VI runs; fills pid, eboot base and size, title ID and content version. */
int game_find(Game *g);

/* 1 when [addr, addr + len) lies inside one readable entry of the game's memory map.
 * mdbg reads outside mapped memory can hang for good, so check heap pointers first. */
int game_readable(const Game *g, uint64_t addr, uint64_t len);

int game_read(const Game *g, uint64_t addr, void *out, size_t len);

/* Up to 64 bytes through the kernel's direct map (mdbg writes are refused for game memory). */
int game_write(const Game *g, uint64_t addr, const void *data, size_t len);

/* The game's memory map as text, one "start-end prot path" line per entry; returns bytes written. */
size_t game_maps(const Game *g, char *out, size_t size);
