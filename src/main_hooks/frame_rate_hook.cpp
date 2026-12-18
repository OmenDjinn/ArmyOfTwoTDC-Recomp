// frame_rate_hook.cpp - optional 60 FPS for AO4.Main (ao2dc_frame_rate).
//
// The game paces itself rather than relying on the swap interval. Three things hold it at 30:
//
// 1. Frame calibration, sub_82EE7220. While the game starts it times frames of "counter + 2" and
//    keeps the measurement only when it is close to the expected frame time at 0x84076CC0
//    (double, 1/30). The result goes to 0x84076CD0 (frame time, the wait target of pacer mode 2)
//    and 0x84076CC8 (its inverse, mode 2's tick rate).
// 2. Pacer construction, sub_82EED050. Each pacer is built with a fixed rate (30) from which it
//    derives pacer+48 (rate), pacer+432 (the duration of one tick, which tick-driven systems such
//    as movement and menus advance by), pacer+440 and a tick history.
// 3. The pacer settings object (pacer+44): a base rate at +32 (30) and a cap at +36 (200), read by
//    the pacer itself, sub_82EED220.
// 4. The D3D flip interval: each flip is queued by sub_82CB85A0 for "previous flip + interval"
//    vblanks, with the interval packed into its argument from the device's presentation interval
//    (2 = every second 60 Hz vblank).
//
// With ao2dc_frame_rate above 30, the calibration times "counter + 1" against 1/rate, the pacers
// are built at that rate and the base rate and cap are set to it, so the game derives consistent
// timing for the new rate, and flips go out on every vblank. Tested at 60 at the start of the game (normal game speed, sprint, the
// partner's breach, menus). 0 (the default) leaves the game untouched.
//
// Frame rate above the simulation rate (ao2dc_fps_target, base game only), the way the first Army
// of Two's Windows port does it: the simulation steps at a fixed rate (ao2dc_frame_rate: 30, or 60
// with the hooks above) and the frames in between are drawn with the drawn state interpolated.
// Frostbite already has this path; the console build just never selects it:
// - Pacer mode 4 (sub_82EED220 at 0x82EED490): the frame waits only for MaxVariableFps (settings
//   +36), and the steps come from the wall clock at the pacer's rate, 0..ClampTicks (+40) a frame.
//   Frame (sub_82CD6888) picks it only in a level and only without ClientSettings.VsyncEnable
//   (0x82CD6974-0x82CD6A2C); the console data has VsyncEnable on, so the game runs mode 2, the
//   vblank-calibrated one. Ao2dcPacerMode forces mode 4 in a level; menus keep the game's mode.
// - GameTimeSettings.ForceSinglePlayerFixedTick (+58, written 1 on every level load at
//   0x82F59F0C) turns any frame into exactly one step of 1/rate: cleared while in mode 4. The
//   settings object is shared with the second pacer (engine+916, mode 3), which then also takes its
//   time and steps from the clock, as on PC.
// - ClientSettings.VisualFrameInterpolation (+0xA2): the sim host (sub_82F72A80) then keeps the
//   time not yet stepped and turns it into alpha (0x82F731C8-0x82F732F8), runs the
//   FrameInterpolation update pass on frames without a step (sub_82F3E178) and the Ant animation
//   samples characters at the step time + alpha * step. Set while in mode 4.
// - Flips go out at once (interval 0) instead of on the next 60 Hz vblank.
//
// Compiled into the AO4_Main module target (see CMakeLists.txt); the hooks are declared by codegen
// from the [[midasm_hook]] entries in config/ao4_main_functions.toml.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>

#include "ao2dc_pch.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

REXCVAR_DEFINE_INT32(ao2dc_frame_rate, 0, "Game",
                     "AO2DC: frame rate for the game's own frame pacer (0 = the game's normal 30; "
                     "60 = experimental 60 FPS). Needs a restart")
    .range(0, 120);

