/**
 * snapback — Nintendo Switch sysmodule
 *
 * Auto-reconnects Apple headphones (AirPods / Beats) on boot by initiating
 * a Bluetooth audio connection to any paired audio device(s) found in range.
 *
 * Targets: Atmosphere CFW, firmware 13.0.0+ (native BT audio support)
 * Build:   devkitPro / devkitA64 + libnx
 *
 * Config (optional):
 *   /switch/snapback/config.ini
 *
 * Log output:
 *   /switch/snapback/log.txt
 */

#include <switch.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <cctype>
#include <strings.h>
#include <sys/stat.h>

// ─── Sysmodule identity ────────────────────────────────────────────────────
extern "C" {
    u32 __nx_applet_type     = AppletType_None;
    u32 __nx_fs_num_sessions = 1;
    void __libnx_initheap(void) {
        static char heap[256 * 1024];
        extern char* fake_heap_start;
        extern char* fake_heap_end;
        fake_heap_start = heap;
        fake_heap_end   = heap + sizeof(heap);
    }
}

// ─── Diagnostic builds ──────────────────────────────────────────────────────
// make EXTRA_DEFS=-DSNAP_TEST_NOLBL : never opens lbl (display/backlight);
//   wake is detected only from the clock gap after sleep.
// make EXTRA_DEFS=-DSNAP_TEST_NOSD  : no SD reads or writes after the boot
//   reconnect (no log, status, config reload, reset flag, clock.txt).
// Without either, this is the normal release build.
#if defined(SNAP_TEST_NOLBL)
#define SNAP_VERSION "1.5-test-nolbl"
#elif defined(SNAP_TEST_NOSD)
#define SNAP_VERSION "1.5-test-nosd"
#else
#define SNAP_VERSION "1.5"
#endif
static bool g_sd_off = false;   // SNAP_TEST_NOSD: set after the boot reconnect

// ─── Paths ─────────────────────────────────────────────────────────────────
#define CONFIG_PATH "sdmc:/switch/snapback/config.ini"
#define LOG_PATH    "sdmc:/switch/snapback/log.txt"
#define STATUS_PATH "sdmc:/switch/snapback/status.json"
#define RESET_FLAG  "sdmc:/switch/snapback/reset.flag"
#define CLOCK_PATH  "sdmc:/switch/snapback/clock.txt"

// ─── Mode ──────────────────────────────────────────────────────────────────
typedef enum { MODE_POLLING, MODE_WAKE } RunMode;
static RunMode g_mode = MODE_WAKE;   // default: reconnect on boot and screen-on only

// ─── Tunables ──────────────────────────────────────────────────────────────
static int g_polling_interval_sec = 12;
static int g_boot_delay_sec       = 18;
static int g_max_retries          = 0;

static BtdrvAddress g_filter_addr    = {};
static bool         g_filter_set     = false;
static char         g_filter_name[64] = {};

// ─── Logging ───────────────────────────────────────────────────────────────
static FILE* g_log      = nullptr;
static int   g_log_lines = 0;
static const int LOG_ROTATE_LINES = 500;
static Mutex g_log_mutex;   // the power-state thread logs too

// The log is opened, appended and closed for every line so other programs
// (DBI's FTP, the config app) can read it while the module runs; v1.3 kept it
// open and it could not be read remotely. Lines are rare, so the cost is low.
static void log_open() {
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/snapback", 0777);
    FILE* f = fopen(LOG_PATH, "w");     // fresh log each boot
    if (f) fclose(f);
    g_log = f ? (FILE*)1 : nullptr;     // non-null = logging enabled
    g_log_lines = 0;
}

static void log_print(const char* fmt, ...) {
    if (!g_log || g_sd_off) return;
    mutexLock(&g_log_mutex);
    FILE* f = fopen(LOG_PATH, g_log_lines >= LOG_ROTATE_LINES ? "w" : "a");
    if (f) {
        if (g_log_lines >= LOG_ROTATE_LINES) { fprintf(f, "[log] rotated\n"); g_log_lines = 0; }
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fclose(f);
        g_log_lines++;
    }
    mutexUnlock(&g_log_mutex);
}

