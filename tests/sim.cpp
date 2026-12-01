// Scripted day for SnapBack's real main loop (source/main.cpp, compiled with
// tests/switch.h). Time is simulated; svcSleepThread advances it.
#include "switch.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
char* fake_heap_start; char* fake_heap_end;
static u64 t_ns = 0;                       // simulated time
static const u64 S = 1000000000ULL;
static bool airpods_available = false;     // out of the case and in range
static bool airpods_connected = false;
static u64  connect_ready_at = 0;          // connection completes 2 s after a request
static bool asleep = false;                // console suspended: the module does not run
struct Ev { u64 at; const char* what; };
static std::vector<Ev> bt_calls;           // every connection request, with time
static u64 END = 0;
static int phase_fail = 0;
static bool preset_tick = false;             // SIM_CLOCK=tick: clock.txt already says tick

static bool screen_on_now();
void mutexInit(Mutex*){} void mutexLock(Mutex*){} void mutexUnlock(Mutex*){}
Result fsInitialize(){return 0;} int fsdevMountSdmc(){return 0;}
static u64 tick_ns = 0;
static bool tick_runs_in_sleep = false;                    // SIM_TICK=run; default: pauses (worst case)
u64 armGetSystemTick(){ return tick_ns / 1000 * 192 / 10; }   // 19.2 MHz
// Service sessions: btm and time are scarce, so track how they are held.
static int  btm_open = 0, btm_opens = 0, setsys_open = 0;
static bool time_open = false; static int time_inits = 0, time_reads_closed = 0;
Result timeInitialize(){ time_open = true; time_inits++; return 0; }
void timeExit(){ time_open = false; }
Result timeGetCurrentTime(TimeType, u64* t){ if (!time_open) time_reads_closed++; *t = 1795000000ULL + t_ns / 1000000000ULL; return 0; }
static void advance(u64 ns);
static int btm_held_while_waiting = 0;
void svcSleepThread(uint64_t ns){ if (btm_open || setsys_open) btm_held_while_waiting++; advance(ns); }
Result btmInitialize(){ btm_open++; btm_opens++; return 0; } void btmExit(){ btm_open--; }
Result btdrvInitialize(){return 0;} void btdrvExit(){}
static const BtdrvAddress POD = {{0xAA,0xBB,0xCC,0xDD,0xEE,0x01}};
static const BtdrvAddress JOYCON = {{0x11,0x22,0x33,0x44,0x55,0x66}};
static bool setsys_fails = false;                          // SIM_SETSYS=fail: exercise the btm fallback
static std::vector<std::string> connected_to;
Result setsysInitialize(){ setsys_open++; return 0; } void setsysExit(){ setsys_open--; }
bool hosversionAtLeast(u8 a, u8, u8){ return a <= 18; }
Result setsysGetBluetoothDevicesSettings(s32* total, SetSysBluetoothDevicesSettings* d, s32){
    if (setsys_fails) return 1;
    d[0] = {}; d[0].addr = JOYCON; strcpy(d[0].name2, "Joy-Con (L)");                 // CoD 0x002508: Peripheral
    d[0].class_of_device = {{0x08,0x25,0x00}};
    d[1] = {}; d[1].addr = POD;    strcpy(d[1].name2, "AirPods");                     // CoD 0x240404: Audio/Video
    d[1].class_of_device = {{0x04,0x04,0x24}};
    *total = 2; return 0; }
Result btmGetDeviceInfo(BtmProfile, BtmDeviceInfoV13* d, s32, s32* total){ d[0].addr = POD; strcpy(d[0].name,"AirPods"); *total = 1; return 0; }
Result btmLegacyGetDeviceInfo(BtmDeviceInfoList*){ return 1; }
Result btmGetDeviceCondition(BtmProfile, BtmConnectedDeviceV13* c, s32, s32* total){
    if (airpods_connected) { c[0].address = POD; *total = 1; } else *total = 0; return 0; }
Result btmLegacyGetDeviceCondition(BtmDeviceCondition*){ return 1; }
Result btdrvOpenAudioConnection(BtdrvAddress a){
    if (memcmp(a.address, POD.address, 6) != 0) connected_to.push_back("other");
    if (asleep) { fprintf(stderr, "FAIL: Bluetooth call while the console sleeps at t=%llus\n", (unsigned long long)(t_ns/S)); phase_fail++; }
    bt_calls.push_back({t_ns, "connect"});
    if (airpods_available) connect_ready_at = t_ns + 2*S;
    return 0; }
Result btdrvTriggerConnection(BtdrvAddress, u16){ return 0; }
Result lblInitialize(){ return 0; }

// Timeline (seconds): what the user does.
struct Step { u64 at; const char* what; };
static const Step script[] = {
    {0,    "boot, handheld, AirPods in their case"},
    {120,  "AirPods taken out (screen on, no wake)"},
    {300,  "user puts console to sleep"},
    {900,  "background wake: screen stays off, 60 s"},
    {960,  "back to sleep"},
    {1800, "user wakes console (power button)"},
    {2100, "AirPods put in case and taken out (no wake)"},
    {2400, "user sleeps console"},
    {2460, "user wakes console"},
    {3000, "end"},
};
static bool screen_on_now(){
    u64 s = t_ns / S;
    if (s >= 300 && s < 1800) return false;          // asleep / background wake: screen off
    if (s >= 2400 && s < 2460) return false;
    return true;
}
Result lblGetBacklightSwitchStatus(LblBacklightSwitchStatus* st){
    if (asleep) { fprintf(stderr, "FAIL: module ran while suspended\n"); phase_fail++; }
    *st = screen_on_now() ? LblBacklightSwitchStatus_Enabled : LblBacklightSwitchStatus_Disabled; return 0; }