REXCVAR_DEFINE_INT32(ao2dc_fps_target, 0, "Game",
                     "AO2DC: frame-rate cap for drawn frames (e.g. 120, 144, 240). Above the "
                     "simulation rate (ao2dc_frame_rate: 30, or 60) the game steps its simulation at "
                     "that rate in levels and draws the frames in between with the engine's own frame "
                     "interpolation; menus keep one frame per step. 0 = off (base game only). Needs a "
                     "restart")
    .range(0, 240);

REXCVAR_DEFINE_INT32(ao2dc_clamp_ticks, 0, "Game",
                     "AO2DC: with ao2dc_fps_target, at most this many simulation steps per drawn "
                     "frame (the game catches up after a slow frame up to this; beyond it, slow "
                     "motion). 0 = rate / 15, i.e. real-time speed down to 15 FPS")
    .range(0, 16);

REXCVAR_DEFINE_BOOL(ao2dc_fps_smoothing, true, "Game",
                    "AO2DC: with ao2dc_fps_target, smooth the frame time the drawn frames are timed "
                    "by (camera, animation, effects), so motion stays even when frames start at "
                    "uneven intervals (the GPU limits the frame rate); its sum stays real time");

REXCVAR_DEFINE_BOOL(ao2dc_fps_stats, false, "Game",
                    "AO2DC: once a second, log drawn frames, simulation steps, frames without a "
                    "step and the interpolation fraction (diagnostic)");