// ─── Address helpers ───────────────────────────────────────────────────────
static void addr_to_str(const BtdrvAddress& a, char* out, size_t sz) {
    snprintf(out, sz, "%02X:%02X:%02X:%02X:%02X:%02X",
             a.address[0], a.address[1], a.address[2],
             a.address[3], a.address[4], a.address[5]);
}

static bool addr_eq(const BtdrvAddress& a, const BtdrvAddress& b) {
    return memcmp(a.address, b.address, 6) == 0;
}

// ─── Config parser ─────────────────────────────────────────────────────────
static bool parse_mac(const char* s, BtdrvAddress& out) {
    unsigned b[6] = {};
    if (sscanf(s, "%02x:%02x:%02x:%02x:%02x:%02x",
               &b[0],&b[1],&b[2],&b[3],&b[4],&b[5]) != 6 &&
        sscanf(s, "%02X:%02X:%02X:%02X:%02X:%02X",
               &b[0],&b[1],&b[2],&b[3],&b[4],&b[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) out.address[i] = (u8)b[i];
    return true;
}

static void trim(char* s) {
    int n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' ||
                     s[n-1] == ' '  || s[n-1] == '\t')) s[--n] = 0;
    int i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s+i, strlen(s+i)+1);
}

static void load_config() {
    FILE* f = fopen(CONFIG_PATH, "r");
    if (!f) {
        log_print("[cfg] No config.ini — using defaults (wake mode)\n");
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0] || line[0] == '#' || line[0] == ';') continue;
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char* key = line; trim(key);
        char* val = eq+1; trim(val);

        if (strcasecmp(key, "address") == 0) {
            if (parse_mac(val, g_filter_addr)) {
                g_filter_set = true;
                log_print("[cfg] Filter address: %s\n", val);
            }
        } else if (strcasecmp(key, "name") == 0) {
            strncpy(g_filter_name, val, sizeof(g_filter_name)-1);
            log_print("[cfg] Device name: %s\n", g_filter_name);
        } else if (strcasecmp(key, "mode") == 0) {
            if (strcasecmp(val, "wake") == 0) {
                g_mode = MODE_WAKE;
                log_print("[cfg] Mode: wake\n");
            } else {
                g_mode = MODE_POLLING;
                log_print("[cfg] Mode: polling\n");
            }
        } else if (strcasecmp(key, "polling_interval") == 0 ||
                   strcasecmp(key, "retry_interval") == 0) {
            g_polling_interval_sec = atoi(val);
            log_print("[cfg] Polling interval: %ds\n", g_polling_interval_sec);
        } else if (strcasecmp(key, "boot_delay") == 0) {
            g_boot_delay_sec = atoi(val);
            log_print("[cfg] Boot delay: %ds\n", g_boot_delay_sec);
        } else if (strcasecmp(key, "max_retries") == 0) {
            g_max_retries = atoi(val);
            log_print("[cfg] Max retries: %d\n", g_max_retries);
        }
    }
    fclose(f);
}

// ─── Bluetooth session ─────────────────────────────────────────────────────
// btdrv is opened for a reconnect burst and released at its end (bt_reset).
//
// btm is NOT held. It has very few sessions, and the system and other
// sysmodules (e.g. MissionControl) need them; running out can crash the
// console. Since v1.5 the paired list comes from set:sys, and btm is opened
// only for the "is it connected?" query and closed straight after.
// Thanks to masagrator for pointing this out.
static bool g_bt_open = false;

static bool bt_ensure_open() {
    if (g_bt_open) return true;
    Result rc = btdrvInitialize();
    if (R_FAILED(rc)) {
        log_print("[bt] btdrvInitialize: 0x%08X\n", rc);
        return false;
    }
    g_bt_open = true;
    return true;
}

static void bt_reset() {
    if (!g_bt_open) return;
    btdrvExit();
    g_bt_open = false;
}

// ─── Status / soft-reset ───────────────────────────────────────────────────
// Sysmodule writes status.json after every cycle so the config app can show
// "running / stuck / 60s success rate". reset.flag is checked at the top of
// every cycle: if present, the file is removed and BT services + counters
// are wiped — a "soft restart" that doesn't require terminating the process.
struct AttemptRec { u64 ts_sec; bool success; };
static AttemptRec g_history[64]   = {};
static int        g_history_idx   = 0;
static const char* g_last_result  = "none";

