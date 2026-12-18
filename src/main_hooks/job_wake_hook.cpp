// job_wake_hook.cpp - AO4.Main's idle job workers keep waking each other up (CPU use).
//
// A JobManager worker (sub_83242628) that finds no job it may take registers a "wake me" node on
// each of the job system's three queues and then waits on its own event (33 ms timeout). For the
// priority queue (js+8, vtable slot 0 = sub_83241030) the registration pushes the node onto the
// queue's waiter list (queue+32) and then, if the queue's job count (queue+4) is not zero, runs
// the whole waiter list at once (sub_83240E28): the callback of every worker's node (sub_8323F850)
// sets that worker's event. That guards against a job pushed between the failed pop and the
// registration, but the count also covers jobs the registering worker may not take (each
// priority-queue job carries a thread mask, each worker takes only jobs whose mask matches its
// own). While such a job waits for its thread, every idle worker that registers wakes all the
// others, they find nothing either, register again and wake everyone again: under emulation that
// loop ran at 100-250 thousand wake-ups per second and kept the five JobManager threads at 70-90%
// of a core each, mostly contending on the emulator's global lock that every guest atomic takes.
// (The two job stacks, js+64 and js+448, register through sub_83240FD8, which runs its list only
// when the stack really holds a job.)
//
// This mid-asm hook sits in sub_83241030 after the node push (0x8324105C, before the count test).
// For a worker's own wake node on the priority queue it runs the list only if the queue now holds
// a job that worker can take, the same condition the worker's pop uses. A job pushed later still
// runs the list from the push side (the node is already on it, and pushes store the slot, then
// count++, then read the list), so no wake-up is lost; the worker's wait also has a timeout. Other
// waiter nodes and queues keep the original behaviour.
//
// ao2dc_job_wake_fix (default on) turns it off; ao2dc_job_wake_stats logs rates every 2 s.
//
// Second part: waiting for a job counter (sub_82D9E780). counter+4 points to a 64-bit word whose
// high half counts signals, counter+8 holds the count it waits to see change (sub_8323F198).
// While it waits it runs jobs it may take (sub_8323F728, mask 1), and after 100 empty tries it
// calls SwitchToThread
// (sub_83A55300) on every further empty try: a busy loop for as long as the jobs take. The main
// thread waits there every frame for the render job (which waits for the GPU), so it spun most of
// a core. Signals go through sub_83240E28, which bumps a waiter list word's count and runs the
// list: job completions on the counter's word, job pushes on a queue's waiter list while workers
// wait on it (priority queue js+40, stacks js+80 and js+464). A hook after its compare-and-swap
// (0x83240E84, r3 = the word)
// wakes host threads that watch that word. The hook at the yield (0x82D9E808, r28 = counter, r29 =
// helper context whose +4 is the job system) lets
// a few yields happen as before, then watches the counter's word and the queues' waiter lists,
// re-checks the counter and the queues for a job it may run, and sleeps until a watched signal or
// a short timeout (ao2dc_job_wait_timeout_us), skipping the yield. A job pushed while no worker
// waits on its queue sends no signal: the timeout bounds that case. ao2dc_job_wait_sleep turns it
// off; ao2dc_job_wait_stats logs every 2 s.
//
// Compiled into the AO4_Main module target (see CMakeLists.txt); declared by codegen from the
// [[midasm_hook]] entries in config/ao4_main_functions.toml (base game only: Title Update 1 moves
// this code and has no entries).

#include <atomic>
#include <chrono>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>

#include "ao2dc_pch.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

REXCVAR_DEFINE_BOOL(ao2dc_job_wake_fix, true, "Game",
                    "AO2DC: an idle job worker wakes the other workers only when a queue holds a job it "
                    "can take (stops the idle workers from waking each other in a loop; lowers CPU use)");
REXCVAR_DEFINE_BOOL(ao2dc_job_wake_stats, false, "Game",
                    "AO2DC diagnostics: every 2 s, log job-worker registrations, wake-ups, waits and jobs");
