// stack_sampler.cpp - periodic dump of every thread's call stack in guest terms (diagnostics).
//
// Every AO2DC_SAMPLE_SECONDS seconds (unset or 0: off) a host thread suspends each other
// thread, unwinds its x64 stack and logs it to logs/stacks.txt. Frames inside this DLL are named
// after the nearest recompiled guest function (from PPCFuncMappings); other frames are given as
// module+offset. Used to see what the game waits on when it stops making progress.
// Also installs an unhandled-exception filter that writes the crashing thread's stack, named the
// same way, to logs/crash.txt.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ao2dc_pch.h"

extern PPCFuncMapping PPCFuncMappings[];

namespace {

constexpr int kMaxFrames = 48;

struct Sample {
  DWORD thread_id;
  int count;
  DWORD64 frames[kMaxFrames];
};

std::vector<std::pair<uintptr_t, uint32_t>> g_hostToGuest;  // sorted by host address
uintptr_t g_moduleBegin = 0, g_moduleEnd = 0;

void BuildMap() {
  for (auto* m = PPCFuncMappings; m->host; ++m)
    g_hostToGuest.emplace_back(reinterpret_cast<uintptr_t>(m->host), uint32_t(m->guest));
  std::sort(g_hostToGuest.begin(), g_hostToGuest.end());
  HMODULE self = nullptr;
  GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCSTR>(&BuildMap), &self);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(self);
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<uint8_t*>(self) + dos->e_lfanew);
  g_moduleBegin = reinterpret_cast<uintptr_t>(self);
  g_moduleEnd = g_moduleBegin + nt->OptionalHeader.SizeOfImage;
}

// Walks a suspended thread's stack. No allocation here: the thread may hold the heap lock.
int Unwind(CONTEXT ctx, DWORD64* frames) {
  int count = 0;
  while (count < kMaxFrames && ctx.Rip) {
    frames[count++] = ctx.Rip;
    DWORD64 image_base = 0;
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
    if (!fn) {
      // Leaf function: the return address is on top of the stack.
      ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
      ctx.Rsp += 8;
      continue;
    }
    void* handler_data = nullptr;
    DWORD64 establisher = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fn, &ctx, &handler_data, &establisher,
                     nullptr);
  }
  return count;
}

void Describe(DWORD64 address, char* out, size_t size) {
  if (address >= g_moduleBegin && address < g_moduleEnd && !g_hostToGuest.empty()) {
    auto it = std::upper_bound(g_hostToGuest.begin(), g_hostToGuest.end(),
                               std::make_pair(uintptr_t(address), uint32_t(0xFFFFFFFF)));
    if (it != g_hostToGuest.begin()) {
      --it;
      std::snprintf(out, size, "sub_%08X+0x%llX", it->second,
                    static_cast<unsigned long long>(address - it->first));
      return;
    }
  }
  HMODULE module = nullptr;
  char name[MAX_PATH] = "?";
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(address), &module)) {
    GetModuleFileNameA(module, name, sizeof(name));
  }
  const char* base_name = std::max(std::strrchr(name, '\\'), static_cast<char*>(name - 1)) + 1;
  std::snprintf(out, size, "%s+0x%llX", base_name,
                static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(module)));
}