static u64 uptime_sec() {
    // Switch system tick runs at 19.2 MHz.
    return armGetSystemTick() / 19'200'000ULL;
}

static void record_attempt(bool ok, const char* label) {
    g_history[g_history_idx] = { uptime_sec(), ok };
    g_history_idx = (g_history_idx + 1) % 64;
    g_last_result = label;
}

static void count_window_60s(int* attempts, int* successes) {
    u64 now = uptime_sec();
    *attempts = 0;
    *successes = 0;
    for (int i = 0; i < 64; i++) {
        if (g_history[i].ts_sec == 0) continue;
        if (now - g_history[i].ts_sec > 60) continue;
        (*attempts)++;
        if (g_history[i].success) (*successes)++;
    }
}

static void write_status(bool screen_on) {
    if (g_sd_off) return;
    int att, succ;
    count_window_60s(&att, &succ);
    FILE* f = fopen(STATUS_PATH, "w");
    if (!f) return;
    fprintf(f, "{\n");
    fprintf(f, "  \"version\": \"%s\",\n", SNAP_VERSION);
    fprintf(f, "  \"mode\": \"%s\",\n", g_mode == MODE_WAKE ? "wake" : "polling");
    fprintf(f, "  \"screen_on\": %s,\n", screen_on ? "true" : "false");
    fprintf(f, "  \"bt_open\": %s,\n", g_bt_open ? "true" : "false");
    fprintf(f, "  \"last_result\": \"%s\",\n", g_last_result);
    fprintf(f, "  \"attempts_60s\": %d,\n", att);
    fprintf(f, "  \"successes_60s\": %d,\n", succ);
    fprintf(f, "  \"uptime_sec\": %llu\n", (unsigned long long)uptime_sec());
    fprintf(f, "}\n");
    fclose(f);
}

static bool check_reset_flag() {
    if (g_sd_off) return false;
    FILE* f = fopen(RESET_FLAG, "r");
    if (!f) return false;
    fclose(f);
    remove(RESET_FLAG);
    return true;
}

static void apply_soft_reset() {
    log_print("[main] Soft reset requested via flag\n");
    bt_reset();
    memset(g_history, 0, sizeof(g_history));
    g_history_idx = 0;
    g_last_result = "reset";
}

// ─── Bluetooth helpers ─────────────────────────────────────────────────────
static void log_paired(const char* src, int i, const BtdrvAddress& a, const char* name, bool used) {
    char addr_s[18];
    addr_to_str(a, addr_s, sizeof(addr_s));
    log_print("[bt]   %s[%d] = %s  \"%s\"%s\n", src, i, addr_s, name, used ? "" : "  (skipped)");
}

// Paired list from set:sys (the system settings): no btm session needed.
// Same approach as masagrator's BT_Audio-ovl. Returns -1 if set:sys failed.
static SetSysBluetoothDevicesSettings g_bt_settings[16];   // ~10 KB: keep off the stack

static int paired_from_setsys(BtdrvAddress* out, int max_out) {
    Result rc = setsysInitialize();
    if (R_FAILED(rc)) { log_print("[bt] setsysInitialize: 0x%08X\n", rc); return -1; }
    s32 total = 0;
    rc = setsysGetBluetoothDevicesSettings(&total, g_bt_settings, 16);
    setsysExit();
    if (R_FAILED(rc)) { log_print("[bt] setsysGetBluetoothDevicesSettings: 0x%08X\n", rc); return -1; }

    log_print("[bt] set:sys => %d paired device(s)\n", (int)total);
    int count = 0;
    for (s32 i = 0; i < total && i < 16; i++) {
        const SetSysBluetoothDevicesSettings& d = g_bt_settings[i];
        // Major device class sits in the middle byte of the 24-bit Class of
        // Device (bits 8-12) whichever byte order is stored. 0x04 = Audio/Video
        // (headphones, speakers); controllers are 0x05 (Peripheral).
        bool is_audio = (d.class_of_device.class_of_device[1] & 0x1F) == 0x04;
        // A device picked in the config app is used whatever its class says.
        bool use = g_filter_set ? addr_eq(d.addr, g_filter_addr) : is_audio;
        const char* name = hosversionAtLeast(13,0,0) ? d.name2 : d.name.name;
        log_paired("paired", (int)i, d.addr, name, use);
        if (use && count < max_out) out[count++] = d.addr;
    }
    return count;
}