REXCVAR_DEFINE_BOOL(ao2dc_job_wait_sleep, true, "Game",
                    "AO2DC: a thread waiting for game jobs to finish sleeps until a job completes or is "
                    "queued instead of spinning a CPU core");
REXCVAR_DEFINE_INT32(ao2dc_job_wait_timeout_us, 200, "Game",
                     "AO2DC: longest sleep of a job-counter wait before it checks again (microseconds)")
    .range(20, 5000);
REXCVAR_DEFINE_BOOL(ao2dc_job_wait_stats, false, "Game",
                    "AO2DC diagnostics: every 2 s, log job-counter waits, sleeps and wake-ups");

namespace {

constexpr uint32_t kWorkerWakeCallback = 0x8323F850;  // sets node->worker's event (+36)

uint8_t* Guest(uint32_t address) {
  return rex::Runtime::instance()->memory()->TranslateVirtual<uint8_t*>(address);
}
uint32_t Load32(uint32_t address) {
  return rex::memory::load_and_swap<uint32_t>(Guest(address));
}

// The priority queue (job system + 8): slots at +8, n1 at +12 (8-byte slots), n2 at +16 (128-byte
// blocks whose first two slots are used). A slot is [job pointer][thread mask byte][...]; the pop
// (sub_8323FAE0 / scan sub_8323F530) takes a slot whose job is set and whose mask byte shares a
// bit with the caller's mask.
bool PriorityQueueHasJobFor(uint32_t queue, uint8_t want, uint8_t* masks_seen) {
  const uint32_t slots = Load32(queue + 8);
  const uint32_t n1 = Load32(queue + 12);
  const uint32_t n2 = Load32(queue + 16);
  if (!slots || n1 > 4096 || n2 > 4096) {
    return true;  // unexpected layout: keep the original behaviour
  }
  auto check = [&](uint32_t entry) {
    if (!Load32(entry)) {
      return false;
    }
    const uint8_t mask = *Guest(entry + 4);
    *masks_seen |= mask;
    return (mask & want) != 0;
  };
  for (uint32_t i = 0; i < n1; ++i) {
    if (check(slots + i * 8)) {
      return true;
    }
  }
  const uint32_t region2 = slots + n1 * 8;
  for (uint32_t b = 0; b < n2; ++b) {
    if (check(region2 + b * 128) || check(region2 + b * 128 + 8)) {
      return true;
    }
  }
  return false;
}

// Diagnostics.
struct Stats {
  std::atomic<uint64_t> registrations;   // worker wake nodes on the priority queue
  std::atomic<uint64_t> count_nonzero;   // the original code would run the waiter list
  std::atomic<uint64_t> kept_asleep;     // ... but no job for this worker: skipped (or would be)
  std::atomic<uint64_t> other_nodes;     // other nodes or queues (original behaviour)
  std::atomic<uint32_t> masks_blocking;     // OR of job masks present when nothing matched
  std::atomic<uint32_t> worker_masks;       // OR of the registering workers' masks
  std::atomic<uint64_t> waits;
  std::atomic<uint32_t> wait_timeout_ms;
  std::atomic<uint64_t> jobs;
  std::atomic<int64_t> next_log_ms;
} g_stats;

void MaybeLog() {
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t next = g_stats.next_log_ms.load(std::memory_order_relaxed);
  if (now < next || !g_stats.next_log_ms.compare_exchange_strong(next, now + 2000)) {
    return;
  }
  if (!next) {
    return;  // first call: start the interval
  }
  REXLOG_INFO(
      "Job wake/s: priority-queue registrations {}, count>0 {}, no job for the worker {} ({}), "
      "other nodes {} | worker waits {} (timeout {} ms), jobs run {} | masks: workers 0x{:02X}, "
      "blocking jobs 0x{:02X}",
      g_stats.registrations.exchange(0) / 2, g_stats.count_nonzero.exchange(0) / 2,
      g_stats.kept_asleep.exchange(0) / 2,
      REXCVAR_GET(ao2dc_job_wake_fix) ? "kept asleep" : "woken anyway",
      g_stats.other_nodes.exchange(0) / 2, g_stats.waits.exchange(0) / 2,
      g_stats.wait_timeout_ms.load(), g_stats.jobs.exchange(0) / 2,
      g_stats.worker_masks.exchange(0), g_stats.masks_blocking.exchange(0));
}

}  // namespace