namespace {

// double, 1/30: calibration reference. Title Update 1 (0.0.1.11) moved .data by +0x10000.
#if AO2DC_TITLE_UPDATE
constexpr uint32_t kExpectedFrameTime = 0x84086CC0u;
#else
constexpr uint32_t kExpectedFrameTime = 0x84076CC0u;
#endif

bool Active() {
  return REXCVAR_GET(ao2dc_frame_rate) > 30;
}

float LoadFloat(uint8_t* p) {
  uint32_t bits = rex::memory::load_and_swap<uint32_t>(p);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

void StoreFloat(uint8_t* p, float f) {
  uint32_t bits;
  std::memcpy(&bits, &f, 4);
  rex::memory::store_and_swap<uint32_t>(p, bits);
}

double LoadDouble(uint8_t* p) {
  uint64_t bits = rex::memory::load_and_swap<uint64_t>(p);
  double d;
  std::memcpy(&d, &bits, 8);
  return d;
}

// Stores into the image's read-only data: lift the host page protection for this one store.
void StoreDoubleReadOnly(uint8_t* p, double d) {
  uint64_t bits;
  std::memcpy(&bits, &d, 8);
  DWORD old_protect = 0;
  if (VirtualProtect(p, 8, PAGE_READWRITE, &old_protect)) {
    rex::memory::store_and_swap<uint64_t>(p, bits);
    VirtualProtect(p, 8, old_protect, &old_protect);
  }
}

void StoreDouble(uint8_t* p, double d) {
  uint64_t bits;
  std::memcpy(&bits, &d, 8);
  rex::memory::store_and_swap<uint64_t>(p, bits);
}

uint32_t Load32(uint32_t guest_address) {
  return rex::memory::load_and_swap<uint32_t>(
      rex::Runtime::instance()->memory()->TranslateVirtual(guest_address));
}

// ---- Decoupled frame rate (ao2dc_fps_target) -------------------------------------------------
//
// Base game addresses (not mapped for Title Update 1).
#if AO2DC_TITLE_UPDATE
constexpr bool kDecoupleSupported = false;
constexpr uint32_t kClientSettingsCache = 0;
#else
constexpr bool kDecoupleSupported = true;
constexpr uint32_t kClientSettingsCache = 0x840BF59Cu;  // ClientSettings*, filled by Frame
#endif
// GameTimeSettings (the pacer settings object, pacer+44; field table at 0x842E9008).
constexpr uint32_t kGtMaxSimFps = 32;         // float, 30
constexpr uint32_t kGtMaxVariableFps = 36;    // float, 200: the frame cap of pacer mode 4
constexpr uint32_t kGtClampTicks = 40;        // int32, 2: most steps per frame
constexpr uint32_t kGtTimeScale = 52;         // float, 1
constexpr uint32_t kGtFixedTick = 58;         // bool ForceSinglePlayerFixedTick
constexpr uint32_t kGtVariableSimTick = 60;   // bool VariableSimTickTimeEnable
// ClientSettings (0xA8 bytes; field table at 0x842EFB68).
constexpr uint32_t kCsVsyncEnable = 0xA1;
constexpr uint32_t kCsVisualFrameInterpolation = 0xA2;
// Pacer (sub_82EED050 constructor).
constexpr uint32_t kPacerMode = 40;
constexpr uint32_t kPacerRate = 48;           // uint32 steps per second
constexpr uint32_t kPacerCounter = 52;        // step counter after this frame
constexpr uint32_t kPacerPrevCounter = 56;
constexpr uint32_t kPacerModeFourFloor = 656; // double, 1/(4*rate): mode 4's shortest frame
constexpr uint32_t kPacerElapsed = 80;        // double: this frame's time, scaled
// Engine object of Frame (r31 in sub_82CD6888).
constexpr uint32_t kEngineClient = 896;
constexpr uint32_t kEngineSim = 900;
constexpr uint32_t kEngineMainPacer = 912;
constexpr uint32_t kSimLeftover = 592;        // float: time not yet stepped (alpha * step)
constexpr uint32_t kModeVariable = 4;

std::atomic<uint32_t> g_engine{0};
std::atomic<uint32_t> g_main_pacer{0};
// The main pacer runs mode 4 under ao2dc_fps_target this frame (read by the flip hook, which
// runs on the render side).
std::atomic<bool> g_decoupled{false};

// Game values put back when the main pacer leaves mode 4 (menus, loading).
struct Saved {
  bool fixed_tick_cleared = false;
  bool vfi_set = false;
  uint8_t vfi = 0;
  bool clamp_set = false;
  int32_t clamp = 0;
  bool cap_set = false;
  float cap = 0;
};
Saved g_saved;  // touched only on the main thread (Frame and its pacer tick)

int32_t SimRate() {
  const int32_t rate = REXCVAR_GET(ao2dc_frame_rate);
  return rate > 30 ? rate : 30;
}

bool DecoupleEnabled() {
  if (!kDecoupleSupported) {
    static std::atomic<bool> warned{false};
    if (REXCVAR_GET(ao2dc_fps_target) > 0 && !warned.exchange(true))
      REXLOG_WARN("Frame rate: ao2dc_fps_target needs the base game; ignored with Title Update 1");
    return false;
  }
  return REXCVAR_GET(ao2dc_fps_target) > SimRate();
}

int32_t ClampTicksFor(int32_t rate) {
  const int32_t forced = REXCVAR_GET(ao2dc_clamp_ticks);
  if (forced > 0)
    return forced;
  return std::max<int32_t>(2, (rate + 14) / 15);
}

// ao2dc_fps_smoothing (Ao2dcFrameTimeSmoothing). When the GPU limits the frame rate, frames start
// whenever it lets the previous ones go, which alternates short and long (measured 15.3 / 17.5 ms at
// 61 FPS), while the GPU itself finishes them at an even pace. Each frame's content (the camera, the
// characters, effects) is placed at its start time, so on screen the motion advances unevenly. The
// frame time the main pacer hands the game (pacer+80) is smoothed instead: it follows the average
// frame time, plus a tenth of the distance between the summed real and smoothed times, so over
// time it adds up to real time (game speed is unchanged; the steps come from the clock anyway).
// The sim host clamps the time it interpolates with to the current step, so the visual time can
// never drift away from the simulation. Main thread.
struct FrameTimeSmoothing {
  bool active = false;
  double average = 0;    // seconds per frame
  double real = 0;       // summed real frame time since active
  double smoothed = 0;   // summed smoothed frame time since active
};
FrameTimeSmoothing g_frame_time;

// Statistics (ao2dc_fps_stats), main thread only.
struct Stats {
  std::chrono::steady_clock::time_point start, last_frame;
  bool started = false;
  uint32_t frames = 0, steps = 0, zero_step_frames = 0, mode_mask = 0;
  double frame_max_ms = 0, alpha_sum = 0, alpha_min = 1, alpha_max = 0;
  uint32_t alpha_samples = 0;
};
Stats g_stats;

void LogSettingsOnce(uint8_t* settings, uint32_t engine) {
  static std::atomic<bool> logged{false};
  if (logged.exchange(true))
    return;
  auto* memory = rex::Runtime::instance()->memory();
  const uint32_t client_settings = Load32(kClientSettingsCache);
  int vsync = -1, vfi = -1;
  if (client_settings) {
    uint8_t* cs = memory->TranslateVirtual(client_settings);
    vsync = cs[kCsVsyncEnable];
    vfi = cs[kCsVisualFrameInterpolation];
  }
  REXLOG_INFO("Frame rate: game settings before ao2dc_fps_target: GameTimeSettings MaxSimFps {} "
              "MaxVariableFps {} ClampTicks {} TimeScale {} ForceSinglePlayerFixedTick {} "
              "VariableSimTickTimeEnable {}; ClientSettings 0x{:08X} VsyncEnable {} "
              "VisualFrameInterpolation {}; engine+880 {}",
              LoadFloat(settings + kGtMaxSimFps), LoadFloat(settings + kGtMaxVariableFps),
              int32_t(rex::memory::load_and_swap<uint32_t>(settings + kGtClampTicks)),
              LoadFloat(settings + kGtTimeScale), settings[kGtFixedTick],
              settings[kGtVariableSimTick], client_settings, vsync, vfi,
              engine ? int(memory->TranslateVirtual(engine)[880]) : -1);
}

// Main pacer tick (Ao2dcFramePacer, r3 == the main pacer): settings for this frame's mode, and
// the statistics of the previous frame.
void DecouplePacer(uint32_t pacer_address, uint32_t settings_address) {
  auto* memory = rex::Runtime::instance()->memory();
  uint8_t* pacer = memory->TranslateVirtual(pacer_address);
  uint8_t* settings = memory->TranslateVirtual(settings_address);
  const uint32_t mode = rex::memory::load_and_swap<uint32_t>(pacer + kPacerMode);
  const uint32_t engine = g_engine.load(std::memory_order_relaxed);
  LogSettingsOnce(settings, engine);

  if (REXCVAR_GET(ao2dc_fps_stats)) {
    // The counters still hold the previous frame's result here (the tick updates them later).
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    Stats& st = g_stats;
    if (!st.started) {
      st = {};
      st.start = st.last_frame = now;
      st.started = true;
    } else {
      const uint32_t steps = rex::memory::load_and_swap<uint32_t>(pacer + kPacerCounter) -
                             rex::memory::load_and_swap<uint32_t>(pacer + kPacerPrevCounter);
      st.frames++;
      st.steps += steps < 64 ? steps : 0;
      st.zero_step_frames += steps == 0;
      st.mode_mask |= 1u << (mode & 7);
      st.frame_max_ms = std::max(
          st.frame_max_ms, std::chrono::duration<double, std::milli>(now - st.last_frame).count());
      st.last_frame = now;
      if (engine) {
        const uint32_t sim = Load32(engine + kEngineSim);
        const uint32_t rate = rex::memory::load_and_swap<uint32_t>(pacer + kPacerRate);
        if (sim && rate) {
          const double alpha = LoadFloat(memory->TranslateVirtual(sim + kSimLeftover)) * rate;
          st.alpha_sum += alpha;
          st.alpha_min = std::min(st.alpha_min, alpha);
          st.alpha_max = std::max(st.alpha_max, alpha);
          st.alpha_samples++;
        }
      }
      const double wall = std::chrono::duration<double>(now - st.start).count();
      if (wall >= 1.0) {
        const uint32_t rate = rex::memory::load_and_swap<uint32_t>(pacer + kPacerRate);
        const uint32_t client_settings = Load32(kClientSettingsCache);
        REXLOG_INFO(
            "Decouple: modes 0x{:02X}, {:.1f} frames/s (max {:.1f} ms), {:.1f} steps/s at rate {} "
            "(game speed x{:.3f}), {} frames without a step, alpha avg {:.2f} min {:.2f} max "
            "{:.2f}; MaxVariableFps {} ClampTicks {} FixedTick {} VFI {}",
            st.mode_mask, st.frames / wall, st.frame_max_ms, st.steps / wall, rate,
            rate ? st.steps / wall / rate : 0.0, st.zero_step_frames,
            st.alpha_samples ? st.alpha_sum / st.alpha_samples : 0.0,
            st.alpha_samples ? st.alpha_min : 0.0, st.alpha_samples ? st.alpha_max : 0.0,
            LoadFloat(settings + kGtMaxVariableFps),
            int32_t(rex::memory::load_and_swap<uint32_t>(settings + kGtClampTicks)),
            settings[kGtFixedTick],
            client_settings
                ? int(memory->TranslateVirtual(client_settings)[kCsVisualFrameInterpolation])
                : -1);
        st = {};
        st.start = st.last_frame = now;
        st.started = true;
      }
    }
  }

  const uint32_t client_settings = Load32(kClientSettingsCache);
  uint8_t* cs = client_settings ? memory->TranslateVirtual(client_settings) : nullptr;
  if (mode == kModeVariable) {
    // Steps from the wall clock, frames up to the target, the in-between time interpolated.
    const int32_t target = REXCVAR_GET(ao2dc_fps_target);
    const uint32_t rate = rex::memory::load_and_swap<uint32_t>(pacer + kPacerRate);
    const int32_t clamp = ClampTicksFor(int32_t(rate ? rate : 30));
    if (settings[kGtFixedTick]) {
      settings[kGtFixedTick] = 0;
      g_saved.fixed_tick_cleared = true;
    }
    if (!g_saved.cap_set) {
      g_saved.cap = LoadFloat(settings + kGtMaxVariableFps);
      g_saved.cap_set = true;
    }
    StoreFloat(settings + kGtMaxVariableFps, float(target));
    if (!g_saved.clamp_set) {
      g_saved.clamp = int32_t(rex::memory::load_and_swap<uint32_t>(settings + kGtClampTicks));
      g_saved.clamp_set = true;
    }
    rex::memory::store_and_swap<uint32_t>(settings + kGtClampTicks, uint32_t(clamp));
    // Mode 4 never draws faster than its floor, 1/(4*rate): lower it for higher targets.
    const double floor = 1.0 / double(target);
    if (LoadDouble(pacer + kPacerModeFourFloor) > floor)
      StoreDouble(pacer + kPacerModeFourFloor, floor);
    if (cs) {
      if (!g_saved.vfi_set) {
        g_saved.vfi = cs[kCsVisualFrameInterpolation];
        g_saved.vfi_set = true;
      }
      cs[kCsVisualFrameInterpolation] = 1;
    }
    if (!g_decoupled.exchange(true, std::memory_order_relaxed))
      REXLOG_INFO("Frame rate: decoupled - simulation {} steps/s, frames up to {} FPS, at most {} "
                  "steps a frame", rate, target, clamp);
  } else {
    // Menus and loading: the game's own pacing, with the game's settings back.
    if (g_saved.fixed_tick_cleared) {
      settings[kGtFixedTick] = 1;
      g_saved.fixed_tick_cleared = false;
    }
    if (g_saved.cap_set) {
      StoreFloat(settings + kGtMaxVariableFps, g_saved.cap);
      g_saved.cap_set = false;
    }
    if (g_saved.clamp_set) {
      rex::memory::store_and_swap<uint32_t>(settings + kGtClampTicks, uint32_t(g_saved.clamp));
      g_saved.clamp_set = false;
    }
    if (cs && g_saved.vfi_set) {
      cs[kCsVisualFrameInterpolation] = g_saved.vfi;
      g_saved.vfi_set = false;
    }
    g_frame_time = {};
    if (g_decoupled.exchange(false, std::memory_order_relaxed))
      REXLOG_INFO("Frame rate: coupled (pacer mode {})", mode);
  }
}

}  // namespace

// For camera_interp_hook.cpp: whether this frame is drawn decoupled (main pacer in mode 4 under
// ao2dc_fps_target), and the main pacer (+48 rate, +52 step counter).
bool Ao2dcDecoupledFrame() {
  return g_decoupled.load(std::memory_order_relaxed);
}
uint32_t Ao2dcMainPacerAddress() {
  return g_main_pacer.load(std::memory_order_relaxed);
}

// sub_82EED220 at 0x82EED238, right after `lwz r29,44(r3)`: r3 = pacer, r29 = its settings.
// Runs every frame for each pacer, before the pacer reads its settings or calibrates.
void Ao2dcFramePacer(PPCRegister& r3, PPCRegister& r29) {
  static std::atomic<bool> reported{false};
  if (!reported.exchange(true))
    REXLOG_INFO("Frame rate: ao2dc_frame_rate = {}, ao2dc_fps_target = {}",
                REXCVAR_GET(ao2dc_frame_rate), REXCVAR_GET(ao2dc_fps_target));
  const bool decouple = DecoupleEnabled();
  if (decouple && r3.u32 && r29.u32 && r3.u32 == g_main_pacer.load(std::memory_order_relaxed))
    DecouplePacer(r3.u32, r29.u32);
  if (!r3.u32 || !r29.u32 || !Active())
    return;
  auto* memory = rex::Runtime::instance()->memory();
  const int32_t target = REXCVAR_GET(ao2dc_frame_rate);

  // Calibration reference: 1/target instead of 1/30 (see Ao2dcCalibrationStep).
  uint8_t* expected = memory->TranslateVirtual(kExpectedFrameTime);
  const double want_expected = 1.0 / double(target);
  const double current = LoadDouble(expected);
  // Never write unless the address holds the reference (1/30) or our own value: a build whose
  // address does not match the game version must leave the game untouched.
  if (std::fabs(current - 1.0 / 30.0) > 1e-9 && std::fabs(current - want_expected) > 1e-9) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true))
      REXLOG_WARN("Frame rate: 0x{:08X} holds {} instead of 1/30; 60 FPS calibration skipped "
                  "(game version does not match this build)", kExpectedFrameTime, current);
    return;
  }
  if (std::fabs(current - want_expected) > 1e-9) {
    StoreDoubleReadOnly(expected, want_expected);
    REXLOG_INFO("Frame rate {}: calibration expects {:.6f} s", target, want_expected);
  }

  // Base rate and cap of the pacer settings. With ao2dc_fps_target the cap (MaxVariableFps, read
  // only by pacer mode 4) belongs to DecouplePacer.
  uint8_t* settings = memory->TranslateVirtual(r29.u32);
  const float rate = float(target);
  if (LoadFloat(settings + 32) > 0.0f && LoadFloat(settings + 32) != rate)
    StoreFloat(settings + 32, rate);
  if (!decouple && LoadFloat(settings + 36) > 0.0f && LoadFloat(settings + 36) != rate)
    StoreFloat(settings + 36, rate);
}

