/**
 * snapback — Config App (NRO)
 *
 * Launch from the Homebrew Menu to:
 *   1. Scan for paired Bluetooth audio devices
 *   2. Select your headphones
 *   3. Choose reconnect mode (polling / wake on screen-on)
 *   4. If polling: choose interval
 *   5. Write /switch/snapback/config.ini automatically
 *
 * Controls:
 *   D-Pad Up/Down  — move cursor
 *   A              — select / confirm
 *   B              — back / cancel
 *   +              — quit
 */

#include <switch.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <strings.h>
#include <sys/stat.h>

#define CONFIG_PATH "sdmc:/switch/snapback/config.ini"
#define STATUS_PATH "sdmc:/switch/snapback/status.json"
#define RESET_FLAG  "sdmc:/switch/snapback/reset.flag"

// ─── Simple console UI ──────────────────────────────────────────────────────

static void clear() { consoleClear(); }

static void header() {
    printf("\n  SnapBack - Config\n");
    printf("  -----------------------------------\n\n");
}

static void footer() {
    printf("\n  \x1b[90m+ : Quit   B : Back\x1b[0m\n");
}

// ─── Input helper ───────────────────────────────────────────────────────────

static u64 read_buttons_down(PadState* pad) {
    padUpdate(pad);
    return padGetButtonsDown(pad);
}

// ─── Bluetooth helpers ──────────────────────────────────────────────────────

struct AudioDevice {
    BtdrvAddress addr;
    char         name[0xF9];
};

static Result g_scan_rc = 0;  // last result from scan, for diagnostics

// Paired audio devices from set:sys (system settings), as in the sysmodule
// since v1.5: no btm session, which is scarce (credit: masagrator).
static SetSysBluetoothDevicesSettings g_bt_settings[16];

static int scan_paired_audio_setsys(AudioDevice* out, int max_out) {
    Result rc = setsysInitialize();
    if (R_FAILED(rc)) { g_scan_rc = rc; return -1; }
    s32 total = 0;
    rc = setsysGetBluetoothDevicesSettings(&total, g_bt_settings, 16);
    setsysExit();
    g_scan_rc = rc;
    if (R_FAILED(rc)) return -1;
    int count = 0;
    for (s32 i = 0; i < total && i < 16 && count < max_out; i++) {
        const SetSysBluetoothDevicesSettings& d = g_bt_settings[i];
        if ((d.class_of_device.class_of_device[1] & 0x1F) != 0x04) continue;   // Audio/Video only
        out[count].addr = d.addr;
        strncpy(out[count].name, hosversionAtLeast(13,0,0) ? d.name2 : d.name.name, sizeof(out[count].name)-1);
        count++;
    }
    return count;
}

static int scan_paired_audio(AudioDevice* out, int max_out) {
    int n = scan_paired_audio_setsys(out, max_out);
    if (n >= 0) return n;

    // Fallback (set:sys failed): btm, opened only for this scan.
    if (R_FAILED(btmInitialize())) return 0;
    int count = 0;
    const s32 MAX_DEV = 8;
    BtmDeviceInfoV13 devs[MAX_DEV] = {};
    s32 total = 0;
    Result rc = btmGetDeviceInfo(BtmProfile_Audio, devs, MAX_DEV, &total);
    g_scan_rc = rc;
    if (R_SUCCEEDED(rc)) {
        for (s32 i = 0; i < total && i < MAX_DEV && count < max_out; i++) {
            out[count].addr = devs[i].addr;
            strncpy(out[count].name, devs[i].name, sizeof(out[count].name)-1);
            count++;
        }
        btmExit();
        return count;
    }

    BtmDeviceInfoList list = {};
    rc = btmLegacyGetDeviceInfo(&list);
    g_scan_rc = rc;
    if (R_SUCCEEDED(rc)) {
        for (u32 i = 0; i < list.device_count && count < max_out; i++) {
            out[count].addr = list.devices[i].addr;
            snprintf(out[count].name, sizeof(out[count].name), "Device %u (legacy)", i);
            count++;
        }
    }
    btmExit();
    return count;
}

static void addr_to_str(const BtdrvAddress& a, char* buf, size_t sz) {
    snprintf(buf, sz, "%02X:%02X:%02X:%02X:%02X:%02X",
             a.address[0], a.address[1], a.address[2],
             a.address[3], a.address[4], a.address[5]);
}

