# Chrono Rift

A turn-based tactical RPG built as a **multi-process, multi-threaded Linux program**. Three cooperating processes share one game state through POSIX shared memory, and each operating-system mechanism (semaphores, pthreads, signals, `fork`/`exec`) drives a piece of the gameplay.

![Chrono Rift battle screen](docs/screenshot.png)

## Operating-system concepts in the game

| OS concept | Where it shows up |
| --- | --- |
| **Processes** (`fork` + `exec`) | The Arbiter starts the human-input process (HIP) and the AI process (ASP) as separate programs |
| **POSIX shared memory** (`shm_open`, `mmap`) | One `GameState` struct mapped into all three processes. There are no pipes or sockets anywhere |
| **Process-shared semaphores** (`sem_init`, pshared = 1) | `state_mutex` and `artifact_mutex` guard the state, and one wake-up semaphore per HIP signals its turn |
| **pthreads** | One thread per player character in the HIP and one per enemy in the ASP. The Arbiter runs the scheduler, deadlock monitor and renderer threads |
| **SIGSTOP / SIGCONT** | The Ultimate ability freezes the entire AI process for 10 seconds |
| **SIGALRM** | `alarm(10)` ends the Ultimate window: its handler sends `SIGCONT` to the AI |
| **SIGUSR1** | Stuns a unit: the handler in the target process sleeps for 3 seconds |
| **SIGCHLD / SIGTERM** | Children are reaped as they exit, and shutdown is clean |
| **Deadlock detection and recovery** | Two players each hold one artifact while waiting for the other's. A monitor thread spots the cycle every 2 s and forces a release |
| **Contiguous allocation** | Weapons need 2 to 10 adjacent inventory slots. When no gap is big enough, the fewest possible weapons are evicted to long-term storage |

## Architecture

```
arbiter (main process: owns the game state and enforces every rule)
├── POSIX shared memory: one GameState  ←→  hip  (human input, one pthread per player)
│                                       ←→  asp  (enemy AI, one pthread per enemy)
├── pthread  scheduler         stamina, turn order, applies actions, win/loss
├── pthread  deadlock monitor  breaks circular waits on artifacts
└── pthread  renderer          SFML window, turns key presses into requests
```

A move takes this path:
1. A key press becomes a **request** in shared memory.
2. The active player's thread in the HIP turns it into a **pending action**.
3. The Arbiter's scheduler validates and applies it.

Enemy threads in the ASP write their actions the same way. Only the Arbiter ever changes the game state.

## Gameplay

**Turns.** Every 100 ms each unit gains stamina in proportion to its speed. The first unit to fill its bar takes the next turn, and only one unit acts at a time. If an enemy hasn't acted within 3 seconds, its turn is skipped.

**Winning.** Defeat 10 enemies to win; lose all your party members and you lose. Fallen enemies are replaced until 10 have been beaten.

**Weapons.** Defeated enemies sometimes drop a weapon. Grab it with **P** within 15 seconds or an enemy takes it.

| Weapon | Slots | Damage |
| --- | --- | --- |
| Splinter Stick | 2 | 12 |
| Venom Dagger | 4 | 30 |
| Obsidian Axe | 5 | 45 |
| Thunderstaff | 6 | 50 |
| Frostbow | 6 | 48 |
| Iron Halberd | 7 | 55 |
| Lunar Blade (artifact) | 10 | 90 |
| Solar Core (artifact) | 10 | 95 |
| Eclipse Relic (artifact, appears after 3 kills) | 10 | 120 |

**Artifacts.** Only one unit can hold an artifact, and one more can queue for it. Hold both the Solar Core and the Lunar Blade to unlock the **Ultimate**: the whole AI process is suspended for 10 seconds.

**Stats.** Stats are derived from my roll number, 23i-0595:

| Stat | Formula | Range |
| --- | --- | --- |
| Player HP | 595 + 100 + random 0 to 900 | 695 to 1,595 |
| Player damage | last digit + 10 | 15 |
| Player speed | 100 ÷ party size | 25 to 100 |
| Enemy HP | last two digits + 50 + random 0 to 150 | 145 to 295 |
| Enemy damage | second-last digit + 10 | 19 |
| Enemy speed | 10 + random 0 to 20 | 10 to 30 |

## Controls

| Key | Action |
| --- | --- |
| `A` | Attack the first enemy |
| `Z` | Exhaust: drain an enemy's stamina |
| `W` | Attack with your first inventory weapon |
| `X` | Swap a weapon in from long-term storage |
| `H` | Heal 10% of max HP |
| `K` | Skip (keep 50% stamina) |
| `T` | Stun an enemy for 3 seconds |
| `C` / `V` | Take / release an artifact |
| `U` | Ultimate (needs Solar Core + Lunar Blade) |
| `P` | Pick up a dropped weapon |
| Arrow keys | Move the active player's sprite |
| `F12` | Save a screenshot |
| `Esc` | Quit |

## Build and run

You need Linux, or **WSL on Windows** (WSLg shows the window), with g++ and SFML 2.5+ or SFML 3.

```bash
sudo apt install g++ make libsfml-dev
git clone https://github.com/BigB-904/chrono-rift.git
cd chrono-rift
make
./bin/arbiter            # asks for the party size (1-4) and the input mode
```

```bash
./bin/arbiter 3 2              # 3 players, split over two HIP processes
./bin/arbiter 2 1 --autoplay   # demo: the computer plays your party too (also: make demo)
CHRONO_DEBUG=1 ./bin/arbiter   # trace every scheduler decision and IPC request
```

With no `DISPLAY` set, the game runs headless. `--autoplay` then plays a whole game in the terminal and prints the result.

Docker (Ubuntu 24.04 with SFML 2.6) is also available: `docker build -t chrono-rift . && docker run --rm chrono-rift`.

The game needs no art files. It draws its own backdrop and unit emblems, and uses system fonts. To use sprites and fonts, see [`assets/README.md`](assets/README.md).

## Project structure

```
src/
  shared_memory.h   GameState layout, weapon table, action codes, debug logging
  arbiter.cpp       shared memory setup, process spawning, scheduler, rules,
                    inventory allocator, artifacts and deadlock monitor, SFML renderer
  hip.cpp           human input process: one pthread per player character
  asp.cpp           enemy AI process: one pthread per enemy
assets/             optional fonts and sprites
Makefile            builds bin/arbiter, bin/hip and bin/asp
```

## Design notes

- **Signal handlers stay async-signal-safe.** The `SIGALRM` handler calls only `kill()` and sets a `sig_atomic_t` flag; the scheduler logs the event later. Waiting on a semaphore inside a handler could deadlock if the interrupted thread already holds it.
- **One authority.** The HIP and ASP never change the game state directly. They post a pending action, and the Arbiter validates every target index before using it.
- **Lock ordering.** Code that needs both locks always takes `state_mutex` before `artifact_mutex`, so the game's own locks can't deadlock.
- **Portable rendering.** A small compatibility layer lets the same code build against SFML 2 and SFML 3.

## License

[MIT](LICENSE)
