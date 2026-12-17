# gta6weather

PS5 payload that fixes the stuck weather in Grand Theft Auto VI 01.002.001.

## The bug

GTA VI picks each in-game day's weather from a season cycle: four seasons (WINTER, SPRING, SUMMER, AUTUMN), two
cycles each, 181 daily weather patterns. The season follows the story: the game keeps story progress flags, and
five of them select a season and cycle.

| Story flag | Season |
| --- | --- |
| `0x01612dbb` | WINTER cycle 1 |
| `0x63f7f2eb` | SPRING cycle 0 |
| `0x35c1167e` | SPRING cycle 1 |
| `0x47b03a5c` | SUMMER cycle 0 |
| `0x98175b29` | AUTUMN cycle 0 |

Four things break it in 01.002.001:

1. The season falls back to the WINTER default the game loads with, and saves keep whatever season is active, so
   a game further on in the story still runs early, mild weather: no storms, heavy rain or hurricanes.
2. Scripts lock the weather to one type (missions, activities and menus do this on purpose) and some locks are
   never released. One was found holding clear weather in free roam with no mission running.
3. Timed weather holds are not always cleared after their end time.
4. The seasons' rain days and Shower point at cloud records without clouds, so they never rain.

While a lock or hold is on, the daily schedule is ignored completely.

## What it does

- Season: when the game starts, after a save load, and when a new story flag appears, it sets the season the
  furthest story flag gives, writing what the game's own season switch writes. A season a script picks on purpose
  is left alone.
- Locks: a lock is released only if it is still on about a minute of play after a save, or after a whole in-game
  day (about 2.6 hours of play). GTA never saves during a mission, so mission weather is never touched.
- Holds: a timed hold whose end time has passed is cleared, as the game itself does.
- Rain: the seasons' rain days and Shower get the cloud cover they need, so they rain again. To turn it off, create
  `/data/gta6weather/no-rain-fix` and restart the game.
- Nothing happens to the season or locks while a script holds the weather; the Rain fix applies to scripted
  weather too. Which weather each day gets is still Rockstar's schedule.
- Nothing on disk is changed. Your save keeps the corrected season the next time you save.

## Requirements

- Jailbroken PS5 that runs payloads (elfldr, Payload Manager). Tested on firmware 13.00 with kstuff-lite
  1.15-dr-test3.
- GTA VI 01.002.001. Tested on PPSA38500 (AU/NZ). PPSA01547 (worldwide) and PPSA29660 (Japan) are accepted but
  untested: the payload checks the weather tables first and does nothing if they do not match.

## Install

1. Download `gta6weather.elf` from [Releases](../../releases).
2. Load it with Payload Manager or send it to elfldr: `nc <ps5-ip> 9021 < gta6weather.elf`.
3. Play. Notifications show each season change and each released lock.

It keeps running until the console reboots, so add it to Payload Manager's autoload list if you want it every
boot. It survives rest mode.

## Notes

- Game version 01.002.001 only. On any other version it shows a notification and does nothing.
- Never run it with VI-Patch or Leonida: both drive the weather themselves, and Leonida has its own Rain fix.
- Close Game can hang with CE-108255-1 when no close game fix runs. That is the game's own bug, not this payload;
  use a close game fix patch next to it.
- Log: `/data/gta6weather/log.txt`.

## Build

With the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk) installed:

```sh
make
```

Output: `build/gta6weather.elf`.

## How it works

Addresses are eboot RVAs for 01.002.001.

| RVA | What |
| --- | --- |
| `0xc3546b8` | Story flag hash set: slot count, then table pointer (12-byte entries, hash first) |
| `0xdcec6d0` | In-game clock (day, month 0-11, year, hour, minute, second) |
| `0xd7970b8` | Season sets, stride 0x18: name hash, cycles pointer, cycle count |
| | Cycles, stride 0x28: name hash, day of year, day pattern list, count |
| `0xd7970c8` | Active set and cycle index |
| `0xd796cc0` | Day offset, reset to 0 by every season switch |
| `0xd796d4c` | Weather type pinned by a script, -1 when none |
| `0xd796d30` | Target of a scripted weather transition, -1 when none |
| `0xd796d48` | End time of a timed weather hold, seconds since 1970 in game time, 0 when none |

Reads go through mdbg after checking the address against the game's memory map. Writes go through the kernel's
direct map, since mdbg writes are refused for game memory. Saves are detected from the modification time of the
game's save slots (`sdimg_SAVEDATASARC*`).

## Credits

- Story flag to season mapping: [VI-Patch](https://github.com/ZiZc3/VI-Patch) by ZiZc3, TaPiOn- and idarius.
- [ps5-payload-dev SDK](https://github.com/ps5-payload-dev/sdk) and notify helper by John Törnblom.
- Direct-map write adapted from [gt7patcher](https://github.com/jimnastic89/gt7patcher) (GPL-3.0), which adapted
  [ps-patch-system](https://github.com/illusionyy/ps-patch-system) (Apache-2.0).

## License

GPL-3.0. See [LICENSE](LICENSE).