// sub_82CD6888 (Frame) at 0x82CD6A28, before `lwz r3,912(r31)` / `bl 0x82ee73d8` (SetMode of the
// main pacer): r4 = the mode Frame chose (2 with ClientSettings.VsyncEnable, else 4 in a level with
// VisualFrameInterpolation or VariableSimTickTimeEnable, else 0), r31 = the engine. Reached from
// both mode paths (0x82CD69AC branches here). Frame skips the whole choice while engine+880 is set.
// With ao2dc_fps_target, a level gets mode 4.
void Ao2dcPacerMode(PPCRegister& r4, PPCRegister& r31) {
  if (!DecoupleEnabled() || !r31.u32)
    return;
  auto* memory = rex::Runtime::instance()->memory();
  uint8_t* engine = memory->TranslateVirtual(r31.u32);
  g_engine.store(r31.u32, std::memory_order_relaxed);
  g_main_pacer.store(rex::memory::load_and_swap<uint32_t>(engine + kEngineMainPacer),
                     std::memory_order_relaxed);
  // In a level: the same test as Frame (0x82CD69B0-0x82CD69E0).
  const uint32_t client = rex::memory::load_and_swap<uint32_t>(engine + kEngineClient);
  const uint32_t sim = rex::memory::load_and_swap<uint32_t>(engine + kEngineSim);
  const bool level = (client && Load32(client + 144)) || (sim && Load32(sim + 68));
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) == 0)
    REXLOG_INFO("Frame rate: pacer mode hook entered (game's choice {}, in a level {})", r4.u32,
                level);
  if (level && r4.u32 != kModeVariable)
    r4.u64 = kModeVariable;
}