void SampleAll(FILE* file, int index) {
  std::vector<DWORD> ids;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  THREADENTRY32 entry{sizeof(entry)};
  for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
    if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != GetCurrentThreadId())
      ids.push_back(entry.th32ThreadID);
  }
  CloseHandle(snapshot);

  std::vector<Sample> samples(ids.size());
  size_t n = 0;
  for (DWORD id : ids) {
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
    if (!thread)
      continue;
    if (SuspendThread(thread) != DWORD(-1)) {
      CONTEXT ctx{};
      ctx.ContextFlags = CONTEXT_FULL;
      if (GetThreadContext(thread, &ctx)) {
        samples[n].thread_id = id;
        samples[n].count = Unwind(ctx, samples[n].frames);
        ++n;
      }
      ResumeThread(thread);
    }
    CloseHandle(thread);
  }

  std::fprintf(file, "==== sample %d (%zu threads)\n", index, n);
  char text[MAX_PATH + 64];
  for (size_t i = 0; i < n; ++i) {
    std::fprintf(file, "-- thread %lu\n", samples[i].thread_id);
    for (int f = 0; f < samples[i].count; ++f) {
      Describe(samples[i].frames[f], text, sizeof(text));
      std::fprintf(file, "   %s\n", text);
    }
  }
  std::fflush(file);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info) {
  static DWORD64 frames[kMaxFrames];
  if (g_hostToGuest.empty())
    BuildMap();
  int count = Unwind(*info->ContextRecord, frames);
  if (FILE* file = std::fopen("logs/crash.txt", "w")) {
    char text[MAX_PATH + 64];
    Describe(DWORD64(info->ExceptionRecord->ExceptionAddress), text, sizeof(text));
    std::fprintf(file, "exception 0x%08lX at %s, thread %lu\n", info->ExceptionRecord->ExceptionCode, text,
                 GetCurrentThreadId());
    if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        info->ExceptionRecord->NumberParameters >= 2) {
      std::fprintf(file, "access %s 0x%llX\n", info->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                   static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]));
    }
    for (int f = 0; f < count; ++f) {
      Describe(frames[f], text, sizeof(text));
      std::fprintf(file, "   %s\n", text);
    }
    std::fclose(file);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

// ---- Sampling profiler (diagnostics) ----------------------------------------------------------
// AO2DC_PROFILE_MS=N: every N ms, sample the threads whose name contains one of the comma-separated
// substrings in AO2DC_PROFILE_THREADS (default "JobManager,Main XThread,GPU Commands") and count
// their call stacks. Every AO2DC_PROFILE_WINDOW_S seconds (default 10) the window's counts go to
// logs/profile/NNNN.folded, one line per distinct stack: "<thread>;<outermost>;...;<innermost>
// <samples>", frames named as in stacks.txt (offsets kept, so call sites stay apart), and each
// sampled thread's CPU time in the window (GetThreadTimes) to logs/profile/NNNN.cpu; NNNN = seconds
// since the profiler started. Stacks are unwound while the thread is suspended, as in SampleAll:
// if a thread is stopped while it holds ntdll's loader or unwind lock (loading a DLL, registering
// function tables), the unwind waits for that lock forever and the game hangs. Rare at these
// sampling rates, but this is a diagnostics option only: leave it unset for normal play.

using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
using NtQueryInformationThreadFn = LONG(WINAPI*)(HANDLE, int, void*, ULONG, ULONG*);

struct ProfiledThread {
  DWORD id;
  HANDLE handle;
  std::string name;
  ULONGLONG cpu_start;  // kernel + user time at the start of the window, 100 ns units
  uint64_t samples;
  bool alive;
  DWORD64 stack_low, stack_high;  // the thread's stack (TEB DeallocationStack, StackBase)
};

