// modstatus.h - packaged mod: what FH2VR.dll tells FH2VR.exe (shared memory Local\FH2VR_status_<pid>, made by the launcher before the dll is loaded)
#pragma once
#include <cstdint>
#define FH2VR_VERSION "1.0"
constexpr uint32_t kGameTimeStamp = 0x565501ED, kGameImageSize = 0x3A18000;   // Forza Horizon 2, Xbox One build 1.0.0.64
constexpr uint32_t kModMagic = 0x52563246;
enum ModState : uint32_t { MS_INIT, MS_WAIT_GAME, MS_WRONG_BUILD, MS_REFUSED, MS_WAIT_DRIVE, MS_WAIT_HEADSET, MS_RUN_3D, MS_RUN_FLAT, MS_OFF, MS_FAULT };
enum ModWhy : uint32_t { MW_NONE, MW_NO_RUNTIME, MW_NO_HEADSET, MW_GPU, MW_SESSION };
struct ModStatus { uint32_t magic; volatile uint32_t state, why; };