// Fallback for firmware where set:sys fails: the v1.4 btm path, with btm
// opened only for this call.
static int paired_from_btm(BtdrvAddress* out, int max_out) {
    Result rc = btmInitialize();
    if (R_FAILED(rc)) { log_print("[bt] btmInitialize: 0x%08X\n", rc); return 0; }
    int count = 0;
    const s32 MAX_DEV = 8;
    BtmDeviceInfoV13 devs[MAX_DEV] = {};
    s32 total = 0;
    rc = btmGetDeviceInfo(BtmProfile_Audio, devs, MAX_DEV, &total);
    if (R_SUCCEEDED(rc)) {
        log_print("[bt] btmGetDeviceInfo(Audio) => %d device(s)\n", (int)total);
        for (s32 i = 0; i < total && i < MAX_DEV; i++) {
            bool use = !g_filter_set || addr_eq(devs[i].addr, g_filter_addr);
            log_paired("btm", (int)i, devs[i].addr, devs[i].name, use);
            if (use && count < max_out) out[count++] = devs[i].addr;
        }
    } else {
        log_print("[bt] btmGetDeviceInfo rc=0x%08X, trying legacy\n", rc);
        BtmDeviceInfoList list = {};
        rc = btmLegacyGetDeviceInfo(&list);
        if (R_SUCCEEDED(rc)) {
            log_print("[bt] btmLegacyGetDeviceInfo => %u device(s)\n", list.device_count);
            for (u32 i = 0; i < list.device_count; i++) {
                bool use = !g_filter_set || addr_eq(list.devices[i].addr, g_filter_addr);
                log_paired("legacy", (int)i, list.devices[i].addr, "", use);
                if (use && count < max_out) out[count++] = list.devices[i].addr;
            }
        } else {
            log_print("[bt] btmLegacyGetDeviceInfo rc=0x%08X\n", rc);
        }
    }
    btmExit();
    return count;
}

static int get_paired_audio_devices(BtdrvAddress* out, int max_out) {
    int n = paired_from_setsys(out, max_out);
    return n >= 0 ? n : paired_from_btm(out, max_out);
}

// Connected audio devices. This is the one query that still needs btm (no
// other service reports it), so btm is opened for it and closed at once.
// Returns -1 if btm could not be opened: the state is then unknown.
static int get_connected_audio(BtdrvAddress* out, int max_out) {
    Result rc = btmInitialize();
    if (R_FAILED(rc)) { log_print("[bt] btmInitialize: 0x%08X\n", rc); return -1; }
    int n = 0;
    const s32 MAX_DEV = 8;
    BtmConnectedDeviceV13 connected[MAX_DEV] = {};
    s32 total = 0;
    rc = btmGetDeviceCondition(BtmProfile_Audio, connected, MAX_DEV, &total);
    if (R_SUCCEEDED(rc)) {
        for (s32 i = 0; i < total && i < MAX_DEV && n < max_out; i++) out[n++] = connected[i].address;
    } else {
        BtmDeviceCondition cond = {};
        rc = btmLegacyGetDeviceCondition(&cond);
        if (R_SUCCEEDED(rc))
            for (u32 i = 0; i < cond.v900.connected_count && i < 8 && n < max_out; i++)
                out[n++] = cond.v900.devices[i].address;
    }
    btmExit();
    return n;
}

static bool addr_in(const BtdrvAddress& a, const BtdrvAddress* list, int n) {
    for (int i = 0; i < n; i++) if (addr_eq(a, list[i])) return true;
    return false;
}

static Result connect_audio_device(const BtdrvAddress& addr) {
    char addr_s[18];
    addr_to_str(addr, addr_s, sizeof(addr_s));
    log_print("[bt] Connecting to %s ...\n", addr_s);

    Result rc = btdrvOpenAudioConnection(addr);
    log_print("[bt]   btdrvOpenAudioConnection => 0x%08X\n", rc);
    if (R_SUCCEEDED(rc)) return rc;

    rc = btdrvTriggerConnection(addr, (u16)0);
    log_print("[bt]   btdrvTriggerConnection => 0x%08X\n", rc);
    return rc;
}

