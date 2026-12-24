#pragma once

#include <safetyhook.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <thread>

// Faster loading for Blue Reflection (2017 DX11). Room archives are up to 472 MB of zlib data, inflated on a single thread.
//  - The game's inflate stream (0x00DD6250) can use any number of worker threads, but the archive loader (0x00C957C0) always asks for one.
//    We only change that argument, so all the work is still done by the game's own code, and the result is the same byte for byte.
//    The data is a row of independent 16 KB zlib streams. Only the loader thread reads the source, the workers never touch files.
//  - Every file of a PAK is decrypted with the XOR key of its entry (0x00D0D750), even if that key is all zeros, as it is for nearly
//    all of the remastered rooms. That changes nothing but reads and writes the whole archive once more: we set the size to zero then.
// The other user of the stream (0x00CD22CE) has other buffer sizes, and is left alone.
namespace FastLoad
{
   inline bool enabled = true;
   inline bool log_archives = false; // Logs how long each archive took, from opening it to closing it. Adds a third hook once it is on

   constexpr uint32_t kMaxWorkers = 8;                 // Three loader threads can each have an archive open
   constexpr uint64_t kSmallArchive = 256ull << 10;    // Starting threads takes longer than what they would save
   constexpr uint64_t kMediumArchive = 4ull << 20;
   constexpr uint32_t kMaxInstallTries = 120;

   inline uint32_t WorkersFor(uint64_t compressed_size, uint32_t cpus)
   {
      const uint32_t wanted = compressed_size < kSmallArchive ? 1u : compressed_size < kMediumArchive ? 2u : kMaxWorkers;
      return (std::max)((std::min)(wanted, cpus), 1u);
   }

   struct OpenArchive
   {
      uintptr_t owner = 0; // The loader's object
      int64_t opened = 0;
      uint64_t size = 0;
      uint32_t workers = 1;
      char path[128] = {};
   };

