# gta6weather

PS5 payload that fixes the stuck weather in Grand Theft Auto VI 01.002.001 by keeping the weather season on the
game's own calendar.

## The bug

GTA VI picks each in-game day's weather from a season cycle: four seasons, two cycles each, 181 daily weather
patterns. Every cycle has a start day in the game data:

| Season | Cycles start |
| --- | --- |
| WINTER | 15 Dec, 7 Feb |
| SPRING | 5 Mar, 31 Mar |
| SUMMER | 29 Apr, 29 Jun |
| AUTUMN | 7 Sep, 28 Oct |

Two things break it in 01.002.001:

1. The season never moves. The game loads WINTER as its default and saves keep whatever season is active, so a
   game whose in-game date is in July still runs a WINTER cycle: clear, cloudy, light rain and mist, never a storm,
   heavy rain or hurricane.
2. Scripts lock the weather (missions, activities and menus do this on purpose) and some locks are never released.
   One was found holding clear weather in free roam with no mission running; while a lock is on, the daily
   schedule is ignored completely.

## What it does

- Waits for GTA VI to run.
- When it first sees the game, after a save load or time skip, and at each new in-game day, it selects the cycle
  whose start day is the latest on or before the in-game date, read from the game's own tables.
- Writes what the game's own season switch writes: season, cycle, day offset 0.
- Does nothing while a script holds the weather (missions, activities, cutscenes, menus) and acts once it lets go.
- Releases a weather lock that stays on for 8 in-game hours of play (about 50 minutes; the clock stops in menus
  and some activities), the same way the game releases one. A mission that holds its weather longer than that
  loses it.
- Which weather each day gets is still Rockstar's schedule.
- Nothing on disk is changed. Your save keeps the corrected season the next time you save.

## Requirements

- Jailbroken PS5 that runs payloads (elfldr, Payload Manager). Tested on firmware 13.00 with kstuff-lite
  1.15-dr-test3.
- GTA VI 01.002.001. Tested on PPSA38500 (AU/NZ). PPSA01547 (worldwide) and PPSA29660 (Japan) are accepted but
  untested: the payload checks the weather tables first and does nothing if they do not match.

## Install

1. Download `gta6weather.elf` from [Releases](../../releases).
2. Load it with Payload Manager or send it to elfldr: `nc <ps5-ip> 9021 < gta6weather.elf`.
3. Play. A notification confirms it runs, and others show each season change (for example
   `GTA VI weather: SUMMER for 27 Jul`) and each released lock.

It keeps running until the console reboots, so add it to Payload Manager's autoload list if you want it every
boot. It survives rest mode.

## Notes

- Game version 01.002.001 only. On any other version it shows a notification and does nothing.
- Do not combine it with VI-Patch's "Weather fix", which replaces the schedule with a scrambled one.
- Seasons change slowly: an in-game day is about two and a half hours of play.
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
| `0xdcec6d0` | In-game clock (day, month 0-11, year, hour, minute, second) |
| `0xd7970b8` | Season sets, stride 0x18: name hash, cycles pointer, cycle count |
| | Cycles, stride 0x28: name hash, start day of year, day pattern list, count |
| `0xd7970c8` | Active set and cycle index |
| `0xd796cc0` | Day offset, reset to 0 by every season switch |
| `0xd796d4c` | Weather type pinned by a script, -1 when none |
| `0xd796d30` | Target of a scripted weather transition, -1 when none |

Reads go through mdbg after checking the address against the game's memory map. Writes go through the kernel's
direct map, since mdbg writes are refused for game memory.

## Credits

- [ps5-payload-dev SDK](https://github.com/ps5-payload-dev/sdk) and notify helper by John Törnblom.
- Direct-map write adapted from [gt7patcher](https://github.com/jimnastic89/gt7patcher) (GPL-3.0), which adapted
  [ps-patch-system](https://github.com/illusionyy/ps-patch-system) (Apache-2.0).

## License

GPL-3.0. See [LICENSE](LICENSE).