// Returns true if every candidate is connected at end of attempt. A
// `screen_still_on` predicate is consulted before each connect call so that
// a sleep transition mid-cycle aborts further attempts — this prevents the
// sysmodule from waking peripherals after the user has put the Switch into
// rest mode.
typedef bool (*ScreenCheckFn)();

static bool attempt_all_candidates(ScreenCheckFn screen_still_on) {
    BtdrvAddress candidates[8] = {};
    int n = get_paired_audio_devices(candidates, 8);
    log_print("[main] %d candidate(s)\n", n);
    BtdrvAddress conn[8] = {};
    int nc = get_connected_audio(conn, 8);      // -1 (unknown): just try them all

    bool all_connected = true;
    for (int i = 0; i < n; i++) {
        if (addr_in(candidates[i], conn, nc)) {
            char addr_s[18];
            addr_to_str(candidates[i], addr_s, sizeof(addr_s));
            log_print("[bt] %s already connected, skipping\n", addr_s);
            continue;
        }
        if (screen_still_on && !screen_still_on()) {
            log_print("[main] Aborting: screen turned off mid-cycle\n");
            return false;
        }
        Result rc = connect_audio_device(candidates[i]);
        if (R_FAILED(rc)) {
            log_print("[main] Failed 0x%08X\n", rc);
            all_connected = false;
        }
    }
    return all_connected;
}

// ─── Config hot reload ─────────────────────────────────────────────────────
// Re-read config.ini only when the file changes (checked every heartbeat), so
// the log is not flooded and the SD card is not hit for nothing.
static time_t g_cfg_mtime = 0;

static void reload_config_if_changed() {
    if (g_sd_off) return;
    struct stat st;
    time_t m = (stat(CONFIG_PATH, &st) == 0) ? st.st_mtime : 0;
    if (m == g_cfg_mtime) return;
    g_cfg_mtime = m;
    g_mode                 = MODE_WAKE;
    g_polling_interval_sec = 12;
    g_boot_delay_sec       = 18;
    g_max_retries          = 0;
    g_filter_set           = false;
    memset(&g_filter_addr, 0, sizeof(g_filter_addr));
    memset(g_filter_name,  0, sizeof(g_filter_name));
    log_print("[cfg] config.ini changed, reloading\n");
    load_config();
}

// ─── Wake detection (no power-module registration) ─────────────────────────
// v1.2–v1.3.1 registered with PSC as a power module. The console WAITS for
// every power module before it sleeps, wakes, reboots or powers off, so any
// delay in this module (Bluetooth, SD, a thread) froze the whole console.
// v1.4 does not register at all: the console never waits for it, so it cannot
// block a power transition. It is single-threaded (no concurrent SD access).
//
// A "wake" is the backlight going from off to on: the user picked the console
// up. Background wakes (downloads, sync, notifications) keep the screen off
// and are ignored. The check is one small lbl call every 2 s while the console
// is awake; while it sleeps the process is suspended and nothing runs.
// Bluetooth is only touched in a reconnect burst.

static const int TICK_SEC      = 2;    // screen check period
static const int HEARTBEAT_SEC = 15;   // status.json refresh while the screen is on

static bool g_lbl_ok  = false;
static bool g_time_ok = false;

// Wall-clock seconds (keeps running while the console sleeps), 0 if unknown.
static u64 wall_sec() {
    u64 t = 0;
    if (!g_time_ok || R_FAILED(timeGetCurrentTime(TimeType_Default, &t))) return 0;
    return t;
}

// ─── Clock calibration (v1.5) ──────────────────────────────────────────────
// The wall clock (time service) is only here in case the system tick stops
// while the console sleeps; then a short sleep would go unnoticed. time also
// has few sessions, so it should not be held without a reason.
// On the first real sleep, both clocks are compared:
//   tick kept counting -> tick alone is enough: time is closed for good and
//                         clock.txt = "tick", so later boots never open it.
//   tick stopped       -> time is needed: clock.txt = "wall", keep it.
// Delete clock.txt to measure again.
typedef enum { CLOCK_UNKNOWN, CLOCK_TICK, CLOCK_WALL } ClockMode;
static ClockMode g_clock = CLOCK_UNKNOWN;