// sub_82CD6888 (Frame) at 0x82CD6A94, right after the main pacer's tick (`bl 0x82eed220`) and before
// Frame reads the frame time (sub_82EE7550 at 0x82CD6ACC): r31 = the engine. While decoupled, the
// main pacer's frame time (pacer+80, double, already scaled) becomes the smoothed one
// (ao2dc_fps_smoothing; see FrameTimeSmoothing).
void Ao2dcFrameTimeSmoothing(PPCRegister& r31) {
  FrameTimeSmoothing& s = g_frame_time;
  if (!g_decoupled.load(std::memory_order_relaxed) || !REXCVAR_GET(ao2dc_fps_smoothing) ||
      !r31.u32) {
    s = {};
    return;
  }
  const uint32_t pacer_address = Load32(r31.u32 + kEngineMainPacer);
  if (!pacer_address || pacer_address != g_main_pacer.load(std::memory_order_relaxed))
    return;
  uint8_t* pacer = rex::Runtime::instance()->memory()->TranslateVirtual(pacer_address);
  const double dt = LoadDouble(pacer + kPacerElapsed);
  // A pause (0), a load or a hitch starts over, and so does a sudden change of the frame time
  // (a hitch, or TimeScale stepping into or out of slow motion: pacer+80 is scaled): the average
  // would lag it for many frames. That frame passes as it is.
  if (!(dt > 0.0) || dt > 0.1 ||
      (s.active && (dt < 0.6 * s.average || dt > 1.7 * s.average))) {
    s = {};
    return;
  }
  if (!s.active) {
    s.active = true;
    s.average = dt;
    return;  // the first frame as it is
  }
  s.real += dt;
  s.average += (dt - s.average) * 0.1;
  const double out =
      std::clamp(s.average + (s.real - s.smoothed) * 0.1, 0.5 * s.average, 2.0 * s.average);
  s.smoothed += out;
  StoreDouble(pacer + kPacerElapsed, out);
}