// ─── Config writer ──────────────────────────────────────────────────────────

struct Config {
    AudioDevice dev;
    bool        wake_mode;       // false = polling, true = wake
    int         polling_interval;
};

static bool write_config(const Config& cfg) {
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/snapback", 0777);

    FILE* f = fopen(CONFIG_PATH, "w");
    if (!f) return false;

    char addr_s[18];
    addr_to_str(cfg.dev.addr, addr_s, sizeof(addr_s));

    fprintf(f, "# snapback - auto-generated\n");
    fprintf(f, "address          = %s\n", addr_s);
    fprintf(f, "name             = %s\n", cfg.dev.name);
    fprintf(f, "mode             = %s\n", cfg.wake_mode ? "wake" : "polling");
    fprintf(f, "polling_interval = %d\n", cfg.polling_interval);
    fprintf(f, "boot_delay       = 18\n");
    fprintf(f, "max_retries      = 0\n");
    fclose(f);
    return true;
}

// ─── Status reader ──────────────────────────────────────────────────────────

struct Status {
    bool   present       = false;
    int    age_sec       = -1;       // seconds since file mtime
    char   mode[16]      = "?";
    char   last_result[24]= "?";
    bool   screen_on     = false;
    bool   bt_open       = false;
    int    attempts_60s  = 0;
    int    successes_60s = 0;
    long long uptime_sec = 0;
};

static const char* json_find_value(const char* buf, const char* key) {
    // Looks for "key": <value>. Returns pointer just past the colon's space.
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char* p = strstr(buf, needle);
    if (!p) return nullptr;
    p = strchr(p, ':');
    if (!p) return nullptr;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static void read_status(Status* s) {
    *s = Status{};
    struct stat st = {};
    if (stat(STATUS_PATH, &st) == 0) {
        s->present = true;
        s->age_sec = (int)(time(nullptr) - st.st_mtime);
    }
    FILE* f = fopen(STATUS_PATH, "r");
    if (!f) return;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf)-1, f);
    fclose(f);
    buf[n] = 0;

    auto str_field = [&](const char* key, char* out, size_t sz) {
        const char* p = json_find_value(buf, key);
        if (!p || *p != '"') return;
        p++;
        size_t i = 0;
        while (*p && *p != '"' && i < sz-1) out[i++] = *p++;
        out[i] = 0;
    };
    auto bool_field = [&](const char* key, bool* out) {
        const char* p = json_find_value(buf, key);
        if (!p) return;
        *out = (strncmp(p, "true", 4) == 0);
    };
    auto int_field = [&](const char* key, int* out) {
        const char* p = json_find_value(buf, key);
        if (p) *out = atoi(p);
    };

    str_field("mode", s->mode, sizeof(s->mode));
    str_field("last_result", s->last_result, sizeof(s->last_result));
    bool_field("screen_on", &s->screen_on);
    bool_field("bt_open",   &s->bt_open);
    int_field("attempts_60s",  &s->attempts_60s);
    int_field("successes_60s", &s->successes_60s);
    const char* p = json_find_value(buf, "uptime_sec");
    if (p) s->uptime_sec = atoll(p);
}

// ─── Existing-config reader ────────────────────────────────────────────────

struct LoadedConfig {
    bool valid       = false;
    char addr_str[18]= "";
    char name[64]    = "";
    bool wake_mode   = true;    // sysmodule default since v1.3
    int  polling_interval = 12;
};

static void trim_line(char* s) {
    int n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' ||
                     s[n-1] == ' '  || s[n-1] == '\t')) s[--n] = 0;
    int i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s+i, strlen(s+i)+1);
}

static LoadedConfig read_existing_config() {
    LoadedConfig c;
    FILE* f = fopen(CONFIG_PATH, "r");
    if (!f) return c;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        trim_line(line);
        if (!line[0] || line[0] == '#' || line[0] == ';') continue;
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char* k = line; trim_line(k);
        char* v = eq+1; trim_line(v);
        if (!strcasecmp(k, "address")) {
            strncpy(c.addr_str, v, sizeof(c.addr_str)-1);
            c.valid = true;
        } else if (!strcasecmp(k, "name")) {
            strncpy(c.name, v, sizeof(c.name)-1);
        } else if (!strcasecmp(k, "mode")) {
            c.wake_mode = (strcasecmp(v, "wake") == 0);
        } else if (!strcasecmp(k, "polling_interval")) {
            c.polling_interval = atoi(v);
        }
    }
    fclose(f);
    return c;
}