static ClockMode clock_load() {
    FILE* f = fopen(CLOCK_PATH, "r");
    if (!f) return CLOCK_UNKNOWN;
    char b[16] = {};
    fgets(b, sizeof(b), f);
    fclose(f);
    if (strncmp(b, "tick", 4) == 0) return CLOCK_TICK;
    if (strncmp(b, "wall", 4) == 0) return CLOCK_WALL;
    return CLOCK_UNKNOWN;
}

static void clock_save(ClockMode m) {
    if (g_sd_off) return;
    FILE* f = fopen(CLOCK_PATH, "w");
    if (f) { fputs(m == CLOCK_TICK ? "tick\n" : "wall\n", f); fclose(f); }
}

// Called on each resume with both measured gaps (seconds).
static void clock_calibrate(u64 gap_tick, u64 gap_wall) {
    if (g_clock != CLOCK_UNKNOWN || !g_time_ok || gap_wall < 30) return;
    log_print("[clock] Sleep of %llus by wall clock, %llus by tick\n",
              (unsigned long long)gap_wall, (unsigned long long)gap_tick);
    if (gap_tick + 3 >= gap_wall) {
        g_clock = CLOCK_TICK;
        timeExit();
        g_time_ok = false;
        log_print("[clock] Tick keeps counting in sleep: time service closed, not needed\n");
    } else {
        g_clock = CLOCK_WALL;
        log_print("[clock] Tick stops in sleep: keeping the time service\n");
    }
    clock_save(g_clock);
}

static bool screen_is_on() {
    if (!g_lbl_ok) return true;                          // cannot tell: assume on
    LblBacklightSwitchStatus st = LblBacklightSwitchStatus_Disabled;
    if (R_FAILED(lblGetBacklightSwitchStatus(&st))) return true;
    return st == LblBacklightSwitchStatus_Enabled || st == LblBacklightSwitchStatus_Enabling;
}

static bool g_screen = true;           // last observed screen state
static bool screen_still_on() { return screen_is_on(); }

