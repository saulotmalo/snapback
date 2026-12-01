// Host stub of the libnx API used by source/main.cpp, driven by a scripted
// timeline (tests/sim.cpp). Lets the module's real logic run on a PC.
#pragma once
#include <cstdint>
#include <cstddef>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int32_t s32;
typedef u32 Result;
#define R_FAILED(r) ((r) != 0)
#define R_SUCCEEDED(r) ((r) == 0)
enum { AppletType_None = -2 };
struct Mutex { int x; };
void mutexInit(Mutex*); void mutexLock(Mutex*); void mutexUnlock(Mutex*);
Result fsInitialize(); int fsdevMountSdmc();
u64 armGetSystemTick(); void svcSleepThread(uint64_t ns);
struct BtdrvAddress { u8 address[6]; };
enum BtmProfile { BtmProfile_Audio = 1 };
struct BtmDeviceInfoV13 { BtdrvAddress addr; char name[32]; };
struct BtmDeviceInfoList { u32 device_count; struct { BtdrvAddress addr; } devices[8]; };
struct BtmConnectedDeviceV13 { BtdrvAddress address; };
struct BtmDeviceCondition { struct { u32 connected_count; struct { BtdrvAddress address; } devices[8]; } v900; };
Result btmInitialize(); void btmExit(); Result btdrvInitialize(); void btdrvExit();
Result btmGetDeviceInfo(BtmProfile, BtmDeviceInfoV13*, s32, s32*);
Result btmLegacyGetDeviceInfo(BtmDeviceInfoList*);
Result btmGetDeviceCondition(BtmProfile, BtmConnectedDeviceV13*, s32, s32*);
Result btmLegacyGetDeviceCondition(BtmDeviceCondition*);
Result btdrvOpenAudioConnection(BtdrvAddress);
Result btdrvTriggerConnection(BtdrvAddress, u16);
enum LblBacklightSwitchStatus { LblBacklightSwitchStatus_Disabled=0, LblBacklightSwitchStatus_Enabled=1, LblBacklightSwitchStatus_Enabling=2, LblBacklightSwitchStatus_Disabling=3 };
Result lblInitialize(); Result lblGetBacklightSwitchStatus(LblBacklightSwitchStatus*);
enum TimeType { TimeType_Default = 0 };
Result timeInitialize(); void timeExit(); Result timeGetCurrentTime(TimeType, u64*);
struct BtmClassOfDevice { u8 class_of_device[3]; };
struct BtmBdName { char name[0x20]; };
struct SetSysBluetoothDevicesSettings { BtdrvAddress addr; BtmBdName name; BtmClassOfDevice class_of_device; char name2[0xF9]; };
Result setsysInitialize(); void setsysExit();
Result setsysGetBluetoothDevicesSettings(s32*, SetSysBluetoothDevicesSettings*, s32);
bool hosversionAtLeast(u8, u8, u8);