// sub_82EE7220 at 0x82EE72F4, right after `addi r11,r11,2`: r11 is the counter value the
// calibration waits for. Time one counter step per frame instead of two.
void Ao2dcCalibrationStep(PPCRegister& r11) {
  if (Active())
    r11.u64 = r11.u32 - 1;
}

// sub_82EED050 at 0x82EED064, before `mr r30,r5`: r5 is the new pacer's fixed rate. Build the
// pacers at the target rate so their tick duration and history match it.
void Ao2dcPacerConstruct(PPCRegister& r5) {
  if (!Active() || r5.u32 != 30)
    return;
  const uint32_t rate = uint32_t(REXCVAR_GET(ao2dc_frame_rate));
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 4)
    REXLOG_INFO("Frame pacer created at {} instead of 30", rate);
  r5.u64 = rate;
}

// sub_82CB85A0 (D3D flip callback) at 0x82CB85EC, right after `rlwinm r29,r30,24,28,31`: r29 is
// the vblank interval of this flip. Flip on every vblank instead of every second one, and at once
// (interval 0: the flip target "previous flip + 0" is already due) while decoupled.
void Ao2dcFlipInterval(PPCRegister& r29) {
  if (g_decoupled.load(std::memory_order_relaxed)) {
    r29.u64 = 0;
    return;
  }
  if (Active() && r29.u32 > 1)
    r29.u64 = 1;
}
