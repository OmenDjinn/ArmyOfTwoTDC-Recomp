// gpu_fence_wait_hook.cpp - AO4.Main's D3D fence wait spins a core while the GPU is behind (CPU use).
//
// sub_82CC1B48(device, fence, ...) waits until the GPU has passed `fence`: it loops while
// (issued - fence) < (issued - completed), with issued = device+11036 (the last fence it queued)
// and completed = the word at the pointer device+11024 (written back by the GPU), calling
// sub_82CB0110 each time, which spins 32 pause hints, watches a device-removed flag and a 5 second
// hang timer, and returns. On the console that spins one hardware thread; under emulation the
// render job running it kept a JobManager thread at up to ~95% of a host core whenever the
// emulated GPU was behind.
//
// This mid-asm hook runs before each poll call (0x82CC1C04, `bl 0x82cb0110`): after a few polls
// it sleeps until the emulated GPU writes the fence word (rex::system::WaitGpuProgress, woken by
// the command processor's write of that address), with a timeout as a backstop, and then lets the
// loop poll as before. ao2dc_gpu_fence_sleep turns it off; ao2dc_gpu_fence_stats logs every 2 s.
// Declared by codegen from the [[midasm_hook]] entry in config/ao4_main_functions.toml (base game
// only; Title Update 1 moves this code and has no entry).

#include <atomic>
#include <chrono>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>
#include <rex/system/gpu_progress.h>

#include "ao2dc_pch.h"

REXCVAR_DEFINE_BOOL(ao2dc_gpu_fence_sleep, true, "GPU",
                    "AO2DC: the game's wait for a GPU fence sleeps until the GPU writes the fence "
                    "instead of spinning a CPU core");
REXCVAR_DEFINE_BOOL(ao2dc_gpu_fence_stats, false, "GPU",
                    "AO2DC diagnostics: every 2 s, log the game's GPU fence waits and GPU write wakes");

namespace {

constexpr uint32_t kSpinPolls = 16;        // polls before sleeping (short waits stay spins)
constexpr uint32_t kBackstopUs = 1000;     // sleep timeout, in case the fence is written elsewhere

uint8_t* Guest(uint32_t address) {
  return rex::Runtime::instance()->memory()->TranslateVirtual<uint8_t*>(address);
}
uint32_t Load32(uint32_t address) {
  return rex::memory::load_and_swap<uint32_t>(Guest(address));
}

// The loop's own condition, inverted.
bool FenceReached(uint32_t device, uint32_t fence) {
  const uint32_t issued = Load32(device + 11036);
  const uint32_t completed = Load32(Load32(device + 11024));
  return !(issued - fence < issued - completed);
}

int64_t NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct WaitState {
  uint32_t device = 0;
  uint32_t fence = 0;
  uint32_t polls = 0;
  int64_t start_us = 0;
  int64_t last_us = 0;
};
thread_local WaitState t_wait;

struct Stats {
  std::atomic<uint64_t> fence_waits;  // distinct waits that polled at least once
  std::atomic<uint64_t> polls;
  std::atomic<uint64_t> sleeps;
  std::atomic<uint64_t> wait_us;      // time from a wait's first poll to its last
  std::atomic<uint32_t> fence_address;
  std::atomic<int64_t> next_log_ms;
} g_stats;

void FinishWaitStats(int64_t now_us) {
  if (t_wait.polls) {
    g_stats.wait_us.fetch_add(uint64_t(t_wait.last_us - t_wait.start_us), std::memory_order_relaxed);
  }
  (void)now_us;
}

void MaybeLog(int64_t now_us) {
  const int64_t now = now_us / 1000;
  int64_t next = g_stats.next_log_ms.load(std::memory_order_relaxed);
  if (now < next || !g_stats.next_log_ms.compare_exchange_strong(next, now + 2000)) {
    return;
  }
  if (!next) {
    return;
  }
  const auto gpu = rex::system::TakeGpuProgressStats();
  REXLOG_INFO(
      "GPU fence waits/s: {} (polls {}, sleeps {}, avg wait {} us), fence at 0x{:08X} | GPU writes/s: "
      "read pointer {}, events {}, mem {}, cond {}, reg-to-mem {}, scratch {}; wakes {}, sleeps {}, "
      "timeouts {}",
      g_stats.fence_waits.load() / 2, g_stats.polls.exchange(0) / 2, g_stats.sleeps.exchange(0) / 2,
      g_stats.fence_waits.load() ? g_stats.wait_us.load() / g_stats.fence_waits.load() : 0,
      g_stats.fence_address.load(), gpu.notifies[0] / 2, gpu.notifies[1] / 2, gpu.notifies[2] / 2,
      gpu.notifies[3] / 2, gpu.notifies[4] / 2, gpu.notifies[5] / 2, gpu.wakes / 2, gpu.waits / 2,
      gpu.timeouts / 2);
  g_stats.fence_waits.store(0);
  g_stats.wait_us.store(0);
}

}  // namespace

// sub_82CC1B48 at 0x82CC1C04, before the poll `bl 0x82cb0110`: r31 = device, r30 = fence.
void Ao2dcGpuFenceWaitPoll(PPCRegister& r31, PPCRegister& r30) {
  const bool sleep = REXCVAR_GET(ao2dc_gpu_fence_sleep);
  const bool stats = REXCVAR_GET(ao2dc_gpu_fence_stats);
  if (!sleep && !stats) {
    return;
  }
  const uint32_t device = r31.u32;
  const uint32_t fence = r30.u32;
  const int64_t now = NowUs();
  if (device != t_wait.device || fence != t_wait.fence || now - t_wait.last_us > 2000) {
    if (stats) {
      FinishWaitStats(now);
      g_stats.fence_waits.fetch_add(1, std::memory_order_relaxed);
    }
    t_wait.device = device;
    t_wait.fence = fence;
    t_wait.polls = 0;
    t_wait.start_us = now;
  }
  t_wait.last_us = now;
  ++t_wait.polls;
  if (stats) {
    g_stats.polls.fetch_add(1, std::memory_order_relaxed);
    MaybeLog(now);
  }
  if (!sleep || t_wait.polls <= kSpinPolls) {
    return;
  }
  const uint32_t fence_va = Load32(device + 11024);
  const uint32_t fence_pa = rex::Runtime::instance()->memory()->GetPhysicalAddress(fence_va);
  if (fence_pa == UINT32_MAX) {
    return;  // not GPU-writable memory as far as we know: keep spinning
  }
  if (stats) {
    g_stats.fence_address.store(fence_pa, std::memory_order_relaxed);
  }
  // Register the watch, then read the event count, then check: a write that lands after the
  // check moves the count and the sleep returns at once.
  const uint32_t token = rex::system::BeginGpuWriteWatch(fence_pa);
  const uint32_t epoch = rex::system::GpuProgressEpoch();
  if (!FenceReached(device, fence)) {
    if (stats) {
      g_stats.sleeps.fetch_add(1, std::memory_order_relaxed);
    }
    rex::system::WaitGpuProgress(epoch, kBackstopUs);
  }
  rex::system::EndGpuWriteWatch(token);
}