// sub_83241030 at 0x8324105C: r31 = queue, r4 = the node just pushed onto queue+32.
// true = skip running the waiter list (jump to 0x83241070).
bool Ao2dcJobWaiterRegistered(PPCRegister& r31, PPCRegister& r4) {
  const bool fix = REXCVAR_GET(ao2dc_job_wake_fix);
  const bool stats = REXCVAR_GET(ao2dc_job_wake_stats);
  if (!fix && !stats) {
    return false;
  }
  const uint32_t queue = r31.u32;
  const uint32_t node = r4.u32;
  // A worker's own wake node (callback 0x8323F850, node+12 = worker, worker+4 = job system) on
  // the priority queue; a node already run by a concurrent signal has its callback cleared.
  const uint32_t worker = node && Load32(node + 8) == kWorkerWakeCallback ? Load32(node + 12) : 0;
  const uint32_t js = worker ? Load32(worker + 4) : 0;
  if (!queue || !js || queue != js + 8) {
    if (stats) {
      g_stats.other_nodes.fetch_add(1, std::memory_order_relaxed);
      MaybeLog();
    }
    return false;
  }
  const uint32_t count = Load32(queue + 4);
  bool skip = false;
  uint8_t masks_seen = 0;
  const uint32_t worker_mask = Load32(worker + 8);  // the worker loop's pop mask: 63 if 0
  const uint8_t want = worker_mask ? uint8_t(worker_mask) : 63;
  if (count) {
    skip = !PriorityQueueHasJobFor(queue, want, &masks_seen);
  }
  if (stats) {
    g_stats.registrations.fetch_add(1, std::memory_order_relaxed);
    if (count) {
      g_stats.count_nonzero.fetch_add(1, std::memory_order_relaxed);
    }
    if (skip) {
      g_stats.kept_asleep.fetch_add(1, std::memory_order_relaxed);
      g_stats.masks_blocking.fetch_or(masks_seen, std::memory_order_relaxed);
    }
    g_stats.worker_masks.fetch_or(want, std::memory_order_relaxed);
    MaybeLog();
  }
  return fix && skip;
}

// sub_83242628 at 0x832428F8, the idle wait `bl 0x83a55000`: r3 = the worker's event, r4 = timeout (ms).
// (Hooks without jump_address_on_true are declared void by codegen.)
void Ao2dcJobWorkerIdleWait(PPCRegister& r3, PPCRegister& r4) {
  if (REXCVAR_GET(ao2dc_job_wake_stats)) {
    g_stats.waits.fetch_add(1, std::memory_order_relaxed);
    g_stats.wait_timeout_ms.store(r4.u32, std::memory_order_relaxed);
    MaybeLog();
  }
}

// sub_83242628 at 0x83242944, `bl 0x83242370` (run the popped job).
void Ao2dcJobWorkerRunJob() {
  if (REXCVAR_GET(ao2dc_job_wake_stats)) {
    g_stats.jobs.fetch_add(1, std::memory_order_relaxed);
  }
}

// ---- Waiting for a job counter (second part, see the top of the file) ---------------------------