static void report();
static void advance(u64 ns){
    u64 target = t_ns + ns;
    while (t_ns < target) {
        u64 step = S/10 < target - t_ns ? S/10 : target - t_ns;
        t_ns += step; if (!asleep || tick_runs_in_sleep) tick_ns += step;
        u64 s = t_ns / S;
        // environment
        airpods_available = (s >= 120 && s < 2100) || s >= 2110;
        if (s >= 2100 && s < 2110) airpods_connected = false;          // into the case
        if (s >= 300 && s < 1800 && !(s >= 900 && s < 960)) asleep = true;   // real sleep: suspended
        else if (s >= 2400 && s < 2460) asleep = true;
        else asleep = false;
        if (asleep) airpods_connected = false;                         // BT audio drops on sleep
        if (connect_ready_at && t_ns >= connect_ready_at) { if (airpods_available && !asleep) airpods_connected = true; connect_ready_at = 0; }
        if (t_ns >= END) { report(); exit(phase_fail ? 1 : 0); }
    }
    // a suspended process does not wake up until the console does
    while (asleep) { t_ns += S; if (tick_runs_in_sleep) tick_ns += S; u64 s = t_ns / S;
        if (!((s >= 300 && s < 1800 && !(s >= 900 && s < 960)) || (s >= 2400 && s < 2460))) asleep = false; }
}
static int calls_between(u64 a, u64 b){ int n=0; for (auto& c: bt_calls) if (c.at >= a*S && c.at < b*S) n++; return n; }
static void check(const char* what, bool ok){ printf("  [%s] %s\n", ok ? "ok" : "FAIL", what); if (!ok) phase_fail++; }
static void report(){
    printf("Connection requests (time s):");
    for (auto& c: bt_calls) printf(" %llu", (unsigned long long)(c.at/S));
    printf("\n");
    check("boot: tries while AirPods are in the case, then stops (<=3 requests, 0-60 s)", calls_between(0,60) <= 3 && calls_between(0,60) >= 1);
    check("no polling: AirPods taken out at 120 s with screen on -> no request 60-300 s", calls_between(60,300) == 0);
    check("sleep: no request while asleep 300-900 s", calls_between(300,900) == 0);
    check("background wake (screen off) 900-960 s: no request", calls_between(900,1800) == 0);
    check("user wake at 1800 s: reconnects within 15 s", calls_between(1800,1815) >= 1);
    check("after connecting: nothing more until next wake (1815-2400 s)", calls_between(1815,2400) == 0);
    check("AirPods back in/out at 2100 s, no wake: no request", calls_between(2100,2400) == 0);
    check("second user wake at 2460 s: reconnects within 15 s", calls_between(2460,2475) >= 1);
    check("connected at the end", airpods_connected);
    int wake_bursts = 0, boot_bursts = 0;
    if (FILE* f = fopen("sdmc:/switch/snapback/log.txt", "r")) { char l[256];
        while (fgets(l, sizeof l, f)) { if (strstr(l, "Reconnect (wake)")) wake_bursts++; if (strstr(l, "Reconnect (boot)")) boot_bursts++; } fclose(f); }
    printf("  bursts: boot=%d wake=%d\n", boot_bursts, wake_bursts);
    check("exactly one burst at boot and one per user wake (2), none extra", boot_bursts == 1 && wake_bursts == 2);
    // v1.5: scarce services
    check("btm never held while waiting/sleeping (opened per query, closed at once)", btm_held_while_waiting == 0 && btm_open == 0);
    check(setsys_fails ? "set:sys failing: btm fallback used for the paired list" : "paired list from set:sys",
          setsys_fails ? btm_opens > 0 : setsys_open == 0);
    check("only audio devices connected (Joy-Con skipped)", connected_to.empty());
    char clk[16] = {};
    if (FILE* f = fopen("sdmc:/switch/snapback/clock.txt", "r")) { fgets(clk, sizeof clk, f); fclose(f); }
    if (preset_tick) {
        check("clock.txt=tick at boot: time service never opened", time_inits == 0);
    } else if (tick_runs_in_sleep) {
        check("tick runs in sleep: calibrated to tick, time service closed", strncmp(clk, "tick", 4) == 0 && !time_open && time_reads_closed == 0);
    } else {
        check("tick stops in sleep: calibrated to wall, time service kept", strncmp(clk, "wall", 4) == 0 && time_open);
    }
}
extern int snap_main(int, char**);
int main(){
    END = 3000 * S;
    const char* e;
    tick_runs_in_sleep = (e = getenv("SIM_TICK")) && !strcmp(e, "run");
    setsys_fails       = (e = getenv("SIM_SETSYS")) && !strcmp(e, "fail");
    preset_tick        = (e = getenv("SIM_CLOCK")) && !strcmp(e, "tick");
    bool nofilter      = (e = getenv("SIM_FILTER")) && !strcmp(e, "none");
    system("rm -rf 'sdmc:' && mkdir -p 'sdmc:/switch/snapback'");
    system(nofilter ? "printf 'mode = wake\\nboot_delay = 18\\n' > 'sdmc:/switch/snapback/config.ini'"
                    : "printf 'address = AA:BB:CC:DD:EE:01\\nmode = wake\\nboot_delay = 18\\n' > 'sdmc:/switch/snapback/config.ini'");
    if (preset_tick) system("echo tick > 'sdmc:/switch/snapback/clock.txt'");
    printf("Scripted day:\n"); for (auto& s: script) printf("  %5llus  %s\n", (unsigned long long)s.at, s.what);
    snap_main(0, nullptr);
    return 1;
}