// Sleeps up to `sec` seconds in 1 s steps; false as soon as the screen goes off.
static bool sleep_screen_on(int sec) {
    for (int i = 0; i < sec; i++) {
        if (!screen_is_on()) return false;
        svcSleepThread(1'000'000'000ULL);
    }
    return screen_is_on();
}

// Only one audio device can be connected at a time: "connected" = any is.
static bool any_connected_now() {
    BtdrvAddress c[8] = {}, conn[8] = {};
    int n = get_paired_audio_devices(c, 8);
    if (n == 0) return false;
    int nc = get_connected_audio(conn, 8);
    for (int i = 0; i < n; i++) if (addr_in(c[i], conn, nc)) return true;
    return false;
}

// One reconnect burst: a few tries a few seconds apart, then STOP until the
// next trigger. Aborts as soon as the screen goes off. Bluetooth services are
// released at the end so nothing is held between bursts.
static bool reconnect_burst(const char* why, int tries) {
    log_print("[main] Reconnect (%s), up to %d tr%s\n", why, tries, tries == 1 ? "y" : "ies");
    bool ok = false;
    for (int i = 0; i < tries && !ok; i++) {
        if (i && !sleep_screen_on(8)) break;
        if (!screen_is_on()) break;
        if (!bt_ensure_open()) { record_attempt(false, "bt_init_fail"); write_status(true); continue; }
        if (any_connected_now()) { ok = true; record_attempt(true, "already_connected"); break; }
        attempt_all_candidates(screen_still_on);
        ok = sleep_screen_on(6) && any_connected_now();
        record_attempt(ok, ok ? "ok" : "fail");
        write_status(true);
    }
    bt_reset();
    if (!screen_is_on()) { g_last_result = "aborted_screen_off"; log_print("[main] Stopped: screen went off\n"); }
    else log_print("[main] %s\n", ok ? "Connected" : "Not connected, giving up until next wake");
    write_status(screen_is_on());
    return ok;
}

// ─── Entry point ───────────────────────────────────────────────────────────
// Modes (config.ini "mode"):
//   wake    : reconnect at boot and each time the screen turns on, then stop.
//   polling : the same, plus one try every polling_interval s while the
//             screen is on (300 s once connected).
int main(int, char**) {
    Result rc = fsInitialize();
    if (R_FAILED(rc)) return 1;
    fsdevMountSdmc();
    mutexInit(&g_log_mutex);
    log_open();

    log_print("==============================================\n");
    log_print("  snapback v%s  (%s %s)\n", SNAP_VERSION, __DATE__, __TIME__);
    log_print("  no power-module registration, single thread, btm not held\n");
    log_print("==============================================\n");

    reload_config_if_changed();
#if defined(SNAP_TEST_NOLBL)
    g_lbl_ok  = false;   // test build: lbl never opened
    log_print("[test] lbl disabled: wake detected from the clock gap only\n");
#else
    g_lbl_ok  = R_SUCCEEDED(lblInitialize());
#endif
    g_clock   = clock_load();
    if (g_clock == CLOCK_TICK) log_print("[clock] Tick survives sleep (clock.txt): time service not used\n");
    else g_time_ok = R_SUCCEEDED(timeInitialize());
    log_print("[main] Screen detection %s\n", g_lbl_ok ? "on (lbl)" : "UNAVAILABLE: only boot reconnect");

    log_print("[main] Boot delay %ds ...\n", g_boot_delay_sec);
    svcSleepThread((u64)g_boot_delay_sec * 1'000'000'000ULL);

    g_screen = screen_is_on();
    if (g_screen) reconnect_burst("boot", g_max_retries > 0 ? g_max_retries : 3);
    g_screen = screen_is_on();
#if defined(SNAP_TEST_NOSD)
    log_print("[test] SD access off from now on (no log, status or config reload)\n");
    g_sd_off = true;
#endif

    u64 last_tick     = armGetSystemTick();
    u64 last_wall     = wall_sec();
    u64 next_poll     = uptime_sec() + g_polling_interval_sec;
    u64 next_status   = 0;

    while (true) {
        // Measure the gap across this wait only: our own pauses inside a
        // reconnect burst must not look like the console having slept.
        last_tick = armGetSystemTick();
        last_wall = wall_sec();
        svcSleepThread((u64)TICK_SEC * 1'000'000'000ULL);

        // A long gap in either clock means the process was suspended: the
        // console slept. A short sleep can start and end between two checks,
        // so the screen alone may never be seen off; the gap catches that.
        u64 now_tick = armGetSystemTick();
        u64 now_wall = wall_sec();
        u64 gap_tick = (now_tick - last_tick) / 19'200'000ULL;
        u64 gap_wall = (now_wall && last_wall && now_wall > last_wall) ? now_wall - last_wall : 0;
        u64 gap = gap_tick > gap_wall ? gap_tick : gap_wall;
        bool resumed = gap > (u64)TICK_SEC + 5;
        if (resumed) {
            log_print("[main] Resumed after ~%llus suspended\n", (unsigned long long)gap);
            clock_calibrate(gap_tick, gap_wall);
        }

        bool on = screen_is_on();
        bool woke = on && (!g_screen || resumed);   // screen off->on, or slept and screen on now
        if (on != g_screen) log_print("[main] Screen %s\n", on ? "ON" : "off");
        g_screen = on;
        {
            if (woke) {
                // Let Bluetooth settle after wake, and make sure it is a real wake.
                if (sleep_screen_on(3)) reconnect_burst("wake", g_max_retries > 0 ? g_max_retries : 3);
                next_poll = uptime_sec() + g_polling_interval_sec;
            }
        }
        if (!g_screen) continue;       // screen off: no SD, no Bluetooth, nothing

        reload_config_if_changed();
        if (check_reset_flag()) { apply_soft_reset(); reconnect_burst("soft reset", 3); }

        if (g_mode == MODE_POLLING && uptime_sec() >= next_poll) {
            bool ok = reconnect_burst("poll", 1);
            int iv = g_polling_interval_sec < 5 ? 5 : g_polling_interval_sec;
            next_poll = uptime_sec() + (ok ? 300 : iv);
        }
        if (uptime_sec() >= next_status) { write_status(true); next_status = uptime_sec() + HEARTBEAT_SEC; }
    }
    return 0;
}