// Unwind for frequent sampling: a thread can be stopped anywhere (in a prologue, in Wine's
// syscall glue), and at hundreds of samples per second RtlVirtualUnwind sometimes meets a frame
// it reads garbage from (it once read address 0). Stop at the first frame whose stack pointer
// leaves the thread's stack or that has no unwind data, and catch faults.
int UnwindChecked(CONTEXT ctx, DWORD64* frames, DWORD64 stack_low, DWORD64 stack_high) {
  int count = 0;
  __try {
    while (count < kMaxFrames && ctx.Rip && ctx.Rsp >= stack_low && ctx.Rsp + 8 <= stack_high) {
      frames[count++] = ctx.Rip;
      DWORD64 image_base = 0;
      PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
      if (!fn) {
        if (count > 1)
          break;  // only the innermost frame can be a leaf function without unwind data
        ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
        ctx.Rsp += 8;
        continue;
      }
      const DWORD64 rsp = ctx.Rsp;
      void* handler_data = nullptr;
      DWORD64 establisher = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fn, &ctx, &handler_data, &establisher,
                       nullptr);
      if (ctx.Rsp <= rsp)
        break;  // no progress
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return count;
}

ULONGLONG ThreadCpu(HANDLE thread) {
  FILETIME created, exited, kernel, user;
  if (!GetThreadTimes(thread, &created, &exited, &kernel, &user))
    return 0;
  return (ULONGLONG(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) +
         (ULONGLONG(user.dwHighDateTime) << 32 | user.dwLowDateTime);
}

std::string ThreadName(HANDLE thread, GetThreadDescriptionFn get_description) {
  std::string name;
  PWSTR wide = nullptr;
  if (get_description && SUCCEEDED(get_description(thread, &wide)) && wide) {
    for (PWSTR p = wide; *p; ++p)
      name.push_back(*p < 128 ? char(*p) : '?');
    LocalFree(wide);
  }
  return name;
}

void Profile(int period_ms) {
  BuildMap();
  std::vector<std::string> filters;
  {
    const char* env = std::getenv("AO2DC_PROFILE_THREADS");
    std::string list = env ? env : "JobManager,Main XThread,GPU Commands";
    for (size_t start = 0; start <= list.size();) {
      size_t end = list.find(',', start);
      if (end == std::string::npos)
        end = list.size();
      if (end > start)
        filters.push_back(list.substr(start, end - start));
      start = end + 1;
    }
  }
  int window_s = 10;
  if (const char* env = std::getenv("AO2DC_PROFILE_WINDOW_S"))
    window_s = std::max(1, std::atoi(env));
  auto get_description = reinterpret_cast<GetThreadDescriptionFn>(
      GetProcAddress(GetModuleHandleA("kernelbase.dll"), "GetThreadDescription"));
  if (!get_description)
    get_description = reinterpret_cast<GetThreadDescriptionFn>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription"));
  auto query_thread = reinterpret_cast<NtQueryInformationThreadFn>(
      GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread"));
  CreateDirectoryA("logs\\profile", nullptr);

  std::vector<ProfiledThread> threads;
  std::map<std::string, std::map<std::vector<DWORD64>, uint32_t>> counts;
  auto self = GetCurrentThreadId();
  auto now_ms = [] { return GetTickCount64(); };
  const ULONGLONG start_ms = now_ms();
  ULONGLONG window_start_ms = start_ms, next_scan_ms = 0;
  FILETIME pc, pe, pk, pu;
  auto process_cpu = [&] {
    GetProcessTimes(GetCurrentProcess(), &pc, &pe, &pk, &pu);
    return (ULONGLONG(pk.dwHighDateTime) << 32 | pk.dwLowDateTime) +
           (ULONGLONG(pu.dwHighDateTime) << 32 | pu.dwLowDateTime);
  };
  ULONGLONG process_cpu_start = process_cpu();
  DWORD64 frames[kMaxFrames];
  char text[MAX_PATH + 64];

  for (;;) {
    Sleep(DWORD(period_ms));
    ULONGLONG now = now_ms();
    if (now >= next_scan_ms) {
      // New threads, and threads renamed after creation (XThreadNNNN -> JobManagerN).
      next_scan_ms = now + 1000;
      HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
      THREADENTRY32 entry{sizeof(entry)};
      for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == self)
          continue;
        bool known = false;
        for (auto& t : threads)
          known |= t.id == entry.th32ThreadID && t.alive;
        if (known)
          continue;
        HANDLE probe = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (!probe)
          continue;
        std::string name = ThreadName(probe, get_description);
        CloseHandle(probe);
        bool wanted = false;
        for (auto& f : filters)
          wanted |= name.find(f) != std::string::npos;
        if (!wanted)
          continue;
        HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                                   entry.th32ThreadID);
        if (!handle)
          continue;
        // Stack bounds from the TEB: StackBase at +0x8, DeallocationStack at +0x1478 (x64).
        struct {
          LONG exit_status;
          void* teb;
          void* client_id[2];
          ULONG_PTR affinity;
          LONG priority, base_priority;
        } basic{};
        DWORD64 low = 0, high = 0;
        if (query_thread && query_thread(handle, 0, &basic, sizeof(basic), nullptr) >= 0 && basic.teb) {
          auto* teb = static_cast<uint8_t*>(basic.teb);
          high = *reinterpret_cast<DWORD64*>(teb + 0x8);
          low = *reinterpret_cast<DWORD64*>(teb + 0x1478);
        }
        if (!high || low >= high) {
          CloseHandle(handle);
          continue;
        }
        threads.push_back({entry.th32ThreadID, handle, name, ThreadCpu(handle), 0, true, low, high});
      }
      CloseHandle(snapshot);
    }

    for (auto& t : threads) {
      if (!t.alive)
        continue;
      if (SuspendThread(t.handle) == DWORD(-1)) {
        t.alive = false;
        continue;
      }
      CONTEXT ctx{};
      ctx.ContextFlags = CONTEXT_FULL;
      int count = GetThreadContext(t.handle, &ctx) ? UnwindChecked(ctx, frames, t.stack_low, t.stack_high) : 0;
      ResumeThread(t.handle);
      if (count) {
        ++counts[t.name][std::vector<DWORD64>(frames, frames + count)];
        ++t.samples;
      }
    }

    if (now - window_start_ms >= ULONGLONG(window_s) * 1000) {
      const double window_ms = double(now - window_start_ms);
      const unsigned tag = unsigned((window_start_ms - start_ms) / 1000);
      char path[64];
      std::snprintf(path, sizeof(path), "logs\\profile\\%04u.folded", tag);
      if (FILE* file = std::fopen(path, "w")) {
        for (auto& [name, stacks] : counts) {
          for (auto& [stack, n] : stacks) {
            std::fputs(name.c_str(), file);
            for (size_t i = stack.size(); i-- > 0;) {
              Describe(stack[i], text, sizeof(text));
              std::fputc(';', file);
              std::fputs(text, file);
            }
            std::fprintf(file, " %u\n", n);
          }
        }
        std::fclose(file);
      }
      std::snprintf(path, sizeof(path), "logs\\profile\\%04u.cpu", tag);
      if (FILE* file = std::fopen(path, "w")) {
        ULONGLONG process_now = process_cpu();
        std::fprintf(file, "window %.0f ms, process %.1f%%\n", window_ms,
                     double(process_now - process_cpu_start) / 10000.0 / window_ms * 100.0);
        process_cpu_start = process_now;
        for (auto& t : threads) {
          ULONGLONG cpu = ThreadCpu(t.handle);
          std::fprintf(file, "%6.1f%% %6llu samples  %s (%lu)%s\n",
                       double(cpu - t.cpu_start) / 10000.0 / window_ms * 100.0,
                       static_cast<unsigned long long>(t.samples), t.name.c_str(), t.id, t.alive ? "" : " exited");
          t.cpu_start = cpu;
          t.samples = 0;
        }
        std::fclose(file);
      }
      counts.clear();
      window_start_ms = now;
    }
  }
}

struct Starter {
  Starter() {
    SetUnhandledExceptionFilter(CrashFilter);
    if (const char* env = std::getenv("AO2DC_PROFILE_MS")) {
      int period_ms = std::atoi(env);
      if (period_ms > 0)
        std::thread([period_ms] { Profile(period_ms); }).detach();
    }
    int seconds = 0;
    if (const char* env = std::getenv("AO2DC_SAMPLE_SECONDS"))
      seconds = std::atoi(env);
    if (seconds <= 0)
      return;
    std::thread([seconds] {
      BuildMap();
      FILE* file = std::fopen("logs/stacks.txt", "w");
      if (!file)
        return;
      for (int i = 0;; ++i) {
        Sleep(DWORD(seconds) * 1000);
        SampleAll(file, i);
      }
    }).detach();
  }
} g_starter;

}  // namespace