namespace {

constexpr uint8_t kHelperMask = 1;  // sub_82D9E780 runs jobs with mask 1 (sub_8323F728(ctx, 1))
constexpr uint32_t kYieldsBeforeSleep = 4;
constexpr uint32_t kWatchSlots = 16;

std::atomic<uint32_t> g_signal_epoch{0};
std::atomic<uint32_t> g_watch_count{0};
std::atomic<uint32_t> g_watch[kWatchSlots];  // guest addresses of watched waiter list words

// ntdll's address waits: under Wine in-process futexes, with a timeout in 100 ns units.
using RtlWaitOnAddressFn = LONG(WINAPI*)(const void*, const void*, SIZE_T, const LARGE_INTEGER*);
using RtlWakeAddressAllFn = void(WINAPI*)(const void*);
struct AddressWaitApi {
  RtlWaitOnAddressFn wait = nullptr;
  RtlWakeAddressAllFn wake_all = nullptr;
  AddressWaitApi() {
    if (HMODULE ntdll = GetModuleHandleA("ntdll.dll")) {
      wait = reinterpret_cast<RtlWaitOnAddressFn>(GetProcAddress(ntdll, "RtlWaitOnAddress"));
      wake_all = reinterpret_cast<RtlWakeAddressAllFn>(GetProcAddress(ntdll, "RtlWakeAddressAll"));
    }
  }
};
const AddressWaitApi& Api() {
  static const AddressWaitApi api;
  return api;
}

uint32_t WatchBegin(uint32_t address) {
  g_watch_count.fetch_add(1, std::memory_order_seq_cst);
  for (uint32_t i = 0; i < kWatchSlots; ++i) {
    uint32_t expected = 0;
    if (g_watch[i].compare_exchange_strong(expected, address, std::memory_order_seq_cst)) {
      return i + 1;
    }
  }
  return 0;  // table full: the sleep only ends by its timeout
}

void WatchEnd(uint32_t token) {
  if (token) {
    g_watch[token - 1].store(0, std::memory_order_seq_cst);
  }
  g_watch_count.fetch_sub(1, std::memory_order_seq_cst);
}

// sub_8323F198: done when there is no word, or its high half (a signal count) moved past the value
// saved at counter+8 (`subf; addic -1; subfe` returns 1 when they differ).
bool CounterDone(uint32_t counter) {
  const uint32_t word = Load32(counter + 4);
  return !word || Load32(word) != Load32(counter + 8);
}

int64_t NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct CounterWait {
  uint32_t counter = 0;
  uint32_t yields = 0;
  int64_t start_us = 0;
  int64_t last_us = 0;
};
thread_local CounterWait t_counter_wait;

struct WaitStats {
  std::atomic<uint64_t> waits, yields, sleeps, woken, timeouts, job_ready, done, wait_us;
  std::atomic<int64_t> next_log_ms;
} g_wait_stats;

void MaybeLogWaits(int64_t now_us) {
  const int64_t now = now_us / 1000;
  int64_t next = g_wait_stats.next_log_ms.load(std::memory_order_relaxed);
  if (now < next || !g_wait_stats.next_log_ms.compare_exchange_strong(next, now + 2000)) {
    return;
  }
  if (!next) {
    return;
  }
  const uint64_t waits = g_wait_stats.waits.exchange(0);
  const uint64_t wait_us = g_wait_stats.wait_us.exchange(0);
  REXLOG_INFO(
      "Job counter waits/s: {} (yields {}, sleeps {}: woken {}, timed out {}; job ready {}, done {}; "
      "avg wait {} us)",
      waits / 2, g_wait_stats.yields.exchange(0) / 2, g_wait_stats.sleeps.exchange(0) / 2,
      g_wait_stats.woken.exchange(0) / 2, g_wait_stats.timeouts.exchange(0) / 2,
      g_wait_stats.job_ready.exchange(0) / 2, g_wait_stats.done.exchange(0) / 2,
      waits ? wait_us / waits : 0);
}

}  // namespace

