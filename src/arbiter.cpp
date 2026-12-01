/*
 * arbiter.cpp — Game Arbiter (Central Authority)
 *
 * Threading: pthreads only. No <atomic>, no <thread>.
 * IPC:       Shared memory + unnamed semaphores only. No pipes.
 * Signals:
 *   SIGALRM  — ends Ultimate 10-s window; handler sends SIGCONT to ASP (§8)
 *              also used for NPC 3-s timeout (§8 timeout policy)
 *   SIGTERM  — player quit; sent by HIP (§10)
 *   SIGCHLD  — reap dead child processes
 * The SFML window, the scheduler and the deadlock monitor each run on their
 * own pthread.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <csignal>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>
#include <limits.h>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>

#include <SFML/Graphics.hpp>
#if SFML_VERSION_MAJOR >= 3
#include <optional>
#endif

#include "shared_memory.h"

// ── SFML 2 / SFML 3 compatibility ─────────────────────────────────────────────
// Ubuntu 22.04/24.04 ship SFML 2.5/2.6 and newer distributions ship SFML 3,
// whose API changed in a few places. These helpers cover the differences; the
// rest of the file only uses calls that exist in both versions.
namespace gfx {

inline sf::VideoMode video_mode(unsigned w, unsigned h)
{
#if SFML_VERSION_MAJOR >= 3
    return sf::VideoMode({w, h});
#else
    return sf::VideoMode(w, h);
#endif
}

inline bool load_font(sf::Font& font, const std::string& path)
{
#if SFML_VERSION_MAJOR >= 3
    return font.openFromFile(path);
#else
    return font.loadFromFile(path);
#endif
}

inline sf::Text make_text(const sf::Font& font, const std::string& s, unsigned size)
{
#if SFML_VERSION_MAJOR >= 3
    return sf::Text(font, s, size);
#else
    return sf::Text(s, font, size);
#endif
}

inline float text_width(const sf::Text& t)
{
#if SFML_VERSION_MAJOR >= 3
    return t.getLocalBounds().size.x;
#else
    return t.getLocalBounds().width;
#endif
}

// The only window events the game reacts to
struct Input {
    enum Kind { Closed, Click, Key, Other } kind = Other;
    sf::Keyboard::Key key{};
    int x = 0, y = 0;
};

inline bool poll(sf::RenderWindow& window, Input& out)
{
    out = Input{};
#if SFML_VERSION_MAJOR >= 3
    const std::optional<sf::Event> ev = window.pollEvent();
    if (!ev) return false;
    if (ev->is<sf::Event::Closed>()) {
        out.kind = Input::Closed;
    } else if (const auto* k = ev->getIf<sf::Event::KeyPressed>()) {
        out.kind = Input::Key;
        out.key  = k->code;
    } else if (const auto* m = ev->getIf<sf::Event::MouseButtonPressed>()) {
        if (m->button == sf::Mouse::Button::Left) {
            out.kind = Input::Click;
            out.x = m->position.x;
            out.y = m->position.y;
        }
    }
#else
    sf::Event ev;
    if (!window.pollEvent(ev)) return false;
    if (ev.type == sf::Event::Closed) {
        out.kind = Input::Closed;
    } else if (ev.type == sf::Event::KeyPressed) {
        out.kind = Input::Key;
        out.key  = ev.key.code;
    } else if (ev.type == sf::Event::MouseButtonPressed && ev.mouseButton.button == sf::Mouse::Left) {
        out.kind = Input::Click;
        out.x = ev.mouseButton.x;
        out.y = ev.mouseButton.y;
    }
#endif
    return true;
}

// Saves what has been drawn so far this frame (call it before display())
inline bool save_screenshot(const sf::RenderWindow& window, const std::string& path)
{
#if SFML_VERSION_MAJOR >= 3
    sf::Texture tex(window.getSize());
#else
    sf::Texture tex;
    if (!tex.create(window.getSize().x, window.getSize().y)) return false;
#endif
    tex.update(window);
    return tex.copyToImage().saveToFile(path);
}

}  // namespace gfx

// ── Stat seed: my roll number, 23i-0595 ───────────────────────────────────────
// Written without the leading zero on purpose: in C++ a literal like 0595 is
// read as octal, which silently changes every stat derived from it.
static const int ROLL_NUMBER = 595;

static std::filesystem::path find_assets_dir(const std::filesystem::path& start)
{
    namespace fs = std::filesystem;
    fs::path current = start;
    while (true) {
        fs::path candidate = current / "assets";
        if (fs::exists(candidate) && fs::is_directory(candidate))
            return candidate;
        if (current == current.root_path())
            break;
        current = current.parent_path();
    }
    return fs::path();
}

static std::string resolve_asset_dir(void)
{
    namespace fs = std::filesystem;
    fs::path result;
    
    DLOG("[Arbiter] resolve_asset_dir: cwd=%s\n", fs::current_path().c_str());
    
    result = find_assets_dir(fs::current_path());
    if (!result.empty()) {
        DLOG("[Arbiter] resolve_asset_dir: found via cwd -> %s\n", result.c_str());
        return result.string();
    }

    char exe_path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
        exe_path[len] = '\0';
        DLOG("[Arbiter] resolve_asset_dir: exe=%s\n", exe_path);
        fs::path exe_dir = fs::path(exe_path).parent_path();
        result = find_assets_dir(exe_dir);
        if (!result.empty()) {
            DLOG("[Arbiter] resolve_asset_dir: found via exe dir -> %s\n", result.c_str());
            return result.string();
        }
    }

    DLOG("[Arbiter] WARNING: asset dir not found, falling back to ./assets\n");
    return std::string("./assets");
}

static void run_sfml_render(const std::string& asset_dir);
static void* render_thread_func(void* arg);

// ── Globals ───────────────────────────────────────────────────────────────────
static int        shm_fd          = -1;
static GameState* gs              = nullptr;
static volatile sig_atomic_t g_keep_running  = 1;
static volatile sig_atomic_t g_monitor_run   = 1;
// NPC timeout deadline uses wall-clock time to avoid alarm collision with Ultimate.
static time_t g_npc_timeout_deadline = 0;
// Ultimate mode: set to 1 while ASP is SIGSTOPped
static volatile sig_atomic_t g_ultimate_mode = 0;
static volatile sig_atomic_t g_terminate_requested = 0;
static std::string g_asset_dir = "";
static std::string g_bin_dir = ".";       // folder holding the arbiter, hip and asp binaries
static std::string g_screenshot_path;     // --screenshot FILE
static float g_screenshot_delay = 5.f;    // --screenshot-delay SECONDS
// Set by the SIGALRM handler, logged by the scheduler: no locks inside a signal handler
static volatile sig_atomic_t g_ultimate_ended = 0;
// --autoplay: when the computer should make the current player's move
static long long g_autoplay_due_ms = 0;

// ── Forward declarations ──────────────────────────────────────────────────────
static void log_locked(const char* msg);
static void log_safe(const char* msg);

// ─────────────────────────────────────────────────────────────────────────────
// Signal handlers
// ─────────────────────────────────────────────────────────────────────────────

// §8 — SIGALRM serves dual purpose:
//   1. Ultimate window end → send SIGCONT to ASP
//   2. NPC turn timeout   → force skip
static void sigalrm_handler(int)
{
    if (g_ultimate_mode) {
        // End of 10-s Ultimate window
        g_ultimate_mode = 0;
        if (gs && gs->asp_pid > 0)
            kill(gs->asp_pid, SIGCONT);   // kill() is async-signal-safe
        // Waiting on state_mutex here could deadlock if the interrupted thread
        // already holds it, so just raise a flag and let the scheduler log it.
        g_ultimate_ended = 1;
    }
}

// §10 — HIP sends SIGTERM when player quits
static void sigterm_handler(int)
{
    g_keep_running = 0;
    g_monitor_run  = 0;
    g_terminate_requested = 1;
    if (gs) {
        gs->game_running = false;
        gs->game_over = true;
    }
}

// Reap dead children
static void sigchld_handler(int)
{
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
}

// ─────────────────────────────────────────────────────────────────────────────
// Logging helpers
// ─────────────────────────────────────────────────────────────────────────────
static void log_locked(const char* msg)
{
    ActionLog* L = &gs->log;
    int idx = (L->head + L->count) % MAX_LOG_ENTRIES;
    strncpy(L->entries[idx], msg, LOG_ENTRY_LEN - 1);
    L->entries[idx][LOG_ENTRY_LEN - 1] = '\0';
    if (L->count < MAX_LOG_ENTRIES)
        L->count++;
    else
        L->head = (L->head + 1) % MAX_LOG_ENTRIES;
}

static void log_safe(const char* msg)
{
    sem_wait(&gs->state_mutex);
    log_locked(msg);
    sem_post(&gs->state_mutex);
}

// ─────────────────────────────────────────────────────────────────────────────
// Shared memory
// ─────────────────────────────────────────────────────────────────────────────
static void init_shared_memory(void)
{
    shm_unlink(SHM_NAME);

    shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (shm_fd < 0) { perror("shm_open"); exit(1); }

    if (ftruncate(shm_fd, sizeof(GameState)) < 0) { perror("ftruncate"); exit(1); }

    gs = (GameState*)mmap(NULL, sizeof(GameState),
                          PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (gs == MAP_FAILED) { perror("mmap"); exit(1); }

    memset(gs, 0, sizeof(GameState));

    sem_init(&gs->state_mutex,    1, 1);
    sem_init(&gs->artifact_mutex, 1, 1);
    for (int i = 0; i < MAX_HIP_PROCS; i++)
        sem_init(&gs->hip_input_sem[i], 1, 0);

    gs->arbiter_pid   = getpid();
    for (int i = 0; i < MAX_HIP_PROCS; i++) {
        gs->hip_pids[i] = -1;
    }
    gs->hip_process_count = 1;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        gs->player_owner[i] = -1;
    }
    gs->game_running  = true;
    gs->active_entity = -1;
    gs->enemy_goal    = 10;
    gs->enemies_spawned = 0;
    gs->enemies_killed = 0;
    gs->drop_available = false;
    gs->dropped_weapon_id = WPN_NONE;
    gs->drop_expires = 0;

    gs->solar_core    = {-1, -1, true};
    gs->lunar_blade   = {-1, -1, true};
    gs->eclipse_relic = {-1, -1, false};
    gs->hip_ctrl.active_player_idx = -1;
    gs->hip_ctrl.input_consumed = true;
}

static void destroy_shared_memory(void)
{
    if (gs) {
        sem_destroy(&gs->state_mutex);
        sem_destroy(&gs->artifact_mutex);
        for (int i = 0; i < MAX_HIP_PROCS; i++)
            sem_destroy(&gs->hip_input_sem[i]);
        munmap(gs, sizeof(GameState));
        gs = nullptr;
    }
    if (shm_fd >= 0) { close(shm_fd); shm_fd = -1; }
    shm_unlink(SHM_NAME);
}

// ─────────────────────────────────────────────────────────────────────────────
// Entity initialisation
// ─────────────────────────────────────────────────────────────────────────────
static int prompt_party_size(void)
{
    int np = 0;
    char buf[32];

    printf("Choose party size (1-4): ");
    fflush(stdout);
    while (fgets(buf, sizeof(buf), stdin)) {
        np = atoi(buf);
        if (np >= 1 && np <= 4)
            break;
        printf("Invalid entry. Enter a number between 1 and 4: ");
        fflush(stdout);
    }
    if (np < 1 || np > 4)
        np = 2;
    return np;
}

static int prompt_hip_process_count(void)
{
    int count = 0;
    char buf[32];

    printf("Choose human process mode (1=single HIP, 2=two HIP processes): ");
    fflush(stdout);
    while (fgets(buf, sizeof(buf), stdin)) {
        count = atoi(buf);
        if (count == 1 || count == 2)
            break;
        printf("Invalid entry. Enter 1 or 2: ");
        fflush(stdout);
    }
    if (count != 1 && count != 2)
        count = 1;
    return count;
}

static void setup_player_ownership(int num_players, int hip_proc_count)
{
    if (hip_proc_count < 2 || num_players < 2) {
        for (int i = 0; i < num_players; i++)
            gs->player_owner[i] = 0;
        for (int i = num_players; i < MAX_PLAYERS; i++)
            gs->player_owner[i] = -1;
        gs->hip_process_count = 1;
        return;
    }

    int split = (num_players + 1) / 2;
    for (int i = 0; i < num_players; i++) {
        gs->player_owner[i] = (i < split) ? 0 : 1;
    }
    for (int i = num_players; i < MAX_PLAYERS; i++)
        gs->player_owner[i] = -1;
    gs->hip_process_count = 2;
}

// Creates (or re-creates) the enemy in `slot_idx`. Used for the first wave and
// for every respawn, so all enemies follow the same stat formula.
// PRECONDITION: caller holds state_mutex, or the child processes aren't running yet.
static void spawn_enemy(int slot_idx, int enemy_number)
{
    const int roll_last2    = ROLL_NUMBER % 100;
    const int roll_2nd_last = (ROLL_NUMBER / 10) % 10;

    Entity* e = &gs->entities[ENEMY_BASE_IDX + slot_idx];
    memset(e, 0, sizeof(*e));
    e->active    = true;
    e->is_player = false;
    e->index     = slot_idx;
    e->pid       = gs->asp_pid;   // stun (SIGUSR1) targets the ASP; 0 until the ASP starts
    snprintf(e->name, sizeof(e->name), "Enemy %d", enemy_number);

    e->hp          = roll_last2 + 50 + rand() % 151;
    e->max_hp      = e->hp;
    e->damage      = roll_2nd_last + 10;
    e->speed       = 10 + rand() % 21;
    e->max_stamina = 150.0f;
    e->stamina     = 0.0f;
    e->anim_phase  = (float)(rand() % 628) / 100.0f;
    // Lay enemies out right of the rift in up to three columns of up to three,
    // spaced so each unit's name and bars never cover its neighbour
    const int n    = gs->num_enemies;
    const int cols = (n <= 3) ? 1 : (n <= 6 ? 2 : 3);
    const int rows = (n + cols - 1) / cols;
    const float col_x[3][3] = { {790.f, 0.f, 0.f}, {700.f, 900.f, 0.f}, {640.f, 800.f, 960.f} };
    const int col = slot_idx / rows, row = slot_idx % rows;
    e->pos_x       = col_x[cols - 1][col];
    e->pos_y       = (rows == 1) ? 320.f : 140.f + row * (370.f / (rows - 1));
    e->stunned = false;
    e->stun_end = 0;
}

static void init_entities(int num_players)
{
    srand(time(NULL));
    DLOG("[DEBUG] Initializing game with %d players...\n", num_players);

    const int roll_last1 = ROLL_NUMBER % 10;

    gs->num_players = num_players;
    gs->enemy_goal = 10;
    gs->enemies_spawned = 0;

    gs->num_enemies = 2 + (rand() % 8);
    DLOG("[DEBUG] Spawning %d enemies (goal: %d kills)\n", gs->num_enemies, gs->enemy_goal);

    for (int i = 0; i < num_players; i++) {
        Entity* e   = &gs->entities[i];
        memset(e, 0, sizeof(*e));
        e->active    = true;
        e->is_player = true;
        e->index     = i;
        snprintf(e->name, sizeof(e->name), "Player %d", i + 1);

        e->hp          = ROLL_NUMBER + 100 + rand() % 901;
        e->max_hp      = e->hp;
        e->damage      = roll_last1 + 10;
        e->speed       = 100 / num_players;
        DLOG("[DEBUG] %s spawned: HP=%d, DMG=%d, Speed=%d\n", e->name, e->hp, e->damage, e->speed);
        e->max_stamina = 100.0f;
        e->stamina     = 0.0f;
        e->anim_phase  = (float)(rand() % 628) / 100.0f;
        e->pos_x       = 200.0f;   // party column, left of the rift
        e->pos_y       = (num_players == 1) ? 320.0f : 140.0f + i * (370.0f / (num_players - 1));
        e->stunned = false;
        e->stun_end = 0;

        // Initialise inventory to empty
        for (int s = 0; s < INVENTORY_SLOTS; s++) {
            e->inventory[s].weapon_id = WPN_NONE;
            e->inventory[s].is_start  = false;
        }
        e->long_storage_count = 0;
    }

    for (int i = 0; i < gs->num_enemies; i++) {
        spawn_enemy(i, ++gs->enemies_spawned);
        DLOG("[DEBUG] Enemy %d spawned\n", gs->enemies_spawned);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// §6 — Inventory space allocator
//
// Finds the first run of contiguous free slots large enough for `size`.
// Returns the starting slot index, or -1 if none found.
// PRECONDITION: caller holds state_mutex.
// ─────────────────────────────────────────────────────────────────────────────
static int find_free_run(Entity* e, int size)
{
    int run_start = -1;
    int run_len   = 0;

    for (int s = 0; s < INVENTORY_SLOTS; s++) {
        if (e->inventory[s].weapon_id == WPN_NONE) {
            if (run_start < 0) run_start = s;
            run_len++;
            if (run_len >= size) return run_start;
        } else {
            run_start = -1;
            run_len   = 0;
        }
    }
    return -1;
}

// Place weapon into inventory starting at `slot`.
// PRECONDITION: caller holds state_mutex; slots are free.
static void place_weapon(Entity* e, int weapon_id, int slot)
{
    int sz = WEAPON_TABLE[weapon_id].slot_size;
    for (int s = slot; s < slot + sz && s < INVENTORY_SLOTS; s++) {
        e->inventory[s].weapon_id = weapon_id;
        e->inventory[s].is_start  = (s == slot);
    }
}

// Remove weapon whose block starts at `slot`; return its weapon_id.
// PRECONDITION: caller holds state_mutex.
static int remove_weapon_at(Entity* e, int slot)
{
    int wid = e->inventory[slot].weapon_id;
    if (wid == WPN_NONE) return WPN_NONE;
    int sz = WEAPON_TABLE[wid].slot_size;
    for (int s = slot; s < slot + sz && s < INVENTORY_SLOTS; s++) {
        e->inventory[s].weapon_id = WPN_NONE;
        e->inventory[s].is_start  = false;
    }
    return wid;
}

// §6 — Add weapon to player inventory.
// If no contiguous run exists, evict just enough weapons to long-term storage.
// PRECONDITION: caller holds state_mutex.
static bool inventory_add(Entity* e, int weapon_id, char* log_buf, int log_sz)
{
    int sz = WEAPON_TABLE[weapon_id].slot_size;

    // 1. Try a direct fit
    int slot = find_free_run(e, sz);
    if (slot >= 0) {
        place_weapon(e, weapon_id, slot);
        snprintf(log_buf, log_sz, "%s: picked up %s at slot %d",
                 e->name, WEAPON_TABLE[weapon_id].name, slot);
        return true;
    }

    // 2. Need to evict — find weapon starts and evict from the end until we have room.
    //    "Only swap out as many weapons as are necessary." (§6)
    for (int s = INVENTORY_SLOTS - 1; s >= 0; s--) {
        if (!e->inventory[s].is_start) continue;
        if (e->long_storage_count >= MAX_LONG_STORAGE) {
            snprintf(log_buf, log_sz, "%s: long-term storage full! Cannot add %s",
                     e->name, WEAPON_TABLE[weapon_id].name);
            return false;
        }
        int evicted = remove_weapon_at(e, s);
        e->long_storage[e->long_storage_count++] = evicted;

        slot = find_free_run(e, sz);
        if (slot >= 0) {
            place_weapon(e, weapon_id, slot);
            snprintf(log_buf, log_sz,
                     "%s: evicted %s to storage; placed %s at slot %d",
                     e->name, WEAPON_TABLE[evicted].name,
                     WEAPON_TABLE[weapon_id].name, slot);
            return true;
        }
    }

    snprintf(log_buf, log_sz, "%s: no space for %s even after eviction",
             e->name, WEAPON_TABLE[weapon_id].name);
    return false;
}

// ─────────────────────────────────────────────────────────────────────────────
// §6 — Swap-in: bring weapon_id from long storage to primary inventory.
// PRECONDITION: caller holds state_mutex.
// ─────────────────────────────────────────────────────────────────────────────
static bool inventory_swap_in(Entity* e, int weapon_id, char* log_buf, int log_sz)
{
    // Remove from long storage
    int found = -1;
    for (int i = 0; i < e->long_storage_count; i++) {
        if (e->long_storage[i] == weapon_id) { found = i; break; }
    }
    if (found < 0) {
        snprintf(log_buf, log_sz, "%s: weapon %s not in long storage",
                 e->name, WEAPON_TABLE[weapon_id].name);
        return false;
    }
    // Remove from storage array
    for (int i = found; i < e->long_storage_count - 1; i++)
        e->long_storage[i] = e->long_storage[i + 1];
    e->long_storage_count--;

    // Now add to primary inventory (may trigger further evictions)
    return inventory_add(e, weapon_id, log_buf, log_sz);
}

static Artifact* artifact_for_weapon(int weapon_id)
{
    if (weapon_id == WPN_SOLAR_CORE) return &gs->solar_core;
    if (weapon_id == WPN_LUNAR_BLADE) return &gs->lunar_blade;
    if (weapon_id == WPN_ECLIPSE_RELIC) return &gs->eclipse_relic;
    return NULL;
}

static bool entity_has_weapon(Entity* e, int weapon_id)
{
    for (int s = 0; s < INVENTORY_SLOTS; s++) {
        if (e->inventory[s].is_start && e->inventory[s].weapon_id == weapon_id)
            return true;
    }
    return false;
}

static bool remove_artifact_from_entity(Entity* e, int weapon_id)
{
    for (int s = 0; s < INVENTORY_SLOTS; s++) {
        if (e->inventory[s].is_start && e->inventory[s].weapon_id == weapon_id) {
            remove_weapon_at(e, s);
            return true;
        }
    }
    return false;
}

static bool grant_artifact_to_waiter(Artifact* art, int weapon_id,
                                     char* log_buf, int log_sz)
{
    if (!art || art->waiter < 0 || art->holder >= 0)
        return false;

    Entity* waiter = &gs->entities[art->waiter];
    if (!waiter->active || waiter->hp <= 0) {
        art->waiter = -1;
        return false;
    }

    if (entity_has_weapon(waiter, weapon_id)) {
        art->holder = art->waiter;
        art->waiter = -1;
        snprintf(log_buf, log_sz,
                 "%s already has %s; granting ownership.",
                 waiter->name, WEAPON_TABLE[weapon_id].name);
        return true;
    }

    if (!inventory_add(waiter, weapon_id, log_buf, log_sz))
        return false;

    art->holder = art->waiter;
    art->waiter = -1;
    return true;
}

static bool acquire_artifact(Entity* actor, Artifact* art,
                             int weapon_id, char* log_buf, int log_sz)
{
    if (!art || weapon_id == WPN_NONE) {
        snprintf(log_buf, log_sz, "%s: invalid artifact request.", actor->name);
        return false;
    }
    if (!art->present) {
        snprintf(log_buf, log_sz, "%s: %s is not available.",
                 actor->name, WEAPON_TABLE[weapon_id].name);
        return false;
    }
    if (art->holder == actor->index) {
        snprintf(log_buf, log_sz, "%s already holds %s.",
                 actor->name, WEAPON_TABLE[weapon_id].name);
        return false;
    }
    if (art->holder < 0) {
        if (!inventory_add(actor, weapon_id, log_buf, log_sz))
            return false;
        art->holder = actor->index;
        art->waiter = -1;
        return true;
    }
    if (art->waiter == actor->index) {
        snprintf(log_buf, log_sz, "%s is already waiting for %s.",
                 actor->name, WEAPON_TABLE[weapon_id].name);
        return false;
    }
    if (art->waiter >= 0) {
        snprintf(log_buf, log_sz,
                 "%s: %s already has a waiting request.",
                 actor->name, WEAPON_TABLE[weapon_id].name);
        return false;
    }
    art->waiter = actor->index;
    snprintf(log_buf, log_sz,
             "%s is waiting for %s held by %s.",
             actor->name, WEAPON_TABLE[weapon_id].name,
             gs->entities[art->holder].name);
    return true;
}

static bool release_artifact(Entity* actor, Artifact* art,
                             int weapon_id, char* log_buf, int log_sz,
                             bool forced = false)
{
    if (!art || weapon_id == WPN_NONE) {
        snprintf(log_buf, log_sz, "%s: invalid artifact release.", actor->name);
        return false;
    }

    if (!forced && art->holder != actor->index) {
        snprintf(log_buf, log_sz, "%s does not hold %s.",
                 actor->name, WEAPON_TABLE[weapon_id].name);
        return false;
    }

    if (art->holder >= 0) {
        Entity* holder = &gs->entities[art->holder];
        remove_artifact_from_entity(holder, weapon_id);
        art->holder = -1;
    }

    if (grant_artifact_to_waiter(art, weapon_id, log_buf, log_sz)) {
        return true;
    }

    if (forced) {
        snprintf(log_buf, log_sz, "%s forced release of %s.",
                 actor->name, WEAPON_TABLE[weapon_id].name);
    } else {
        snprintf(log_buf, log_sz, "%s released %s.",
                 actor->name, WEAPON_TABLE[weapon_id].name);
    }
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// Fork HIP and ASP
// ─────────────────────────────────────────────────────────────────────────────
// The hip and asp binaries live next to the arbiter, so the game can be
// started from any directory.
static std::string executable_dir(void)
{
    char exe_path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len <= 0) return ".";
    exe_path[len] = '\0';
    return std::filesystem::path(exe_path).parent_path().string();
}

static void spawn_processes(void)
{
    const std::string hip_path = g_bin_dir + "/hip";
    const std::string asp_path = g_bin_dir + "/asp";

    for (int i = 0; i < gs->hip_process_count; i++) {
        char arg[16];
        snprintf(arg, sizeof(arg), "%d", i);
        pid_t hip = fork();
        if (hip == 0) {
            execl(hip_path.c_str(), "hip", arg, (char*)NULL);
            perror("execl hip");
            _exit(1);
        }
        gs->hip_pids[i] = hip;
    }

    pid_t asp = fork();
    if (asp == 0) {
        execl(asp_path.c_str(), "asp", (char*)NULL);
        perror("execl asp");
        _exit(1);
    }
    gs->asp_pid = asp;
}

// ─────────────────────────────────────────────────────────────────────────────
// Apply action — called inside scheduler while holding state_mutex
// ─────────────────────────────────────────────────────────────────────────────
static void apply_action_locked(PendingAction* act)
{
    Entity* actor = &gs->entities[act->entity_index];
    char    buf[256];  // Increased to prevent truncation warning

    auto check_death = [&](Entity* tgt) {
        if (tgt->hp <= 0 && tgt->active) {
            tgt->active = false;
            DLOG("[DEBUG] %s defeated (HP: %d)\n", tgt->name, tgt->hp);
            if (!tgt->is_player) {
                gs->enemies_killed++;
                DLOG("[DEBUG] Enemy kills: %d/%d\n", gs->enemies_killed, gs->enemy_goal);
                char kbuf[LOG_ENTRY_LEN];
                snprintf(kbuf, sizeof(kbuf), "%s defeated! Kills: %d/%d",
                         tgt->name, gs->enemies_killed, gs->enemy_goal);
                log_locked(kbuf);

                if (!gs->eclipse_relic.present && gs->enemies_killed >= 3) {
                    gs->eclipse_relic.present = true;
                    // Make Eclipse Relic appear as a weapon drop
                    if (!gs->drop_available) {
                        gs->drop_available = true;
                        gs->dropped_weapon_id = WPN_ECLIPSE_RELIC;
                        gs->drop_expires = time(NULL) + 15;
                        log_locked("The Eclipse Relic appears as a weapon drop!");
                    }
                }

                if (!gs->drop_available && (rand() % 100) < 35) {
                    int choices[] = { WPN_IRON_HALBERD, WPN_VENOM_DAGGER,
                                      WPN_THUNDERSTAFF, WPN_OBSIDIAN_AXE,
                                      WPN_FROSTBOW, WPN_SPLINTER };
                    int r = rand() % (sizeof(choices) / sizeof(choices[0]));
                    gs->drop_available = true;
                    gs->dropped_weapon_id = choices[r];
                    gs->drop_expires = time(NULL) + 15;
                    DLOG("[DEBUG] Weapon drop: %s drops %s\n", tgt->name, WEAPON_TABLE[choices[r]].name);
                    char drop_buf[LOG_ENTRY_LEN];
                    snprintf(drop_buf, sizeof(drop_buf), "%s drops %s! Press P to pickup.",
                             tgt->name, WEAPON_TABLE[choices[r]].name);
                    log_locked(drop_buf);
                }

                if (gs->enemies_spawned < gs->enemy_goal) {
                    int next_enemy = ++gs->enemies_spawned;
                    int slot_idx = tgt->index;
                    DLOG("[DEBUG] Respawning enemy slot %d as Enemy %d\n", slot_idx, next_enemy);
                    spawn_enemy(slot_idx, next_enemy);
                    char respawn_buf[LOG_ENTRY_LEN];
                    snprintf(respawn_buf, sizeof(respawn_buf), "%s enters the fray!", tgt->name);
                    log_locked(respawn_buf);
                }
            } else {
                char kbuf[LOG_ENTRY_LEN];
                snprintf(kbuf, sizeof(kbuf), "%s has fallen!", tgt->name);
                log_locked(kbuf);
            }
        }
    };

    // Actions that hit someone need a living target. The index comes from
    // another process, so check it before using it as an array index.
    const bool needs_target = act->action_code == ACTION_ATTACK || act->action_code == ACTION_EXHAUST ||
                              act->action_code == ACTION_USE_WEAPON || act->action_code == ACTION_STUN;
    if (needs_target) {
        const int t = act->target_index;
        if (t < 0 || t >= MAX_ENTITIES || !gs->entities[t].active || gs->entities[t].hp <= 0) {
            actor->stamina = 0;
            snprintf(buf, sizeof(buf), "%s: no valid target.", actor->name);
            log_locked(buf);
            act->pending = false;
            return;
        }
    }

    switch (act->action_code)
    {
    // ── Strike: reduce enemy HP ───────────────────────────────────────────
    case ACTION_ATTACK:
    {
        Entity* tgt = &gs->entities[act->target_index];
        tgt->hp    -= actor->damage;
        if (tgt->hp < 0) tgt->hp = 0;
        check_death(tgt);
        actor->stamina = 0;
        snprintf(buf, sizeof(buf), "%s strikes %s for %d dmg",
                 actor->name, tgt->name, actor->damage);
        break;
    }
    // ── Exhaust: drain enemy stamina ──────────────────────────────────────
    case ACTION_EXHAUST:
    {
        Entity* tgt   = &gs->entities[act->target_index];
        tgt->stamina -= (float)actor->damage;
        if (tgt->stamina < 0) tgt->stamina = 0;
        actor->stamina = 0;
        snprintf(buf, sizeof(buf), "%s exhausts %s for %d stamina",
                 actor->name, tgt->name, actor->damage);
        break;
    }
    // ── Use Weapon: attack with inventory weapon ───────────────────────────
    case ACTION_USE_WEAPON:
    {
        // Verify weapon is in inventory
        int wid   = act->weapon_id;
        bool held = false;
        for (int s = 0; s < INVENTORY_SLOTS; s++) {
            if (actor->inventory[s].is_start &&
                actor->inventory[s].weapon_id == wid) { held = true; break; }
        }
        if (!held || wid == WPN_NONE) {
            snprintf(buf, sizeof(buf), "%s: weapon not in inventory!", actor->name);
            actor->stamina = 0;
            break;
        }
        Entity* tgt = &gs->entities[act->target_index];
        int dmg     = WEAPON_TABLE[wid].damage;
        tgt->hp    -= dmg;
        if (tgt->hp < 0) tgt->hp = 0;
        check_death(tgt);
        actor->stamina = 0;
        snprintf(buf, sizeof(buf), "%s uses %s on %s for %d dmg",
                 actor->name, WEAPON_TABLE[wid].name, tgt->name, dmg);
        break;
    }
    // ── Swap In: retrieve weapon from long-term storage (§6) ──────────────
    case ACTION_SWAP_IN:
    {
        char swap_log[LOG_ENTRY_LEN];
        inventory_swap_in(actor, act->weapon_id, swap_log, sizeof(swap_log));
        actor->stamina = 0;   // costs a full turn; weapon usable next turn
        snprintf(buf, sizeof(buf), "SwapIn: %s", swap_log);
        break;
    }
    // ── Pickup dropped weapon (§6) ────────────────────────────────────────
    case ACTION_PICKUP:
    {
        int wid = act->weapon_id;
        if (!gs->drop_available || wid == WPN_NONE) {
            snprintf(buf, sizeof(buf), "%s: no weapon to pick up.", actor->name);
            actor->stamina = 0;
            break;
        }
        if (inventory_add(actor, wid, buf, sizeof(buf))) {
            gs->drop_available = false;
            gs->dropped_weapon_id = WPN_NONE;
            gs->drop_expires = 0;
            snprintf(buf, sizeof(buf), "%s picks up %s.", actor->name, WEAPON_TABLE[wid].name);
        } else {
            snprintf(buf, sizeof(buf), "%s failed to pick up %s.", actor->name, WEAPON_TABLE[wid].name);
        }
        actor->stamina = 0;
        break;
    }
    // ── Stun target via SIGUSR1 (§5) ──────────────────────────────────────
    case ACTION_STUN:
    {
        Entity* tgt = &gs->entities[act->target_index];
        if (tgt->stunned) {
            snprintf(buf, sizeof(buf), "%s is already stunned.", tgt->name);
            actor->stamina = 0;
            break;
        }
        tgt->stunned = true;
        tgt->stun_end = time(NULL) + 3;
        if (tgt->pid > 0)
            kill(tgt->pid, SIGUSR1);
        actor->stamina = 0;
        snprintf(buf, sizeof(buf), "%s stuns %s for 3s.", actor->name, tgt->name);
        break;
    }
    // ── Heal ──────────────────────────────────────────────────────────────
    case ACTION_HEAL:
        actor->hp += (int)(actor->max_hp * 0.10f);
        if (actor->hp > actor->max_hp) actor->hp = actor->max_hp;
        actor->stamina = 0;
        snprintf(buf, sizeof(buf), "%s heals -> %d HP", actor->name, actor->hp);
        break;

    // ── Skip ──────────────────────────────────────────────────────────────
    case ACTION_SKIP:
        actor->stamina = actor->max_stamina * 0.50f;
        snprintf(buf, sizeof(buf), "%s skips (stamina -> 50%%)", actor->name);
        break;

    // ── Acquire Artifact (§7) ──────────────────────────────────────────────
    case ACTION_ACQUIRE_ARTIFACT:
    {
        Artifact* art = artifact_for_weapon(act->weapon_id);
        sem_wait(&gs->artifact_mutex);
        acquire_artifact(actor, art, act->weapon_id, buf, sizeof(buf));  // logs success or why it failed
        sem_post(&gs->artifact_mutex);
        actor->stamina = 0;   // costs a turn either way
        break;
    }

    // ── Release Artifact (§7) ──────────────────────────────────────────────
    case ACTION_RELEASE_ARTIFACT:
    {
        Artifact* art = artifact_for_weapon(act->weapon_id);
        sem_wait(&gs->artifact_mutex);
        release_artifact(actor, art, act->weapon_id, buf, sizeof(buf));  // logs success or why it failed
        sem_post(&gs->artifact_mutex);
        actor->stamina = 0;   // costs a turn either way
        break;
    }

    // ── Ultimate Ability (§8) ─────────────────────────────────────────────
    case ACTION_ULTIMATE:
    {
        bool has_solar = false, has_lunar = false;
        for (int s = 0; s < INVENTORY_SLOTS; s++) {
            if (!actor->inventory[s].is_start) continue;
            if (actor->inventory[s].weapon_id == WPN_SOLAR_CORE) has_solar = true;
            if (actor->inventory[s].weapon_id == WPN_LUNAR_BLADE) has_lunar = true;
        }
        if (!has_solar || !has_lunar) {
            snprintf(buf, sizeof(buf),
                     "%s tried Ultimate - needs Solar Core + Lunar Blade!", actor->name);
            actor->stamina = 0;
            break;
        }
        actor->stamina  = 0;
        g_ultimate_mode = 1;
        // §8: SIGSTOP suspends ASP entirely — no flag in ASP
        if (gs->asp_pid > 0)
            kill(gs->asp_pid, SIGSTOP);
        // SIGALRM fires after 10 s; handler sends SIGCONT (§8)
        alarm(10);
        snprintf(buf, sizeof(buf),
                 "%s ULTIMATE! ASP suspended 10s (SIGSTOP). SIGCONT via SIGALRM.", actor->name);
        break;
    }
    // ── Quit ─────────────────────────────────────────────────────────────
    case ACTION_QUIT:
        gs->game_running = false;
        gs->game_over    = true;
        g_keep_running   = 0;
        snprintf(buf, sizeof(buf), "Game quit by player.");
        break;

    default:
        actor->stamina = 0;
        snprintf(buf, sizeof(buf), "%s: unknown action %d", actor->name, act->action_code);
        break;
    }

    log_locked(buf);
    act->pending = false;
}

static int first_alive_enemy(void)
{
    for (int i = 0; i < gs->num_enemies; i++) {
        Entity* e = &gs->entities[ENEMY_BASE_IDX + i];
        if (e->active && e->hp > 0)
            return ENEMY_BASE_IDX + i;
    }
    return -1;
}

static int first_inventory_weapon(Entity* e)
{
    for (int s = 0; s < INVENTORY_SLOTS; s++) {
        if (e->inventory[s].is_start && e->inventory[s].weapon_id != WPN_NONE)
            return e->inventory[s].weapon_id;
    }
    return WPN_NONE;
}

static int first_long_storage_weapon(Entity* e)
{
    if (e->long_storage_count > 0)
        return e->long_storage[0];
    return WPN_NONE;
}

static int first_held_artifact(Entity* e)
{
    bool has_solar = false;
    bool has_lunar = false;
    for (int s = 0; s < INVENTORY_SLOTS; s++) {
        if (!e->inventory[s].is_start) continue;
        if (e->inventory[s].weapon_id == WPN_SOLAR_CORE) has_solar = true;
        if (e->inventory[s].weapon_id == WPN_LUNAR_BLADE) has_lunar = true;
    }
    if (has_solar) return WPN_SOLAR_CORE;
    if (has_lunar) return WPN_LUNAR_BLADE;
    return WPN_NONE;
}

static int first_free_artifact(void)
{
    if (gs->solar_core.holder < 0 && gs->solar_core.present)
        return WPN_SOLAR_CORE;
    if (gs->lunar_blade.holder < 0 && gs->lunar_blade.present)
        return WPN_LUNAR_BLADE;
    return WPN_NONE;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ─────────────────────────────────────────────────────────────────────────────
// --autoplay: the computer plays the human party too. It goes through exactly
// the same path as a key press (a request that the HIP turns into an action),
// so the whole IPC chain still runs.
// PRECONDITION: caller holds state_mutex.
// ─────────────────────────────────────────────────────────────────────────────
static void autoplay_request_locked(int pidx)
{
    Entity* p = &gs->entities[pidx];
    const int target = first_alive_enemy();
    int action = ACTION_SKIP;
    int weapon = WPN_NONE;

    if (p->hp * 10 < p->max_hp * 3) {                 // below 30% HP: heal
        action = ACTION_HEAL;
    } else if (gs->drop_available) {                   // grab loot before an enemy does
        action = ACTION_PICKUP;
        weapon = gs->dropped_weapon_id;
    } else if (target >= 0 && first_inventory_weapon(p) != WPN_NONE) {
        action = ACTION_USE_WEAPON;
        weapon = first_inventory_weapon(p);
    } else if (target >= 0) {
        action = ACTION_ATTACK;
    }

    gs->hip_ctrl.request_pending   = true;
    gs->hip_ctrl.request_action    = action;
    gs->hip_ctrl.request_target    = target;
    gs->hip_ctrl.request_weapon_id = weapon;
    gs->hip_ctrl.input_consumed    = false;
    int owner = gs->player_owner[pidx];
    if (owner < 0 || owner >= MAX_HIP_PROCS)
        owner = 0;
    sem_post(&gs->hip_input_sem[owner]);
}

// ─────────────────────────────────────────────────────────────────────────────
// Scheduler pthread (§3)
// ─────────────────────────────────────────────────────────────────────────────
static void* scheduler_thread(void* arg)
{
    (void)arg;
    struct timespec tick = {0, 100000000L};   // 100 ms

    while (g_keep_running)
    {
        nanosleep(&tick, NULL);

        sem_wait(&gs->state_mutex);

        if (!gs->game_running || gs->game_over) {
            sem_post(&gs->state_mutex);
            break;
        }

        if (g_ultimate_ended) {   // raised by the SIGALRM handler (§8)
            g_ultimate_ended = 0;
            log_locked("Ultimate over: SIGALRM fired and the ASP got SIGCONT");
        }

        int total = gs->num_players + gs->num_enemies;

        // 1. Accumulate stamina (§3)
        int   first_ready = -1;

        for (int i = 0; i < total; i++) {
            Entity* e = &gs->entities[i];
            if (!e->active || e->hp <= 0) continue;
            if (e->stunned && time(NULL) >= e->stun_end) {
                e->stunned = false;
                e->stun_end = 0;
            }
            if (e->stunned) continue;

            e->stamina += (float)e->speed * 0.1f;
            if (e->stamina > e->max_stamina) e->stamina = e->max_stamina;

            if (e->stamina >= e->max_stamina) {
                if (first_ready < 0 || i < first_ready) {
                    first_ready = i;
                }
            }
            e->anim_phase += 0.12f;
            if (e->anim_phase > 6.28f) e->anim_phase -= 6.28f;
        }

        // 2. Assign turn (serial execution, §3)
        if (first_ready >= 0 && gs->active_entity < 0) {
            gs->active_entity = first_ready;
            Entity* actor = &gs->entities[first_ready];

            if (actor->is_player) {
                int owner = gs->player_owner[first_ready];
                if (owner < 0 || owner >= MAX_HIP_PROCS)
                    owner = 0;

                DLOG("[SCHED] Player %s assigned turn -> HIP %d (speed=%d, stamina=%.1f/%.1f)\n",
                        actor->name, owner, actor->speed, actor->stamina, actor->max_stamina);
                gs->hip_ctrl.active_player_idx = first_ready;
                gs->hip_ctrl.input_consumed     = false;
                gs->hip_ctrl.request_pending    = false;
                gs->hip_ctrl.request_action     = ACTION_NONE;
                gs->hip_ctrl.request_weapon_id  = WPN_NONE;
                gs->hip_ctrl.request_target     = -1;
                DLOG("[SCHED] Signaling HIP %d for player %s (idx=%d)\n",
                        owner, actor->name, first_ready + 1);
                sem_post(&gs->hip_input_sem[owner]);
                if (gs->autoplay)
                    g_autoplay_due_ms = now_ms() + 700;   // pause so the move is visible
            } else {
                DLOG("[SCHED] Enemy %s assigned turn (speed=%d, stamina=%.1f/%.1f)\n",
                        actor->name, actor->speed, actor->stamina, actor->max_stamina);
                gs->hip_ctrl.active_player_idx = -1;
                gs->hip_ctrl.request_pending = false;
            }

            char tbuf[LOG_ENTRY_LEN];
            snprintf(tbuf, sizeof(tbuf), "[Sched] %s's turn",
                     actor->name);
            log_locked(tbuf);

            // §8 NPC timeout: use deadline timer instead of alarm to avoid overlapping
            if (!actor->is_player) {
                g_npc_timeout_deadline = time(NULL) + 3;
            }
        }

        // 3. Process submitted action or handle timeout
        if (gs->active_entity >= 0) {
            Entity* actor = &gs->entities[gs->active_entity];
            PendingAction* act = nullptr;

            if (gs->autoplay && actor->is_player && g_autoplay_due_ms > 0 && now_ms() >= g_autoplay_due_ms &&
                !gs->hip_ctrl.request_pending && !gs->hip_action.pending) {
                g_autoplay_due_ms = 0;
                autoplay_request_locked(gs->active_entity);
            }

            if (actor->is_player &&
                gs->hip_action.pending &&
                gs->hip_action.entity_index == gs->active_entity)
            {
                act = &gs->hip_action;
            }
            else if (!actor->is_player &&
                     gs->asp_action.pending &&
                     gs->asp_action.entity_index == gs->active_entity)
            {
                act = &gs->asp_action;
                g_npc_timeout_deadline = 0;
            }

            // §8: NPC timeout — force skip via wall-clock deadline
            if (!act && !actor->is_player && g_npc_timeout_deadline > 0 &&
                time(NULL) >= g_npc_timeout_deadline)
            {
                g_npc_timeout_deadline = 0;
                char fbuf[LOG_ENTRY_LEN];
                snprintf(fbuf, sizeof(fbuf), "[Arbiter] NPC %s timed out - forced Skip",
                         actor->name);
                log_locked(fbuf);
                actor->stamina = actor->max_stamina * 0.5f;
                gs->active_entity = -1;
            }
            else if (act) {
                DLOG("[SCHED] %s executing action %d for entity idx %d\n",
                        actor->name, act->action_code, act->entity_index);
                apply_action_locked(act);
                if (act == &gs->hip_action) {
                    gs->hip_ctrl.active_player_idx = -1;
                    gs->hip_ctrl.request_pending = false;
                    gs->hip_ctrl.input_consumed = true;
                }
                gs->active_entity = -1;
            }
        }

        // 4. Check defeat and kill count
        bool all_players_dead = true;
        for (int i = 0; i < gs->num_players; i++) {
            if (gs->entities[i].active && gs->entities[i].hp > 0) {
                all_players_dead = false;
                break;
            }
        }

        int active_enemy_count = 0;
        for (int i = 0; i < gs->num_enemies; i++) {
            Entity* e = &gs->entities[ENEMY_BASE_IDX + i];
            if (e->active && e->hp > 0)
                active_enemy_count++;
        }

        if (gs->drop_available && time(NULL) >= gs->drop_expires) {
            int enemy_idx = -1;
            for (int i = 0; i < gs->num_enemies; i++) {
                Entity* e = &gs->entities[ENEMY_BASE_IDX + i];
                if (e->active && e->hp > 0) {
                    enemy_idx = ENEMY_BASE_IDX + i;
                    break;
                }
            }
            if (enemy_idx >= 0) {
                char drop_msg[LOG_ENTRY_LEN];
                if (inventory_add(&gs->entities[enemy_idx], gs->dropped_weapon_id, drop_msg, sizeof(drop_msg))) {
                    snprintf(drop_msg, sizeof(drop_msg), "%s picked up dropped %s.",
                             gs->entities[enemy_idx].name,
                             WEAPON_TABLE[gs->dropped_weapon_id].name);
                } else {
                    snprintf(drop_msg, sizeof(drop_msg), "%s could not hold dropped %s.",
                             gs->entities[enemy_idx].name,
                             WEAPON_TABLE[gs->dropped_weapon_id].name);
                }
                log_locked(drop_msg);
            }
            gs->drop_available = false;
            gs->dropped_weapon_id = WPN_NONE;
            gs->drop_expires = 0;
        }

        bool enemies_remaining = gs->enemies_spawned < gs->enemy_goal;

        if (all_players_dead || gs->enemies_killed >= gs->enemy_goal) {
            DLOG("[DEBUG] Game Over! Players dead: %d, Enemies killed: %d/%d\n", 
                    (int)all_players_dead, gs->enemies_killed, gs->enemy_goal);
            gs->game_over    = true;
            gs->game_running = false;
            gs->player_won   = (gs->enemies_killed >= gs->enemy_goal);
            // g_keep_running stays set: the window remains open on the result screen
        }
        else if (active_enemy_count == 0 && !enemies_remaining) {
            DLOG("[DEBUG] Game Over! All enemies defeated, no respawns remaining\n");
            gs->game_over    = true;
            gs->game_running = false;
            gs->player_won   = true;
        }

        sem_post(&gs->state_mutex);
    }
    return nullptr;
}

// ─────────────────────────────────────────────────────────────────────────────
// Deadlock monitor pthread (§7)
// ─────────────────────────────────────────────────────────────────────────────
static void* deadlock_monitor(void* arg)
{
    (void)arg;
    while (g_monitor_run)
    {
        sleep(2);
        if (!g_monitor_run) break;

        sem_wait(&gs->state_mutex);
        sem_wait(&gs->artifact_mutex);

        int sc_h = gs->solar_core.holder;
        int lb_h = gs->lunar_blade.holder;
        int sc_w = gs->solar_core.waiter;
        int lb_w = gs->lunar_blade.waiter;

        if (sc_h >= 0 && lb_h >= 0 && sc_h != lb_h &&
            sc_w == lb_h && lb_w == sc_h)
        {
            // Circular wait — force the Solar Core holder to release (§7)
            char dbuf[LOG_ENTRY_LEN];
            release_artifact(&gs->entities[sc_h], &gs->solar_core,
                             WPN_SOLAR_CORE, dbuf, sizeof(dbuf), true);
            log_locked(dbuf);
        }

        sem_post(&gs->artifact_mutex);
        sem_post(&gs->state_mutex);
    }
    return nullptr;
}

// ─────────────────────────────────────────────────────────────────────────────
// SFML render — dedicated thread (§9)
// ─────────────────────────────────────────────────────────────────────────────
static void* render_thread_func(void* arg)
{
    (void)arg;  // unused
    DLOG("[Arbiter] Render thread started\n");
    run_sfml_render(g_asset_dir);
    DLOG("[Arbiter] Render thread exiting\n");
    return nullptr;
}

static void run_sfml_render(const std::string& asset_dir)
{
    const int WIN_W = 1100;
    const int WIN_H = 800;

    // SFML reports every missing optional file (and some driver quirks) on
    // sf::err(). The game already falls back gracefully, so keep that quiet
    // unless CHRONO_DEBUG is set.
    if (!chrono_debug_enabled())
        sf::err().rdbuf(nullptr);

    sf::RenderWindow window(gfx::video_mode(WIN_W, WIN_H), "Chrono Rift");
    window.setFramerateLimit(30);
    DLOG("[SFML] Window created (%dx%d)\n", WIN_W, WIN_H);

    // ── Fonts: assets/fonts first, then common system fonts ──────────────────
    sf::Font titleFont, bodyFont;
    bool has_title_font = gfx::load_font(titleFont, asset_dir + "/fonts/title.ttf");
    bool has_body_font  = gfx::load_font(bodyFont,  asset_dir + "/fonts/body.ttf");
    const char* const system_bold[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    };
    const char* const system_regular[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    };
    for (const char* path : system_bold)
        if (!has_title_font) has_title_font = gfx::load_font(titleFont, path);
    for (const char* path : system_regular)
        if (!has_body_font) has_body_font = gfx::load_font(bodyFont, path);

    // If only one font loaded, it plays both roles
    const sf::Font* title_font = has_title_font ? &titleFont : (has_body_font ? &bodyFont : nullptr);
    const sf::Font* body_font  = has_body_font ? &bodyFont : title_font;
    const bool has_text = (body_font != nullptr);
    if (!has_text)
        fprintf(stderr, "[Arbiter] No usable font found, so no text will be drawn (install fonts-dejavu-core)\n");

    // ── Optional art in assets/images (see assets/README.md) ─────────────────
    auto load_tex = [&](sf::Texture& tex, const std::string& path) {
        const bool ok = tex.loadFromFile(path);
        DLOG("[Arbiter] %s texture: %s\n", ok ? "Loaded" : "No", path.c_str());
        return ok;
    };

    sf::Texture bgTexture;
    const bool bgLoaded = load_tex(bgTexture, asset_dir + "/images/background.jpg") ||
                          load_tex(bgTexture, asset_dir + "/images/background.png");

    sf::Texture playerTextures[MAX_PLAYERS];
    bool playerTexturesLoaded[MAX_PLAYERS] = {};
    for (int i = 0; i < MAX_PLAYERS; i++)
        playerTexturesLoaded[i] = load_tex(playerTextures[i], asset_dir + "/images/player" + std::to_string(i + 1) + ".png");

    sf::Texture enemyTextures[MAX_ENEMIES];
    bool enemyTexturesLoaded[MAX_ENEMIES] = {};
    for (int i = 0; i < MAX_ENEMIES; i++)
        enemyTexturesLoaded[i] = load_tex(enemyTextures[i], asset_dir + "/images/enemy" + std::to_string(i + 1) + ".png");

    static const char* const WEAPON_FILES[NUM_WEAPONS] = {
        nullptr, "solar_core", "lunar_blade", "iron_halberd", "venom_dagger",
        "thunderstaff", "obsidian_axe", "frostbow", "splinter", "eclipse_relic",
    };
    sf::Texture weaponTextures[NUM_WEAPONS];
    bool weaponTexturesLoaded[NUM_WEAPONS] = {};
    for (int w = 1; w < NUM_WEAPONS; w++)
        weaponTexturesLoaded[w] = load_tex(weaponTextures[w], asset_dir + "/images/weapons/" + WEAPON_FILES[w] + ".png");

    // ── Drawing helpers ───────────────────────────────────────────────────────
    auto draw_bar = [&](float x, float y, float val, float maxv, sf::Color col, float w, float h) {
        sf::RectangleShape bg({w, h});
        bg.setPosition({x, y});
        bg.setFillColor({40, 40, 40, 220});
        window.draw(bg);

        float ratio = (maxv > 0.f) ? (val / maxv) : 0.f;
        ratio = std::min(1.f, std::max(0.f, ratio));
        sf::RectangleShape bar({w * ratio, h});
        bar.setPosition({x, y});
        bar.setFillColor(col);
        window.draw(bar);
    };

    // Only call these when has_text is true
    auto txt = [&](const std::string& s, float x, float y, unsigned sz, sf::Color c) {
        sf::Text t = gfx::make_text(*body_font, s, sz);
        t.setPosition({x, y});
        t.setFillColor(c);
        t.setOutlineColor(sf::Color(0, 0, 0, 180));
        t.setOutlineThickness(1.f);
        return t;
    };
    auto txt_title = [&](const std::string& s, float x, float y, unsigned sz, sf::Color c) {
        sf::Text t = gfx::make_text(*title_font, s, sz);
        t.setPosition({x, y});
        t.setFillColor(c);
        t.setOutlineColor(sf::Color(0, 0, 0, 200));
        t.setOutlineThickness(2.f);
        return t;
    };
    auto centered = [&](sf::Text t, float cx) {
        t.setPosition({cx - gfx::text_width(t) / 2.f, t.getPosition().y});
        return t;
    };

    // Built-in backdrop when there's no background image: a twinkling
    // starfield split down the middle by the glowing rift
    auto draw_backdrop = [&](float t) {
        sf::RectangleShape base({(float)WIN_W, (float)WIN_H});
        base.setFillColor({10, 14, 30});
        window.draw(base);

        unsigned seed = 12345u;   // same "random" stars every frame
        for (int i = 0; i < 90; i++) {
            seed = seed * 1103515245u + 12345u;
            const float sx = (float)((seed >> 8) % WIN_W);
            seed = seed * 1103515245u + 12345u;
            const float sy = (float)((seed >> 8) % WIN_H);
            const float r = 0.8f + (float)(i % 3) * 0.5f;
            const float twinkle = 0.55f + 0.45f * sinf(t * 1.7f + (float)i);
            sf::CircleShape star(r);
            star.setPosition({sx, sy});
            star.setFillColor(sf::Color(200, 215, 255, (std::uint8_t)(120.f * twinkle)));
            window.draw(star);
        }

        const float cx = WIN_W * 0.5f;
        for (int k = 5; k >= 1; k--) {
            const float w = 6.f * (float)k + 4.f * sinf(t * 2.f + (float)k);
            sf::RectangleShape band({w, 500.f});
            band.setPosition({cx - w / 2.f, 50.f});
            band.setFillColor(sf::Color(150, 90, 255, (std::uint8_t)(18 * (6 - k))));
            window.draw(band);
        }
        sf::RectangleShape core({2.f, 500.f});
        core.setPosition({cx - 1.f, 50.f});
        core.setFillColor(sf::Color(225, 205, 255, 210));
        window.draw(core);
    };

    auto draw_background = [&](float t) {
        if (bgLoaded) {
            const sf::Vector2u bs = bgTexture.getSize();
            if (bs.x > 0 && bs.y > 0) {
                sf::Sprite bgSprite(bgTexture);
                const float scale = std::max((float)WIN_W / bs.x, (float)WIN_H / bs.y);
                bgSprite.setScale({scale, scale});
                bgSprite.setPosition({(WIN_W - bs.x * scale) * 0.5f, (WIN_H - bs.y * scale) * 0.5f});
                window.draw(bgSprite);
                return;
            }
        }
        draw_backdrop(t);
    };

    // One unit on the battlefield: sprite (or emblem), HP/stamina bars, labels.
    // PRECONDITION: caller holds state_mutex.
    auto draw_entity = [&](Entity* e, float t) {
        if (!e->active || e->hp <= 0)
            return;
        const float bob = sinf(e->anim_phase) * 6.f;
        const float px  = e->pos_x;
        const float py  = e->pos_y + bob;
        const bool active = (gs->active_entity == (e->is_player ? e->index : ENEMY_BASE_IDX + e->index));
        const sf::Color baseColor = e->is_player ? sf::Color(110, 190, 255, 230) : sf::Color(255, 120, 110, 230);

        sf::CircleShape aura(38.f);
        aura.setOrigin({38.f, 38.f});
        aura.setPosition({px, py});
        aura.setFillColor(sf::Color::Transparent);
        aura.setOutlineThickness(active ? 4.f : 2.f);
        aura.setOutlineColor(active ? sf::Color::Yellow : sf::Color(100, 140, 190, 180));
        window.draw(aura);

        sf::CircleShape portrait(32.f);
        portrait.setOrigin({32.f, 32.f});
        portrait.setPosition({px, py});
        portrait.setFillColor(sf::Color(30, 30, 40, 220));
        window.draw(portrait);

        const sf::Texture* tex = nullptr;
        if (e->is_player && e->index >= 0 && e->index < MAX_PLAYERS && playerTexturesLoaded[e->index])
            tex = &playerTextures[e->index];
        else if (!e->is_player && e->index >= 0 && e->index < MAX_ENEMIES && enemyTexturesLoaded[e->index])
            tex = &enemyTextures[e->index];

        if (tex) {
            sf::Sprite sprite(*tex);
            const sf::Vector2u ts = tex->getSize();
            if (ts.x > 0 && ts.y > 0) {
                const float scale = 60.f / std::max(ts.x, ts.y);
                sprite.setScale({scale, scale});
                sprite.setOrigin({ts.x / 2.f, ts.y / 2.f});
            }
            sprite.setPosition({px, py});
            window.draw(sprite);
        } else {
            // No sprite: a polygon emblem. Players are hexagons and each enemy
            // slot gets its own shape, so units stay easy to tell apart.
            const std::size_t sides = e->is_player ? 6 : (std::size_t)(3 + e->index % 5);
            const float radius = 25.f + (active ? 2.5f * sinf(t * 6.f) : 0.f);
            sf::CircleShape emblem(radius, sides);
            emblem.setOrigin({radius, radius});
            emblem.setPosition({px, py});
            emblem.setFillColor(baseColor);
            emblem.setOutlineThickness(3.f);
            emblem.setOutlineColor(e->is_player ? sf::Color(210, 240, 255) : sf::Color(255, 215, 205));
            window.draw(emblem);
            if (has_text) {
                const char* number = strchr(e->name, ' ');
                const std::string tag = std::string(e->is_player ? "P" : "E") + (number ? number + 1 : "");
                window.draw(centered(txt_title(tag, 0.f, py - 11.f, 16, sf::Color::White), px));
            }
        }

        // Name and bars above the unit: a whole unit fits in 123 px of height,
        // the tightest spacing the layout uses (four players in one column)
        const float barX = px - 52.f;
        const float barY = py - 62.f;
        draw_bar(barX, barY, (float)e->hp, (float)e->max_hp,
                 e->is_player ? sf::Color(80, 200, 80) : sf::Color(200, 80, 80), 104.f, 11.f);
        draw_bar(barX, barY + 14.f, e->stamina, e->max_stamina, sf::Color(220, 200, 40), 104.f, 11.f);
        if (has_text) {
            window.draw(txt(std::string(e->name) + (active ? " [TURN]" : ""), barX, barY - 17.f, 13, sf::Color::White));
            window.draw(txt("HP " + std::to_string(e->hp) + "/" + std::to_string(e->max_hp), barX + 2.f, barY - 1.f, 10, sf::Color::White));
            window.draw(txt("STM " + std::to_string((int)e->stamina) + "/" + std::to_string((int)e->max_stamina),
                            barX + 2.f, barY + 13.f, 10, sf::Color::White));
            if (e->stunned)
                window.draw(txt("STUNNED", barX, barY - 32.f, 12, sf::Color::Red));
        }
    };

    // A key press on the game screen. Arrow keys move the active player's
    // sprite; action keys become a request that the HIP turns into an action.
    auto handle_game_key = [&](sf::Keyboard::Key key) {
        sem_wait(&gs->state_mutex);
        const bool player_turn = !gs->game_over && gs->active_entity >= 0 &&
                                 gs->entities[gs->active_entity].active &&
                                 gs->entities[gs->active_entity].is_player;
        if (!player_turn) {
            sem_post(&gs->state_mutex);
            return;
        }

        Entity* player = &gs->entities[gs->active_entity];
        const float move_speed = 5.0f;
        switch (key) {
            case sf::Keyboard::Key::Up:    player->pos_y = std::max(0.f, player->pos_y - move_speed); break;
            case sf::Keyboard::Key::Down:  player->pos_y = std::min((float)(WIN_H - 64), player->pos_y + move_speed); break;
            case sf::Keyboard::Key::Left:  player->pos_x = std::max(0.f, player->pos_x - move_speed); break;
            case sf::Keyboard::Key::Right: player->pos_x = std::min((float)(WIN_W - 64), player->pos_x + move_speed); break;
            default: break;
        }

        int action = ACTION_NONE;
        switch (key) {
            case sf::Keyboard::Key::A: action = ACTION_ATTACK; break;
            case sf::Keyboard::Key::Z: action = ACTION_EXHAUST; break;
            case sf::Keyboard::Key::W: action = ACTION_USE_WEAPON; break;
            case sf::Keyboard::Key::X: action = ACTION_SWAP_IN; break;
            case sf::Keyboard::Key::H: action = ACTION_HEAL; break;
            case sf::Keyboard::Key::K: action = ACTION_SKIP; break;
            case sf::Keyboard::Key::U: action = ACTION_ULTIMATE; break;
            case sf::Keyboard::Key::C: action = ACTION_ACQUIRE_ARTIFACT; break;
            case sf::Keyboard::Key::V: action = ACTION_RELEASE_ARTIFACT; break;
            case sf::Keyboard::Key::P: action = ACTION_PICKUP; break;
            case sf::Keyboard::Key::T: action = ACTION_STUN; break;
            default: break;
        }

        if (action != ACTION_NONE && !gs->hip_action.pending && !gs->hip_ctrl.request_pending) {
            const int target = first_alive_enemy();
            int weapon_id = WPN_NONE;
            switch (action) {
                case ACTION_USE_WEAPON:       weapon_id = first_inventory_weapon(player); break;
                case ACTION_SWAP_IN:          weapon_id = first_long_storage_weapon(player); break;
                case ACTION_ACQUIRE_ARTIFACT: weapon_id = first_free_artifact(); break;
                case ACTION_RELEASE_ARTIFACT: weapon_id = first_held_artifact(player); break;
                case ACTION_PICKUP:           weapon_id = gs->dropped_weapon_id; break;
                default: break;
            }

            const bool needs_target = action == ACTION_ATTACK || action == ACTION_EXHAUST ||
                                      action == ACTION_USE_WEAPON || action == ACTION_STUN;
            const bool needs_weapon = action == ACTION_USE_WEAPON || action == ACTION_SWAP_IN ||
                                      action == ACTION_ACQUIRE_ARTIFACT || action == ACTION_RELEASE_ARTIFACT;

            if (needs_target && target < 0) {
                log_locked("No enemy to target.");
            } else if (needs_weapon && weapon_id == WPN_NONE) {
                log_locked(action == ACTION_USE_WEAPON ? "No weapon in your inventory (P picks up drops)."
                           : action == ACTION_SWAP_IN  ? "Long-term storage is empty."
                                                       : "No artifact available for that.");
            } else {
                gs->hip_ctrl.request_pending   = true;
                gs->hip_ctrl.request_action    = action;
                gs->hip_ctrl.request_target    = target;
                gs->hip_ctrl.request_weapon_id = weapon_id;
                gs->hip_ctrl.input_consumed    = false;
                int owner = gs->player_owner[gs->active_entity];
                if (owner < 0 || owner >= MAX_HIP_PROCS)
                    owner = 0;
                sem_post(&gs->hip_input_sem[owner]);
            }
        }
        sem_post(&gs->state_mutex);
    };

    // ── Welcome screen widgets ────────────────────────────────────────────────
    bool show_welcome = g_screenshot_path.empty();   // --screenshot goes straight into the game
    sf::RectangleShape welcomePanel({880.f, 270.f});
    welcomePanel.setPosition({110.f, 150.f});
    welcomePanel.setFillColor({16, 32, 54, 215});
    welcomePanel.setOutlineThickness(2.f);
    welcomePanel.setOutlineColor({90, 190, 255, 180});

    sf::RectangleShape startButton({260.f, 60.f});
    startButton.setPosition({420.f, 450.f});
    startButton.setFillColor(sf::Color(62, 222, 138));
    startButton.setOutlineThickness(3.f);
    startButton.setOutlineColor(sf::Color(220, 255, 240));

    sf::Clock anim_clock;           // drives the backdrop and pulsing emblems
    sf::Clock game_clock;           // time spent on the game screen (for --screenshot)
    bool screenshot_done = false;
    std::string pending_shot;       // saved after drawing, just before display()

    while (window.isOpen())
    {
        gfx::Input in;
        while (gfx::poll(window, in)) {
            if (in.kind == gfx::Input::Closed) {
                g_keep_running = 0;
                g_monitor_run  = 0;
            } else if (in.kind == gfx::Input::Click) {
                if (show_welcome && startButton.getGlobalBounds().contains({(float)in.x, (float)in.y})) {
                    show_welcome = false;
                    game_clock.restart();
                }
            } else if (in.kind == gfx::Input::Key) {
                if (in.key == sf::Keyboard::Key::Escape) {
                    g_keep_running = 0;
                    g_monitor_run  = 0;
                } else if (in.key == sf::Keyboard::Key::F12) {
                    char name[64];
                    snprintf(name, sizeof(name), "chrono-rift-%ld.png", (long)time(NULL));
                    pending_shot = name;
                } else if (show_welcome) {
                    if (in.key == sf::Keyboard::Key::Space || in.key == sf::Keyboard::Key::Enter) {
                        show_welcome = false;
                        game_clock.restart();
                    }
                } else {
                    handle_game_key(in.key);
                }
            }
        }

        if (!g_keep_running) {
            if (g_terminate_requested && gs) {
                sem_wait(&gs->state_mutex);
                gs->game_running = false;
                gs->game_over    = true;
                sem_post(&gs->state_mutex);
            }
            window.close();
            break;
        }

        const float t = anim_clock.getElapsedTime().asSeconds();
        window.clear({8, 12, 28});
        draw_background(t);

        if (show_welcome) {
            window.draw(welcomePanel);
            window.draw(startButton);   // drawn before its label so the label stays visible
            if (has_text) {
                window.draw(txt_title("Welcome to", 170, 180, 36, {160, 238, 255}));
                window.draw(txt_title("CHRONO RIFT", 170, 225, 64, {102, 235, 255}));
                window.draw(txt("A tactical RPG where time bends to your will.", 170, 320, 24, {230, 230, 255}));
                window.draw(txt("Press Enter or click the button to begin.", 170, 362, 18, {255, 215, 110}));
                window.draw(centered(txt("START ADVENTURE", 0, 466, 22, sf::Color::Black), 550.f));
                window.draw(centered(txt("A attack   Z exhaust   W weapon   H heal   K skip   U ultimate", 0, 560, 16,
                                         {200, 215, 240}), 550.f));
                window.draw(centered(txt("C/V take/release artifact   P pick up   T stun   F12 screenshot   Esc quit",
                                         0, 586, 16, {200, 215, 240}), 550.f));
            }
        } else {
            sem_wait(&gs->state_mutex);

            if (has_text) {
                window.draw(txt_title("CHRONO RIFT", 24, 16, 32, {120, 230, 255}));
                window.draw(txt("Kills: " + std::to_string(gs->enemies_killed) + "/" + std::to_string(gs->enemy_goal),
                                940, 24, 18, sf::Color::Yellow));
                if (g_ultimate_mode)
                    window.draw(centered(txt_title("ULTIMATE: enemies frozen", 0, 22, 20, {230, 150, 255}), 550.f));
                else if (gs->autoplay)
                    window.draw(centered(txt("AUTOPLAY", 0, 26, 16, {160, 200, 255}), 550.f));
            }

            const sf::Vector2f invPanelPos(20.f, 560.f);
            sf::RectangleShape invPanel({320.f, 230.f});
            invPanel.setPosition(invPanelPos);
            invPanel.setFillColor({8, 12, 20, 220});
            invPanel.setOutlineThickness(2.f);
            invPanel.setOutlineColor({100, 160, 255, 140});
            window.draw(invPanel);

            const sf::Vector2f logPanelPos(750.f, 560.f);
            sf::RectangleShape logPanel({330.f, 230.f});
            logPanel.setPosition(logPanelPos);
            logPanel.setFillColor({8, 12, 20, 200});
            logPanel.setOutlineThickness(2.f);
            logPanel.setOutlineColor({255, 210, 120, 160});
            window.draw(logPanel);

            for (int i = 0; i < gs->num_players; i++)
                draw_entity(&gs->entities[i], t);
            for (int i = 0; i < gs->num_enemies; i++)
                draw_entity(&gs->entities[ENEMY_BASE_IDX + i], t);

            if (has_text) {
                auto art_str = [](const Artifact& a) -> std::string {
                    if (!a.present) return "not yet";
                    if (a.holder < 0) return "free";
                    return "held";
                };
                window.draw(txt("Artifacts", 36, 570, 16, sf::Color(175, 220, 255)));
                window.draw(txt("Solar Core: " + art_str(gs->solar_core), 36, 592, 14, sf::Color::White));
                window.draw(txt("Lunar Blade: " + art_str(gs->lunar_blade), 36, 612, 14, sf::Color::White));
                window.draw(txt("Eclipse Relic: " + art_str(gs->eclipse_relic), 36, 632, 14, sf::Color::White));
                if (gs->drop_available) {
                    window.draw(txt("Dropped: " + std::string(WEAPON_TABLE[gs->dropped_weapon_id].name) +
                                    " (P to pick up)", 36, 652, 13, sf::Color(200, 220, 255)));
                }

                auto player_weapon_count = [&](int idx) {
                    int count = 0;
                    Entity* p = &gs->entities[idx];
                    for (int s = 0; s < INVENTORY_SLOTS; s++) {
                        if (p->inventory[s].is_start && p->inventory[s].weapon_id != WPN_NONE)
                            count++;
                    }
                    return count;
                };
                std::string player_summary = "Weapons held:";
                for (int i = 0; i < gs->num_players; i++) {
                    player_summary += " P" + std::to_string(i + 1) + "=" + std::to_string(player_weapon_count(i));
                    if (i + 1 < gs->num_players) player_summary += ",";
                }
                window.draw(txt(player_summary, 36, 672, 12, sf::Color(200, 220, 255)));

                window.draw(txt("Controls", 36, 692, 14, sf::Color::White));
                window.draw(txt("A: Attack   Z: Exhaust   W: Use weapon", 36, 712, 12, sf::Color::White));
                window.draw(txt("X: Swap in   H: Heal   K: Skip   T: Stun", 36, 728, 12, sf::Color::White));
                window.draw(txt("U: Ultimate   C: Take artifact   V: Release", 36, 744, 12, sf::Color::White));
                window.draw(txt("P: Pick up   F12: Screenshot   Esc: Quit", 36, 760, 12, sf::Color::White));

                // Weapon bar: weapons held by every player (the active player's are highlighted)
                const float weaponBarWidth = 380.f;
                const float weaponBarX = (WIN_W - weaponBarWidth) * 0.5f;
                const float weaponBarY = WIN_H - 82.f;
                sf::RectangleShape weaponBar({weaponBarWidth, 58.f});
                weaponBar.setPosition({weaponBarX, weaponBarY});
                weaponBar.setFillColor({18, 28, 42, 210});
                weaponBar.setOutlineThickness(1.5f);
                weaponBar.setOutlineColor({120, 170, 230, 180});
                window.draw(weaponBar);
                window.draw(txt("Weapon Inventory", weaponBarX + 18.f, weaponBarY + 8.f, 12, sf::Color(180, 220, 255)));

                const float weaponIconY = weaponBarY + 30.f;
                float weaponX = weaponBarX + 150.f;
                int shown = 0;
                for (int p = 0; p < gs->num_players && shown < 4; p++) {
                    Entity* player = &gs->entities[p];
                    const bool is_active = (gs->active_entity == p);
                    for (int s = 0; s < INVENTORY_SLOTS && shown < 4; s++) {
                        if (player->inventory[s].weapon_id == WPN_NONE || !player->inventory[s].is_start)
                            continue;
                        const int wid = player->inventory[s].weapon_id;

                        sf::RectangleShape slot({48.f, 48.f});
                        slot.setPosition({weaponX - 4.f, weaponIconY - 26.f});
                        slot.setFillColor(is_active ? sf::Color(100, 150, 200, 180) : sf::Color(80, 100, 140, 150));
                        slot.setOutlineThickness(1.f);
                        slot.setOutlineColor(is_active ? sf::Color::Yellow : sf::Color(120, 140, 180, 200));
                        window.draw(slot);

                        if (wid > 0 && wid < NUM_WEAPONS && weaponTexturesLoaded[wid]) {
                            sf::Sprite weaponSprite(weaponTextures[wid]);
                            const sf::Vector2u ts = weaponTextures[wid].getSize();
                            const float scale = 36.f / std::max(1u, std::max(ts.x, ts.y));
                            weaponSprite.setScale({scale, scale});
                            weaponSprite.setPosition({weaponX + 2.f, weaponIconY - 20.f});
                            window.draw(weaponSprite);
                        } else if (wid > 0 && wid < NUM_WEAPONS) {
                            // No icon: the weapon's initials
                            const std::string name = WEAPON_TABLE[wid].name;
                            const size_t space = name.find(' ');
                            std::string initials(1, name[0]);
                            if (space != std::string::npos && space + 1 < name.size()) initials += name[space + 1];
                            window.draw(centered(txt_title(initials, 0, weaponIconY - 14.f, 16, sf::Color::White), weaponX + 20.f));
                        }
                        window.draw(txt("P" + std::to_string(p + 1), weaponX - 2.f, weaponIconY - 26.f, 10,
                                        is_active ? sf::Color::Yellow : sf::Color(200, 220, 255)));
                        weaponX += 54.f;
                        shown++;
                    }
                }
                if (shown == 0)
                    window.draw(txt("(none yet)", weaponBarX + 150.f, weaponIconY - 12.f, 12, sf::Color(170, 180, 210)));

                // Action log, newest first. Long entries are shortened to fit the panel.
                window.draw(txt("Action Log", logPanelPos.x + 12.f, 570, 16, sf::Color(255, 220, 170)));
                const ActionLog* L = &gs->log;
                for (int k = 0; k < L->count && k < 10; k++) {
                    const int idx = (L->head + L->count - 1 - k) % MAX_LOG_ENTRIES;
                    std::string line = L->entries[idx];
                    if (line.size() > 44) line = line.substr(0, 42) + "...";
                    window.draw(txt(line, logPanelPos.x + 12.f, 596.f + k * 18.f, 12, {170, 210, 255}));
                }
            }

            if (gs->game_over && has_text) {
                sf::RectangleShape overlay({(float)WIN_W, (float)WIN_H});
                overlay.setFillColor({0, 0, 0, 175});
                window.draw(overlay);
                const bool won = gs->player_won;
                window.draw(centered(txt_title(won ? "VICTORY!" : "DEFEAT!", 0, 290, 72,
                                               won ? sf::Color(90, 240, 140) : sf::Color(255, 90, 90)), 550.f));
                window.draw(centered(txt("Enemies defeated: " + std::to_string(gs->enemies_killed) + "/" +
                                         std::to_string(gs->enemy_goal), 0, 395, 22, sf::Color::White), 550.f));
                window.draw(centered(txt("Press Esc or close the window to exit.", 0, 435, 18,
                                         sf::Color(200, 210, 230)), 550.f));
            }

            sem_post(&gs->state_mutex);

            if (!g_screenshot_path.empty() && !screenshot_done &&
                game_clock.getElapsedTime().asSeconds() >= g_screenshot_delay) {
                pending_shot = g_screenshot_path;
                screenshot_done = true;
            }
        }

        if (!pending_shot.empty()) {
            if (gfx::save_screenshot(window, pending_shot))
                fprintf(stderr, "[Arbiter] Screenshot saved: %s\n", pending_shot.c_str());
            else
                fprintf(stderr, "[Arbiter] Could not save screenshot: %s\n", pending_shot.c_str());
            pending_shot.clear();
        }
        window.display();
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// main
// ─────────────────────────────────────────────────────────────────────────────
static void print_usage(void)
{
    printf("Usage: arbiter [PLAYERS] [HIP_PROCESSES] [--autoplay] [--screenshot FILE [--screenshot-delay S]]\n"
           "  PLAYERS               party size, 1-4 (asked at startup if omitted)\n"
           "  HIP_PROCESSES         1 = one input process, 2 = split the party over two\n"
           "  --autoplay            the computer plays your party too (demo mode)\n"
           "  --screenshot FILE     save the window to FILE after a few seconds of play\n"
           "  --screenshot-delay S  seconds to wait before that screenshot (default 5)\n"
           "Set CHRONO_DEBUG=1 for detailed tracing from all three processes.\n");
}

int main(int argc, char* argv[])
{
    signal(SIGALRM, sigalrm_handler);
    signal(SIGTERM, sigterm_handler);
    signal(SIGCHLD, sigchld_handler);

    int np = 0, hip_mode = 0;
    bool autoplay = false;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--autoplay") {
            autoplay = true;
        } else if (arg == "--screenshot" && i + 1 < argc) {
            g_screenshot_path = argv[++i];
        } else if (arg == "--screenshot-delay" && i + 1 < argc) {
            g_screenshot_delay = (float)atof(argv[++i]);
        } else if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (np == 0 && atoi(arg.c_str()) >= 1 && atoi(arg.c_str()) <= MAX_PLAYERS) {
            np = atoi(arg.c_str());
        } else if (hip_mode == 0 && (arg == "1" || arg == "2")) {
            hip_mode = atoi(arg.c_str());
        } else {
            print_usage();
            return 1;
        }
    }
    if (np == 0) np = prompt_party_size();
    if (hip_mode == 0) hip_mode = prompt_hip_process_count();

    g_bin_dir = executable_dir();
    init_shared_memory();
    gs->autoplay = autoplay;
    init_entities(np);
    setup_player_ownership(np, hip_mode);
    DLOG("[INFO] HIP mode=%d active, player ownership:\n", hip_mode);
    for (int i = 0; i < np; i++) {
        DLOG("[INFO]   Player %d -> HIP %d\n", i + 1, gs->player_owner[i]);
    }
    log_safe("Chrono Rift started!");

    spawn_processes();

    pthread_t sched_tid, monitor_tid;
    pthread_create(&sched_tid,   nullptr, scheduler_thread, nullptr);
    pthread_create(&monitor_tid, nullptr, deadlock_monitor, nullptr);

    // SFML must run on main thread - only if display is available
    pthread_t render_tid;
    bool render_started = false;

    g_asset_dir = resolve_asset_dir();
    DLOG("[Arbiter] DISPLAY env var: %s\n", getenv("DISPLAY") ? getenv("DISPLAY") : "NOT SET");
    DLOG("[Arbiter] Asset dir: %s\n", g_asset_dir.c_str());
    
    if (getenv("DISPLAY")) {
        DLOG("[Arbiter] Creating render thread...\n");
        pthread_create(&render_tid, nullptr, render_thread_func, nullptr);
        render_started = true;
        DLOG("[Arbiter] Render thread created.\n");
    } else {
        fprintf(stderr, "[Arbiter] No DISPLAY set: running headless (no window)\n");
        // Headless: run until the game ends or SIGTERM arrives
        while (g_keep_running) {
            sem_wait(&gs->state_mutex);
            const bool over = gs->game_over;
            const bool won  = gs->player_won;
            const int kills = gs->enemies_killed;
            sem_post(&gs->state_mutex);
            if (over) {
                printf("%s (%d enemies defeated)\n", won ? "VICTORY!" : "DEFEAT!", kills);
                break;
            }
            sleep(1);
        }
    }

    if (render_started) {
        pthread_join(render_tid, nullptr);
    }

    // Shutdown
    g_keep_running = 0;
    g_monitor_run  = 0;

    pthread_join(sched_tid,   nullptr);
    pthread_join(monitor_tid, nullptr);

    for (int i = 0; i < gs->hip_process_count; i++) {
        if (gs->hip_pids[i] > 0)
            kill(gs->hip_pids[i], SIGTERM);
    }
    if (gs->asp_pid > 0) {
        kill(gs->asp_pid, SIGCONT);
        kill(gs->asp_pid, SIGTERM);
    }
    for (int i = 0; i < gs->hip_process_count; i++) {
        if (gs->hip_pids[i] > 0)
            waitpid(gs->hip_pids[i], nullptr, 0);
    }
    if (gs->asp_pid > 0)
        waitpid(gs->asp_pid, nullptr, 0);

    destroy_shared_memory();
    return 0;
}