static bool parse_mac_str(const char* s, BtdrvAddress& out) {
    unsigned b[6] = {};
    if (sscanf(s, "%02x:%02x:%02x:%02x:%02x:%02x",
               &b[0],&b[1],&b[2],&b[3],&b[4],&b[5]) != 6 &&
        sscanf(s, "%02X:%02X:%02X:%02X:%02X:%02X",
               &b[0],&b[1],&b[2],&b[3],&b[4],&b[5]) != 6) return false;
    for (int i = 0; i < 6; i++) out.address[i] = (u8)b[i];
    return true;
}

static bool write_interval_to_config(const LoadedConfig& c, int new_interval) {
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/snapback", 0777);
    FILE* f = fopen(CONFIG_PATH, "w");
    if (!f) return false;
    fprintf(f, "# snapback - updated by config app\n");
    fprintf(f, "address          = %s\n", c.addr_str);
    fprintf(f, "name             = %s\n", c.name);
    fprintf(f, "mode             = %s\n", c.wake_mode ? "wake" : "polling");
    fprintf(f, "polling_interval = %d\n", new_interval);
    fprintf(f, "boot_delay       = 18\n");
    fprintf(f, "max_retries      = 0\n");
    fclose(f);
    return true;
}

static bool drop_reset_flag() {
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/snapback", 0777);
    FILE* f = fopen(RESET_FLAG, "w");
    if (!f) return false;
    fputs("reset\n", f);
    fclose(f);
    return true;
}

// ─── Screens ────────────────────────────────────────────────────────────────

static void screen_no_devices(PadState* pad) {
    clear(); header();
    printf("  \x1b[33mNo paired Bluetooth audio devices found.\x1b[0m\n\n");
    printf("  Paired-list scan rc: 0x%08X\n\n", g_scan_rc);
    printf("  1. Go to System Settings\n");
    printf("  2. Bluetooth Audio > Pair Device\n");
    printf("  3. Put your AirPods / Beats in pairing mode\n");
    printf("  4. Pair them, then come back here.\n\n");
    printf("  Press any button to exit.\n");
    footer();
    while (appletMainLoop()) {
        if (read_buttons_down(pad)) break;
        consoleUpdate(nullptr);
    }
}

static void screen_success(PadState* pad, const Config& cfg) {
    char addr_s[18];
    addr_to_str(cfg.dev.addr, addr_s, sizeof(addr_s));

    clear(); header();
    printf("  \x1b[32mConfig saved!\x1b[0m\n\n");
    printf("  Device : %s\n", cfg.dev.name[0] ? cfg.dev.name : "(unknown)");
    printf("  Address: %s\n", addr_s);
    printf("  Mode   : %s\n", cfg.wake_mode ? "wake (screen-on trigger)" : "polling");
    if (!cfg.wake_mode)
        printf("  Interval: %ds\n", cfg.polling_interval);
    printf("\n  Reboot to apply.\n\n");
    printf("  Press any button to exit.\n");
    footer();
    while (appletMainLoop()) {
        if (read_buttons_down(pad)) break;
        consoleUpdate(nullptr);
    }
}

static void screen_error(PadState* pad, const char* msg) {
    clear(); header();
    printf("  \x1b[31mError: %s\x1b[0m\n\n", msg);
    printf("  Press any button to exit.\n");
    footer();
    while (appletMainLoop()) {
        if (read_buttons_down(pad)) break;
        consoleUpdate(nullptr);
    }
}