// sub_83240E28 at 0x83240E84 (its compare-and-swap succeeded): r3 = the waiter list word signalled.
void Ao2dcJobSignal(PPCRegister& r3) {
  // The guest's update of the word is visible before the watches are read: a thread that starts
  // watching after this point sees the new count when it re-checks, one that watched before is
  // found below.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (!g_watch_count.load(std::memory_order_seq_cst)) {
    return;
  }
  const uint32_t word = r3.u32;
  for (auto& slot : g_watch) {
    if (slot.load(std::memory_order_seq_cst) == word) {
      g_signal_epoch.fetch_add(1, std::memory_order_seq_cst);
      if (Api().wake_all) {
        Api().wake_all(&g_signal_epoch);
      }
      return;
    }
  }
}

// sub_82D9E780 at 0x82D9E808, the yield `bl 0x83a55300`: r28 = counter, r29 = the helper context
// from sub_83240520 (context+4 = the job system, as sub_83242548 reads it). true = skip the yield.
bool Ao2dcJobCounterWaitYield(PPCRegister& r28, PPCRegister& r29) {
  const bool sleep = REXCVAR_GET(ao2dc_job_wait_sleep);
  const bool stats = REXCVAR_GET(ao2dc_job_wait_stats);
  if (!sleep && !stats) {
    return false;
  }
  const uint32_t counter = r28.u32;
  const int64_t now = NowUs();
  CounterWait& t = t_counter_wait;
  if (counter != t.counter || now - t.last_us > 2000) {
    if (stats && t.yields) {
      g_wait_stats.wait_us.fetch_add(uint64_t(t.last_us - t.start_us), std::memory_order_relaxed);
    }
    t.counter = counter;
    t.yields = 0;
    t.start_us = now;
    if (stats) {
      g_wait_stats.waits.fetch_add(1, std::memory_order_relaxed);
    }
  }
  t.last_us = now;
  ++t.yields;
  if (stats) {
    g_wait_stats.yields.fetch_add(1, std::memory_order_relaxed);
    MaybeLogWaits(now);
  }
  if (!sleep || t.yields <= kYieldsBeforeSleep || !Api().wait) {
    return false;
  }
  const uint32_t word = Load32(counter + 4);
  if (!word) {
    return false;
  }
  const uint32_t js = r29.u32 ? Load32(r29.u32 + 4) : 0;
  // Watch first, then read the count, then check: a signal after the check ends the sleep at once.
  // The waiter lists: priority queue js+8+32, stacks js+64+16 and js+448+16 (sub_83240FD8).
  uint32_t watches[4] = {WatchBegin(word), 0, 0, 0};
  if (js) {
    watches[1] = WatchBegin(js + 40);
    watches[2] = WatchBegin(js + 80);
    watches[3] = WatchBegin(js + 464);
  }
  const uint32_t epoch = g_signal_epoch.load(std::memory_order_seq_cst);
  uint8_t masks_seen = 0;
  if (CounterDone(counter)) {
    if (stats) {
      g_wait_stats.done.fetch_add(1, std::memory_order_relaxed);
    }
  } else if (js && ((Load32(js + 8 + 4) && PriorityQueueHasJobFor(js + 8, kHelperMask, &masks_seen)) ||
                    Load32(js + 76) || Load32(js + 460))) {
    // A job sub_83242548 would pop: the priority queue with mask 1, or a stack's head (+8+4).
    if (stats) {
      g_wait_stats.job_ready.fetch_add(1, std::memory_order_relaxed);
    }
  } else {
    LARGE_INTEGER timeout;
    timeout.QuadPart = -int64_t(REXCVAR_GET(ao2dc_job_wait_timeout_us)) * 10;
    Api().wait(&g_signal_epoch, &epoch, sizeof(epoch), &timeout);
    if (stats) {
      g_wait_stats.sleeps.fetch_add(1, std::memory_order_relaxed);
      if (g_signal_epoch.load(std::memory_order_seq_cst) != epoch) {
        g_wait_stats.woken.fetch_add(1, std::memory_order_relaxed);
      } else {
        g_wait_stats.timeouts.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
  for (uint32_t i = js ? 4 : 1; i-- > 0;) {
    WatchEnd(watches[i]);
  }
  return true;
}
