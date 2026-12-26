#pragma once

#if DEVELOPMENT

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

// Developer tool: stamps every draw and dispatch of a few frames on the graphics card and on the processor, and writes them down in the order the card ran them (DevIPC "profile_draws").
// A stamp is taken once everything before it has finished, so the time to the next one is the cost of a draw, with whatever this mod adds to it.
// That also keeps the card from working on several draws at once: many small ones look far more expensive than they are (the 485 particle dispatches of the Common 4.3 ms instead of 1 ms). Confirm with a switch.
namespace DrawProfiler
{
   constexpr uint32_t max_entries = 24000;
   constexpr int recorded_frames = 4, wait_frames = 12;

   struct Entry
   {
      com_ptr<ID3D11Query> query;
      const char* mark = nullptr; // Set for the marks of "GpuProfiler" and presents, null for draws
      uint32_t pixel_shader = 0, vertex_shader = 0, count = 0, instances = 0, thread = 0;
      uint32_t groups = 0; // Only for dispatches, with the buffers they use
      std::array<const void*, 7> buffers = {};
      int64_t qpc = 0;
   };

   inline std::vector<Entry> entries;
   inline std::atomic<uint32_t> used = 0;
   inline std::atomic<bool> recording = false;
   inline std::atomic<bool> armed = false;
   inline com_ptr<ID3D11Query> disjoint;
   inline std::filesystem::path path;
   inline int frames = 0; // Counts up while recording, then up again while waiting for the results
   inline bool waiting = false;

   inline void Stamp(ID3D11DeviceContext* context, const char* mark, uint32_t pixel_shader = 0, uint32_t vertex_shader = 0, uint32_t count = 0, uint32_t instances = 0, uint32_t groups = 0)
   {
      if (!recording.load(std::memory_order_acquire) || !context) return;
      const uint32_t index = used.fetch_add(1, std::memory_order_relaxed);
      if (index >= max_entries) return;
      Entry& entry = entries[index];
      entry.mark = mark;
      entry.pixel_shader = pixel_shader;
      entry.vertex_shader = vertex_shader;
      entry.count = count;
      entry.instances = instances;
      entry.thread = GetCurrentThreadId();
      entry.groups = groups;
      if (groups != 0)
      {
         ID3D11UnorderedAccessView* uavs[4] = {};
         ID3D11ShaderResourceView* srvs[3] = {};
         context->CSGetUnorderedAccessViews(0, 4, uavs);
         context->CSGetShaderResources(0, 3, srvs);
         const auto take = [](auto* view) -> const void*
         {
            if (!view) return nullptr;
            ID3D11Resource* resource = nullptr;
            view->GetResource(&resource);
            view->Release();
            if (resource) resource->Release();
            return resource;
         };
         for (int i = 0; i < 4; i++) entry.buffers[i] = take(uavs[i]);
         for (int i = 0; i < 3; i++) entry.buffers[4 + i] = take(srvs[i]);
      }
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      entry.qpc = now.QuadPart;
      context->End(entry.query.get());
   }

   inline void Write(ID3D11DeviceContext* immediate)
   {
      D3D11_QUERY_DATA_TIMESTAMP_DISJOINT info = {};
      if (immediate->GetData(disjoint.get(), &info, sizeof(info), 0) != S_OK || info.Frequency == 0) return;
      LARGE_INTEGER frequency;
      QueryPerformanceFrequency(&frequency);
      std::ofstream file(path, std::ios::trunc);
      file << "# frames " << recorded_frames << " disjoint " << info.Disjoint << " lost " << (used.load() > max_entries ? used.load() - max_entries : 0u) << "\ngpu_us\tcpu_us\tthread\tmark\tps\tvs\tcount\tinstances\tgroups\tu0\tu1\tu2\tu3\tt0\tt1\tt2\n";
      const uint32_t total = (std::min)(used.load(), max_entries);
      for (uint32_t i = 0; i < total; i++)
      {
         const Entry& entry = entries[i];
         UINT64 time = 0;
         if (immediate->GetData(entry.query.get(), &time, sizeof(time), 0) != S_OK) continue; // Its command list was never executed
         char line[400];
         snprintf(line, sizeof(line), "%.3f\t%.3f\t%u\t%s\t%08X\t%08X\t%u\t%u\t%u\t%p\t%p\t%p\t%p\t%p\t%p\t%p\n", double(time) * 1e6 / double(info.Frequency), double(entry.qpc) * 1e6 / double(frequency.QuadPart), entry.thread, entry.mark ? entry.mark : "", entry.pixel_shader, entry.vertex_shader, entry.count, entry.instances, entry.groups, entry.buffers[0], entry.buffers[1], entry.buffers[2], entry.buffers[3], entry.buffers[4], entry.buffers[5], entry.buffers[6]);
         file << line;
      }
   }

   inline void OnPresent(ID3D11Device* device, ID3D11DeviceContext* immediate)
   {
      if (!immediate) return;
      if (waiting)
      {
         if (++frames < wait_frames) return;
         Write(immediate);
         waiting = false;
         entries.clear();
         disjoint.reset();
         return;
      }
      if (recording)
      {
         Stamp(immediate, "present");
         if (++frames < recorded_frames + 1) return;
         recording = false;
         immediate->End(disjoint.get());
         waiting = true;
         frames = 0;
         return;
      }
      if (!armed.exchange(false)) return;
      entries.resize(max_entries);
      const D3D11_QUERY_DESC stamp = { D3D11_QUERY_TIMESTAMP, 0 }, frame = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
      for (Entry& entry : entries)
         if (FAILED(device->CreateQuery(&stamp, &entry.query))) { entries.clear(); return; }
      if (FAILED(device->CreateQuery(&frame, &disjoint))) { entries.clear(); return; }
      immediate->Begin(disjoint.get());
      used = 0;
      frames = 0;
      recording.store(true, std::memory_order_release);
   }

   inline void Shutdown()
   {
      recording.store(false, std::memory_order_release);
      armed.store(false, std::memory_order_release);
      waiting = false;
      entries.clear();
      disjoint.reset();
   }
}

#endif // DEVELOPMENT