// Live status screen — refreshes every second so the user sees the next
// sysmodule cycle land. "Stuck" is age >= 3 × polling interval; we don't
// know the configured interval here so use a generous 45s threshold.
static void screen_status(PadState* pad) {
    while (appletMainLoop()) {
        u64 kDown = read_buttons_down(pad);
        if (kDown & (HidNpadButton_Plus | HidNpadButton_B)) return;

        Status s;
        read_status(&s);

        clear(); header();
        printf("  Sysmodule status\n\n");
        if (!s.present) {
            printf("  \x1b[33mNo status file yet.\x1b[0m\n");
            printf("  The sysmodule may not be installed or hasn't\n");
            printf("  completed its first cycle.\n");
        } else {
            const char* health;
            if (s.age_sec < 0)        health = "\x1b[33munknown\x1b[0m";
            else if (s.age_sec >= 45) health = "\x1b[31mSTUCK\x1b[0m";
            else                      health = "\x1b[32mrunning\x1b[0m";

            printf("  Health         : %s\n", health);
            printf("  Last update    : %ds ago\n", s.age_sec);
            printf("  Mode           : %s\n", s.mode);
            printf("  Last result    : %s\n", s.last_result);
            printf("  Screen on      : %s\n", s.screen_on ? "yes" : "no");
            printf("  BT services    : %s\n", s.bt_open ? "open" : "closed");
            printf("  Last 60s       : %d attempts, %d ok\n",
                   s.attempts_60s, s.successes_60s);
            printf("  Uptime         : %llds\n", (long long)s.uptime_sec);
        }
        printf("\n  \x1b[90mRefreshing every second.\x1b[0m\n");
        footer();
        consoleUpdate(nullptr);
        svcSleepThread(1'000'000'000ULL);
    }
}

static void screen_reset_confirm(PadState* pad) {
    bool done = false;
    bool ok   = false;
    while (appletMainLoop() && !done) {
        clear(); header();
        printf("  Soft-reset the sysmodule?\n\n");
        printf("  This drops the BT session and clears\n");
        printf("  internal state. The sysmodule will pick up\n");
        printf("  the request on its next cycle.\n\n");
        printf("  \x1b[32mA\x1b[0m: confirm   \x1b[90mB\x1b[0m: cancel\n");
        footer();
        consoleUpdate(nullptr);
        u64 k = read_buttons_down(pad);
        if (k & HidNpadButton_A) { ok = drop_reset_flag(); done = true; }
        else if (k & (HidNpadButton_B | HidNpadButton_Plus)) return;
    }
    clear(); header();
    if (ok) printf("  \x1b[32mReset requested.\x1b[0m\n");
    else    printf("  \x1b[31mFailed to write reset.flag\x1b[0m\n");
    printf("\n  Press any button to continue.\n");
    footer();
    while (appletMainLoop()) {
        if (read_buttons_down(pad)) break;
        consoleUpdate(nullptr);
    }
}

// Returns selected index or -1 if user quit/back
static int screen_list(PadState* pad, const char* title,
                        const char** items, int n) {
    int cursor = 0;
    while (appletMainLoop()) {
        u64 kDown = read_buttons_down(pad);
        if (kDown & HidNpadButton_Plus)  return -1;
        if (kDown & HidNpadButton_B)     return -1;
        if (kDown & HidNpadButton_Up)    { if (cursor > 0)   cursor--; }
        if (kDown & HidNpadButton_Down)  { if (cursor < n-1) cursor++; }
        if (kDown & HidNpadButton_A)     return cursor;

        clear(); header();
        printf("  %s\n\n", title);
        for (int i = 0; i < n; i++) {
            const char* prefix = (i == cursor) ? " \x1b[32m>\x1b[0m " : "   ";
            printf("%s%s\n", prefix, items[i]);
        }
        printf("\n  \x1b[90mD-Pad: navigate   A: confirm\x1b[0m\n");
        footer();
        consoleUpdate(nullptr);
    }
    return -1;
}

// Device selection — shows name + address
static int screen_select_device(PadState* pad, AudioDevice* devs, int n) {
    int cursor = 0;
    while (appletMainLoop()) {
        u64 kDown = read_buttons_down(pad);
        if (kDown & HidNpadButton_Plus)  return -1;
        if (kDown & HidNpadButton_B)     return -1;
        if (kDown & HidNpadButton_Up)    { if (cursor > 0)   cursor--; }
        if (kDown & HidNpadButton_Down)  { if (cursor < n-1) cursor++; }
        if (kDown & HidNpadButton_A)     return cursor;

        clear(); header();
        printf("  Select device to auto-reconnect:\n\n");
        for (int i = 0; i < n; i++) {
            char addr_s[18];
            addr_to_str(devs[i].addr, addr_s, sizeof(addr_s));
            const char* prefix = (i == cursor) ? " \x1b[32m>\x1b[0m " : "   ";
            printf("%s%-36s  %s\n", prefix,
                   devs[i].name[0] ? devs[i].name : "(unnamed device)", addr_s);
        }
        printf("\n  \x1b[90mD-Pad: navigate   A: confirm\x1b[0m\n");
        footer();
        consoleUpdate(nullptr);
    }
    return -1;
}

// ─── Existing-device flow (no scan needed) ─────────────────────────────────

static void flow_change_interval(PadState* pad, LoadedConfig& cur) {
    const char* intervals[] = {
        " 5 seconds",
        "10 seconds",
        "15 seconds",
        "30 seconds",
        "60 seconds"
    };
    static const int values[] = { 5, 10, 15, 30, 60 };
    int idx = screen_list(pad, "Select polling interval:", intervals, 5);
    if (idx < 0) return;
    cur.polling_interval = values[idx];
    bool ok = write_interval_to_config(cur, values[idx]);
    clear(); header();
    if (ok) printf("  \x1b[32mInterval saved (%ds).\x1b[0m\n", values[idx]);
    else    printf("  \x1b[31mCould not write config.ini\x1b[0m\n");
    printf("\n  Press any button to continue.\n");
    footer();
    while (appletMainLoop()) { if (read_buttons_down(pad)) break; consoleUpdate(nullptr); }
}

static void flow_change_mode(PadState* pad, LoadedConfig& cur) {
    const char* modes[] = {
        "Wake     (reconnect on boot and wake only - saves battery)",
        "Polling  (also retry every N seconds while awake)",
    };
    int m = screen_list(pad, "Select mode:", modes, 2);
    if (m < 0) return;
    cur.wake_mode = (m == 0);
    bool ok = write_interval_to_config(cur, cur.polling_interval);
    clear(); header();
    if (ok) printf("  \x1b[32mMode saved: %s.\x1b[0m\n  Applied within 15 seconds, no reboot needed.\n", cur.wake_mode ? "wake" : "polling");
    else    printf("  \x1b[31mCould not write config.ini\x1b[0m\n");
    printf("\n  Press any button to continue.\n");
    footer();
    while (appletMainLoop()) { if (read_buttons_down(pad)) break; consoleUpdate(nullptr); }
}

static void flow_disconnect(PadState* pad, const LoadedConfig& cur) {
    clear(); header();
    printf("  Disconnecting %s ...\n", cur.name[0] ? cur.name : cur.addr_str);
    consoleUpdate(nullptr);

    BtdrvAddress addr = {};
    if (!parse_mac_str(cur.addr_str, addr)) {
        screen_error(pad, "Bad address in config.ini");
        return;
    }

    bool btdrv_ok = R_SUCCEEDED(btdrvInitialize());
    Result rc = btdrv_ok ? btdrvCloseAudioConnection(addr) : -1;
    if (btdrv_ok) btdrvExit();

    clear(); header();
    if (R_SUCCEEDED(rc)) {
        printf("  \x1b[32mDisconnected.\x1b[0m\n");
        printf("  It reconnects on the next wake (or next poll in polling mode).\n");
    } else {
        printf("  \x1b[31mDisconnect failed: 0x%08X\x1b[0m\n", rc);
    }
    printf("\n  Press any button to continue.\n");
    footer();
    while (appletMainLoop()) { if (read_buttons_down(pad)) break; consoleUpdate(nullptr); }
}

static int screen_configured_menu(PadState* pad, const LoadedConfig& cur) {
    const char* items[] = {
        "Change mode (wake / polling)",
        "Change polling interval",
        "Disconnect now",
        "Rescan paired devices",
        "Back",
    };
    const int n = 5;
    int cursor = 0;
    while (appletMainLoop()) {
        u64 k = read_buttons_down(pad);
        if (k & (HidNpadButton_Plus | HidNpadButton_B)) return -1;
        if (k & HidNpadButton_Up)   { if (cursor > 0)   cursor--; }
        if (k & HidNpadButton_Down) { if (cursor < n-1) cursor++; }
        if (k & HidNpadButton_A)    return cursor;

        clear(); header();
        printf("  Current configuration\n\n");
        printf("  Device  : %s\n", cur.name[0] ? cur.name : "(unnamed)");
        printf("  Address : %s\n", cur.addr_str);
        printf("  Mode    : %s\n", cur.wake_mode ? "wake" : "polling");
        if (!cur.wake_mode) printf("  Interval: %ds\n", cur.polling_interval);
        printf("\n");
        for (int i = 0; i < n; i++) {
            const char* prefix = (i == cursor) ? " \x1b[32m>\x1b[0m " : "   ";
            printf("%s%s\n", prefix, items[i]);
        }
        printf("\n  \x1b[90mD-Pad: navigate   A: select   B: back\x1b[0m\n");
        consoleUpdate(nullptr);
    }
    return -1;
}

// ─── Configure flow (BT init + device select + write config) ───────────────

static void flow_rescan(PadState* pad);

static void flow_configure(PadState* pad) {
    LoadedConfig cur = read_existing_config();
    if (!cur.valid) {
        flow_rescan(pad);
        return;
    }

    while (true) {
        int c = screen_configured_menu(pad, cur);
        if (c == 0)      flow_change_mode(pad, cur);
        else if (c == 1) flow_change_interval(pad, cur);
        else if (c == 2) flow_disconnect(pad, cur);
        else if (c == 3) { flow_rescan(pad); cur = read_existing_config(); }
        else             return;
    }
}

static void flow_rescan(PadState* pad) {
    clear(); header();
    printf("  Initialising Bluetooth...\n");
    consoleUpdate(nullptr);

    {
        AudioDevice devs[8] = {};
        int n = 0;

        // Retry a few times in case the services are briefly busy.
        for (int try_ = 0; try_ < 5 && n == 0; try_++) {
            if (try_ > 0) {
                clear(); header();
                printf("  Scanning... (attempt %d/5)\n", try_ + 1);
                consoleUpdate(nullptr);
                svcSleepThread(3'000'000'000ULL);
            }
            n = scan_paired_audio(devs, 8);
        }

        if (n == 0) {
            screen_no_devices(pad);
            goto cleanup;
        }

        int dev_idx = screen_select_device(pad, devs, n);
        if (dev_idx < 0) goto cleanup;

        Config cfg = {};
        cfg.dev              = devs[dev_idx];
        cfg.wake_mode        = true;
        cfg.polling_interval = 12;

        {
            const char* modes[] = {
                "Wake     (reconnect on boot and wake only - saves battery)",
                "Polling  (also retry every N seconds while awake)",
            };
            int m_idx = screen_list(pad, "Select mode:", modes, 2);
            if (m_idx < 0) goto cleanup;
            cfg.wake_mode = (m_idx == 0);
        }

        if (!cfg.wake_mode) {
            const char* intervals[] = {
                " 5 seconds",
                "10 seconds",
                "15 seconds",
                "30 seconds",
                "60 seconds"
            };
            static const int interval_values[] = { 5, 10, 15, 30, 60 };
            int iv_idx = screen_list(pad, "Select polling interval:", intervals, 5);
            if (iv_idx < 0) goto cleanup;
            cfg.polling_interval = interval_values[iv_idx];
        }

        if (write_config(cfg))
            screen_success(pad, cfg);
        else
            screen_error(pad, "Could not write config.ini");
    }

cleanup:
    return;
}

// ─── Main menu ─────────────────────────────────────────────────────────────

static int screen_main_menu(PadState* pad) {
    const char* items[] = {
        "Configure",
        "Status",
        "Reset module",
        "Exit",
    };
    const int n = 4;
    int cursor = 0;
    while (appletMainLoop()) {
        u64 kDown = read_buttons_down(pad);
        if (kDown & HidNpadButton_Plus)  return n - 1; // map + to Exit
        if (kDown & HidNpadButton_Up)    { if (cursor > 0)   cursor--; }
        if (kDown & HidNpadButton_Down)  { if (cursor < n-1) cursor++; }
        if (kDown & HidNpadButton_A)     return cursor;

        clear(); header();
        printf("  Main menu\n\n");
        for (int i = 0; i < n; i++) {
            const char* prefix = (i == cursor) ? " \x1b[32m>\x1b[0m " : "   ";
            printf("%s%s\n", prefix, items[i]);
        }
        printf("\n  \x1b[90mD-Pad: navigate   A: select   +: quit\x1b[0m\n");
        consoleUpdate(nullptr);
    }
    return n - 1;
}

// ─── Entry point ────────────────────────────────────────────────────────────

int main(int, char**) {
    consoleInit(nullptr);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    fsInitialize();
    fsdevMountSdmc();

    while (appletMainLoop()) {
        int choice = screen_main_menu(&pad);
        if (choice == 0)      flow_configure(&pad);
        else if (choice == 1) screen_status(&pad);
        else if (choice == 2) screen_reset_confirm(&pad);
        else                  break; // Exit
    }

    consoleExit(nullptr);
    fsdevUnmountAll();
    fsExit();
    return 0;
}