   struct State
   {
      safetyhook::MidHook open_hook, xor_hook, close_hook;
      uint32_t tries = 0;
      bool install_done = false, close_tried = false;
      std::string status = "Waiting for game code...";
      std::mutex mutex; // "open", only held for a moment
      OpenArchive open[kMaxWorkers];
   };
   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   inline std::atomic<bool> parallel_hook_ok = false, xor_hook_ok = false, close_hook_ok = false;
   inline std::atomic<bool> active = false, timing = false; // Copies of the settings for the game's threads
   inline std::atomic<uint32_t> active_calls = 0;
   // For the interface and the dev tools
   inline std::atomic<uint32_t> archives_total = 0, archives_parallel = 0, xor_skips = 0;
   inline std::atomic<uint64_t> archive_bytes = 0, xor_bytes_skipped = 0; // Compressed
   inline std::atomic<uint32_t> last_workers = 0;
   inline std::atomic<uint32_t> timed_archives = 0; // The rest only counts while "log_archives" is on
   inline std::atomic<uint64_t> timed_us = 0;
   inline std::atomic<float> last_ms = 0.f, slowest_ms = 0.f;

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
   };

   inline int64_t Ticks()
   {
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      return now.QuadPart;
   }

   inline void TrackOpen(uintptr_t owner, uint64_t size, uint32_t workers, const char* path)
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      OpenArchive* slot = nullptr;
      for (auto& a : s.open)
      {
         if (a.owner == owner) { slot = &a; break; }
         if (a.owner == 0 && !slot) slot = &a;
      }
      if (!slot) return;
      size_t n = 0;
      if (reinterpret_cast<uintptr_t>(path) >= 0x10000u)
         for (; n + 1 < sizeof(slot->path) && path[n] != 0; n++) slot->path[n] = path[n];
      slot->path[n] = 0;
      slot->owner = owner;
      slot->size = size;
      slot->workers = workers;
      slot->opened = Ticks();
   }

   // 0x00C958D6: mov edx, 0x8000, right after mov r8d, 1 (the number of workers), and 13 bytes before call 0x00DD6250.
   // [rsp+0xC8]: the loader's object, which starts with the stream of the compressed file (+0x18 size). [rsp+0xB8]: path, char[128]
   inline void OnOpenInflate(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      const uintptr_t file = *reinterpret_cast<const uintptr_t*>(ctx.rsp + 0xC8u);
      if (file < 0x10000u) return;
      const uint64_t size = *reinterpret_cast<const uint64_t*>(file + 0x18u);
      uint32_t workers = 1;
      if (active.load(std::memory_order_relaxed))
      {
         static const uint32_t cpus = std::thread::hardware_concurrency();
         workers = WorkersFor(size, cpus);
         ctx.r8 = workers;
      }
      archives_total.fetch_add(1, std::memory_order_relaxed);
      if (workers > 1) archives_parallel.fetch_add(1, std::memory_order_relaxed);
      archive_bytes.fetch_add(size, std::memory_order_relaxed);
      last_workers.store(workers, std::memory_order_relaxed);
      if (timing.load(std::memory_order_relaxed)) TrackOpen(file, size, workers, *reinterpret_cast<const char* const*>(ctx.rsp + 0xB8u));
   }

   // 0x00D0D750(this, buffer, int size, const uint8_t key[20]) decrypts in place. With a size of zero it returns without touching the buffer
   inline void OnDecrypt(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      const int32_t size = int32_t(ctx.r8);
      if (!active.load(std::memory_order_relaxed) || size <= 0 || ctx.r9 < 0x10000u) return;
      uint32_t key[5];
      std::memcpy(key, reinterpret_cast<const void*>(ctx.r9), sizeof(key));
      if ((key[0] | key[1] | key[2] | key[3] | key[4]) != 0u) return;
      ctx.r8 = 0;
      xor_skips.fetch_add(1, std::memory_order_relaxed);
      xor_bytes_skipped.fetch_add(uint64_t(size), std::memory_order_relaxed);
   }

   // 0x00C9B9F0(loader's object): closes both streams. The time since they were opened includes what the loader did with the data
   inline void OnCloseArchive(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!timing.load(std::memory_order_relaxed) || ctx.rcx == 0) return;
      OpenArchive archive;
      {
         auto& s = Get();
         const std::lock_guard lock(s.mutex);
         for (auto& a : s.open)
         {
            if (a.owner != ctx.rcx) continue;
            archive = a;
            a.owner = 0;
            break;
         }
      }
      if (archive.owner == 0) return; // Not compressed, or opened before the timing was on
      LARGE_INTEGER frequency;
      QueryPerformanceFrequency(&frequency);
      const double ms = double(Ticks() - archive.opened) * 1000. / double(frequency.QuadPart);
      timed_archives.fetch_add(1, std::memory_order_relaxed);
      timed_us.fetch_add(uint64_t(ms * 1000.), std::memory_order_relaxed);
      last_ms.store(float(ms), std::memory_order_relaxed);
      float slowest = slowest_ms.load(std::memory_order_relaxed);
      while (float(ms) > slowest && !slowest_ms.compare_exchange_weak(slowest, float(ms), std::memory_order_relaxed)) {}
      reshade::log::message(reshade::log::level::info, std::format("Blue Reflection FastLoad: {} {:.2f} MB, {} worker{}, {:.1f} ms",
         archive.path, double(archive.size) / 1e6, archive.workers, archive.workers == 1 ? "" : "s", ms).c_str());
   }

   inline bool Matches(const uint8_t* address, const uint8_t* expected, size_t size)
   {
      MEMORY_BASIC_INFORMATION mbi = {};
      if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
      if (size > uintptr_t(mbi.BaseAddress) + mbi.RegionSize - uintptr_t(address)) return false;
      return std::memcmp(address, expected, size) == 0;
   }

   inline bool Hook(safetyhook::MidHook& hook, uint8_t* target, safetyhook::MidHookFn function)
   {
      auto result = safetyhook::MidHook::create(target, function, safetyhook::MidHook::StartDisabled);
      if (!result) return false;
      hook = std::move(*result);
      if (hook.enable()) return true;
      hook = {};
      return false;
   }

   // False if the code isn't the one we know, or isn't unpacked yet
   inline bool InstallAt(uint8_t* base)
   {
      // mov r8d, 1 / mov edx, 0x8000 / mov rcx, [rsp+0xD0] / call 0x00DD6250
      static constexpr uint8_t kOpenBytes[24] = {
         0x41, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xBA, 0x00, 0x80, 0x00, 0x00, 0x48,
         0x8B, 0x8C, 0x24, 0xD0, 0x00, 0x00, 0x00, 0xE8, 0x68, 0x09, 0x14, 0x00
      };
      // mov rcx, [rsp+0xC8] / call 0x00C7F260 (rewinds the file): where the hook finds the file
      static constexpr uint8_t kFileBytes[13] = { 0x48, 0x8B, 0x8C, 0x24, 0xC8, 0x00, 0x00, 0x00, 0xE8, 0xB1, 0x99, 0xFE, 0xFF };
      // mov rcx, [rsp+0x40] / cmp rax, [rcx+0x18], in the file's read function: where it finds the size
      static constexpr uint8_t kSizeBytes[9] = { 0x48, 0x8B, 0x4C, 0x24, 0x40, 0x48, 0x3B, 0x41, 0x18 };
      static constexpr uint8_t kXorBytes[24] = {
         0x4C, 0x89, 0x4C, 0x24, 0x20, 0x44, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89,
         0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38
      };
      if (!Matches(base + 0x00C958D0u, kOpenBytes, sizeof(kOpenBytes)) || !Matches(base + 0x00C958A2u, kFileBytes, sizeof(kFileBytes)) ||
          !Matches(base + 0x00C7F184u, kSizeBytes, sizeof(kSizeBytes)) || !Matches(base + 0x00D0D750u, kXorBytes, sizeof(kXorBytes)))
         return false;
      auto& s = Get();
      parallel_hook_ok.store(Hook(s.open_hook, base + 0x00C958D6u, OnOpenInflate), std::memory_order_release);
      xor_hook_ok.store(Hook(s.xor_hook, base + 0x00D0D750u, OnDecrypt), std::memory_order_release);
      s.status = std::format("{} (Parallel={} ZeroKeySkip={})", parallel_hook_ok && xor_hook_ok ? "Active" : parallel_hook_ok || xor_hook_ok ? "Partly active" : "Hook failed (disabled safely)",
         int(parallel_hook_ok.load()), int(xor_hook_ok.load()));
      return true;
   }

   inline bool InstallTimingAt(uint8_t* base)
   {
      static constexpr uint8_t kCloseBytes[26] = {
         0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0x48, 0x8B, 0x44, 0x24,
         0x40, 0x48, 0x83, 0xC0, 0x38, 0x48, 0x8B, 0xC8, 0xE8, 0x36, 0xB3, 0x13, 0x00
      };
      auto& s = Get();
      s.close_tried = true;
      const bool ok = Matches(base + 0x00C9B9F0u, kCloseBytes, sizeof(kCloseBytes)) && Hook(s.close_hook, base + 0x00C9B9F0u, OnCloseArchive);
      close_hook_ok.store(ok, std::memory_order_release);
      return ok;
   }

   // Call on every Present. The hooks go in on the first one that finds the code unpacked by SteamStub, which is before the first room
   inline void OnPresent()
   {
      active.store(enabled, std::memory_order_relaxed);
      auto& s = Get();
      if (s.install_done && (!log_archives || s.close_tried))
      {
         timing.store(log_archives && close_hook_ok.load(std::memory_order_relaxed), std::memory_order_relaxed);
         return;
      }
      auto* const exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!s.install_done)
      {
         if (!exe) s.status = "Inactive (non-game host)";
         else if (!InstallAt(exe))
         {
            if (++s.tries < kMaxInstallTries) return;
            s.status = "Signature mismatch (disabled safely)";
         }
         s.install_done = true;
         if (exe) reshade::log::message(reshade::log::level::info, ("Blue Reflection FastLoad: " + s.status).c_str());
      }
      if (log_archives && !s.close_tried)
      {
         if (exe && parallel_hook_ok.load(std::memory_order_relaxed)) InstallTimingAt(exe);
         else s.close_tried = true;
      }
   }

   inline void Shutdown(bool process_terminating = false)
   {
      active.store(false, std::memory_order_release);
      timing.store(false, std::memory_order_release);
      parallel_hook_ok.store(false, std::memory_order_release);
      xor_hook_ok.store(false, std::memory_order_release);
      close_hook_ok.store(false, std::memory_order_release);
      if (process_terminating) return; // The other threads are gone, and maybe were stopped in the middle of something
      auto& s = Get();
      s.install_done = s.close_tried = true;
      if (s.open_hook) (void)s.open_hook.disable();
      if (s.xor_hook) (void)s.xor_hook.disable();
      if (s.close_hook) (void)s.close_hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline) Sleep(0);
      s.open_hook = {};
      s.xor_hook = {};
      s.close_hook = {};
      s.status = "Off";
   }
}
