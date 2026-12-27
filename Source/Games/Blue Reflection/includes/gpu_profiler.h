#pragma once

#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

// Zero-stall hardware GPU per-pass profiler for Blue Reflection:
//  - D3D11 stage profiler: 4-frame ring of D3D11_QUERY_TIMESTAMP_DISJOINT + 18 D3D11_QUERY_TIMESTAMP marks
//    splitting Engine passes cleanly from Luma D3D11 & DXR passes (read back via DONOTFLUSH — zero CPU/GPU stalls).
//  - D3D12 DXR pass profiler: 6-slot ring (matching DXR::kFramesInFlight) of ID3D12QueryHeap + readback buffer,
//    harvested strictly after fence12->GetCompletedValue() >= slot_fence_val.
//  - Reports EMA-smoothed ms, last ms, and peak ms to both the ImGui Dev tab and DevIPC heartbeat.json.
namespace GpuProfiler
{
   using Microsoft::WRL::ComPtr;

   inline bool enabled = (DEVELOPMENT != 0);

   // -------------------------------------------------------------------------
   // D3D11 Stage Timestamps (17 contiguous non-overlapping stages!)
   // -------------------------------------------------------------------------
   enum D3D11Mark : uint32_t
   {
      M11_FrameStart = 0,
      M11_ShadowCastersStart,
      M11_ShadowCastersEnd,
      M11_ContactShadowStart,
      M11_ContactShadowEnd,
      M11_DxrPrePackStart,
      M11_AfterGBuffer,      // End of PreLight partial list (right before DXR PreLight)
      M11_AfterDxrPreLight,  // Right after DXR PreLight D3D12 sync
      M11_DxrReflPackStart,  // Start of OnReflections (before 4K scene copy + hair pack)
      M11_AfterLighting,     // End of Refl partial list (right before DXR Reflections)
      M11_AfterDxrRefl,      // Right after DXR Reflections D3D12 sync
      M11_DlaaVelStart,      // Start of DLAA::DrawVelocity
      M11_BeforeDlaa,        // End of DLAA partial list (right before NGX Upscale)
      M11_AfterDlaa,         // Right after NGX Upscale
      M11_PostFxStart,       // Right after BR DLAA Output + DrawSteady
      M11_CompStart,         // Start of FinalComposite + EffectsCore
      M11_CompEnd,           // End of FinalComposite
      M11_AfterCopyToBB,     // Right after BB055A34 copy to BackBuffer (end of HUD/BB copy)
      M11_FrameEnd,          // OnPresent (after Luma DisplayComposition)
      M11_FogStart,          // Optional: around VolumetricFog's passes. Mark each once per frame (a repeated mark overwrites the earlier one)
      M11_FogEnd,
      M11_Count
   };

   inline constexpr const char* kD3D11MarkNames[M11_Count] = {
      "FrameStart", "ShadowCastersStart", "ShadowCastersEnd", "ContactShadowStart", "ContactShadowEnd", "DxrPrePackStart", "AfterGBuffer", "AfterDxrPreLight", "DxrReflPackStart", "AfterLighting", "AfterDxrRefl",
      "DlaaVelStart", "BeforeDlaa", "AfterDlaa", "PostFxStart", "CompStart", "CompEnd", "AfterCopyToBB", "FrameEnd", "FogStart", "FogEnd",
   };

   enum D3D11Stat : uint32_t
   {
      S11_TotalGpu = 0,
      S11_EngineGBuffer,        // [Engine + SO] GBuffer + Characters
      S11_EngineShadowMaps,     // [Engine + 4K Sheet] Shadow Map Casters (~713 draws)
      S11_WidAndShadowMask,     // [Engine + Luma] WID Ambient + ShadowMask
      S11_LumaContactShadows,   // [Luma] Full-res Contact Shadows
      S11_LumaDxrPrePack,       // [Luma D3D11] DXR PreLight Pack (4K Depth+Norm+Skin)
      S11_DxrPreLightWait,      // [Luma DXR] PreLight (D3D12 + Sync)
      S11_EngineDeferredLight,  // [Engine] Deferred Lighting + Sky + Water + Pre-Refl
      S11_LumaDxrReflPack,      // [Luma D3D11] DXR Refl Pack (4K Scene + Hair)
      S11_DxrReflWait,          // [Luma DXR] Reflections (D3D12 + Sync)
      S11_EngineForwardTransp,  // [Engine] Forward Hair, Cloth, Glass & Outlines (~178 draws)
      S11_LumaDlaaVelocity,     // [Luma D3D11] DLAA Velocity Pass (4K)
      S11_LumaDlaaNgx,          // [Luma NGX] DLAA Upscale (4K)
      S11_LumaDlaaSteady,       // [Luma D3D11] DLAA Output + Steady Effects (4K)
      S11_EnginePostFx,         // [Engine + Luma] DoF + SteadyFocus + Lum + SoftBloom + Shafts
      S11_FinalComposite,       // [Engine + Luma] FinalComposite + EffectsCore
      S11_HudAndCopyBB,         // [Engine + Luma] HUD + CleanScene Copy + BB Copy
      S11_LumaDisplayComp,      // [Luma Core] Display Composition (scRGB HDR/Gamma)
      // Details of the stages above: already part of them, so don't add these to a sum of stages
      S11_ReflStartDelay,       // [D3D11 -> D3D12] M11_AfterLighting to M12_ReflStart
      S11_ReflResumeDelay,      // [D3D12 -> D3D11] M12_ReflEnd to M11_AfterDxrRefl
      S11_VolumetricFog,        // [Luma D3D11] Volumetric Fog (only if M11_FogStart/M11_FogEnd are marked)
      S11_Count
   };

   inline constexpr const char* kD3D11Names[S11_Count] = {
      "Total GPU Frame",
      "[Engine+SO] GBuffer + Chara",
      "[Engine+4K] Shadow Maps",
      "[Eng+Luma]  WID + ShadowMask",
      "[Luma D11]  Contact Shadows",
      "[Luma D11]  DXR PreLight Pack",
      "[Luma DXR]  PreLight (D12+Sync)",
      "[Engine]    DefLight+Sky+Water",
      "[Luma D11]  DXR Refl Pack",
      "[Luma DXR]  Refl (D12+Sync)",
      "[Engine]    Fwd Hair/Cloth/Outl",
      "[Luma D11]  DLAA Velocity (4K)",
      "[Luma NGX]  DLAA Upscale (4K)",
      "[Luma D11]  DLAA Out + Steady",
      "[Eng+Luma]  DoF+Lum+Bloom+Shaft",
      "[Eng+Luma]  FinalComp+EffCore",
      "[Eng+Luma]  HUD+CleanCopy+BB",
      "[Luma Core] Display Composition",
      "  (in Refl)  D11->D12 Start Delay",
      "  (in Refl)  D12->D11 Resume Delay",
      "  (detail)   Volumetric Fog",
   };

   // -------------------------------------------------------------------------
   // D3D12 DXR Sub-Pass Timestamps
   // -------------------------------------------------------------------------
   enum D3D12Mark : uint32_t
   {
      M12_PreStart = 0,
      M12_SkinBlasEnd,
      M12_TlasEnd,
      M12_ShRayStart,
      M12_ShRayEnd,
      M12_ShDenoiseEnd,
      M12_GiRayStart,
      M12_GiRayEnd,
      M12_GiDenoiseEnd,
      M12_PreEnd,
      M12_ReflStart,
      M12_HairBlasEnd,
      M12_ReflRayStart,
      M12_ReflRayEnd,
      M12_ReflDenoiseEnd,
      M12_ReflEnd,
      M12_Count
   };

   enum D3D12Stat : uint32_t
   {
      S12_DxrTotal = 0,
      S12_PreLightTotal,
      S12_SkinBlas,
      S12_TlasBuild,
      S12_ShadowsRay,
      S12_ShadowsDenoise,
      S12_GiRay,
      S12_GiDenoise,
      S12_ReflTotal,
      S12_HairBlas,
      S12_ReflRay,
      S12_ReflDenoise,
      S12_Count
   };

   inline constexpr const char* kD3D12Names[S12_Count] = {
      "DXR Total (PreLight + Refl)",
      "  PreLight Batch Total",
      "    Skin Unpack + BLAS",
      "    TLAS Build",
      "    RTShadows Rays",
      "    RTShadows Denoise",
      "    RTGI Rays (2 spp)",
      "    RTGI Dual-Denoise",
      "  Reflections Batch Total",
      "    Hair BLAS + EmitTLAS",
      "    RTReflections Rays",
      "    RTReflections Denoise",
   };

   struct Metric
   {
      float avg_ms = 0.f;
      float last_ms = 0.f;
      float max_ms = 0.f;
      bool valid = false;

      void Push(float ms)
      {
         if (!std::isfinite(ms) || ms < 0.f || ms > 500.f) return;
         last_ms = ms;
         if (!valid)
         {
            avg_ms = ms;
            max_ms = ms;
            valid = true;
         }
         else
         {
            avg_ms = avg_ms * 0.88f + ms * 0.12f;
            if (ms > max_ms) max_ms = ms;
         }
      }

      void Clear()
      {
         avg_ms = last_ms = max_ms = 0.f;
         valid = false;
      }
   };

   struct Percentiles
   {
      float p50_ms = 0.f;
      float p95_ms = 0.f;
      uint32_t samples = 0;
   };

   // The last 64 samples of one metric
   struct RollingWindow
   {
      static constexpr uint32_t kSize = 64;
      std::array<float, kSize> values = {};
      uint32_t count = 0;
      uint32_t next = 0;

      void Push(float ms)
      {
         if (!std::isfinite(ms) || ms < 0.f || ms > 500.f) return; // Same limits as Metric
         values[next] = ms;
         next = (next + 1u) % kSize;
         count = (std::min)(count + 1u, kSize);
      }

      void Clear() { count = next = 0; }

      Percentiles Compute() const
      {
         Percentiles out;
         out.samples = count;
         if (count == 0) return out;
         std::array<float, kSize> sorted = values;
         std::sort(sorted.begin(), sorted.begin() + count);
         auto at = [&](float p)
         {
            const float pos = p * float(count - 1u);
            const uint32_t lo = uint32_t(pos);
            const uint32_t hi = (std::min)(lo + 1u, count - 1u);
            return sorted[lo] + (sorted[hi] - sorted[lo]) * (pos - float(lo));
         };
         out.p50_ms = at(0.50f);
         out.p95_ms = at(0.95f);
         return out;
      }
   };

   struct Snapshot
   {
      std::array<Metric, S11_Count> d11 = {};
      std::array<Metric, S12_Count> d12 = {};
      uint32_t d11_samples = 0;
      uint32_t d12_samples = 0;

      // Smoothed like Metric::avg_ms. 0 while there is no data
      float refl_start_delay_ms = 0.f;
      float refl_resume_delay_ms = 0.f;
      float volumetric_fog_ms = 0.f;

      // Over the last 64 frames that had the metric
      Percentiles total_gpu_pct;
      Percentiles dxr_refl_wait_pct;
      Percentiles refl_start_delay_pct;
      Percentiles refl_resume_delay_pct;

      // CPU time to record and submit the DXR batches, as last set by SetReflCpuUs() / SetPreLightCpuUs()
      uint32_t refl_cpu_us = 0;
      uint32_t prelight_cpu_us = 0;
   };

   // Timestamps on both sides of one frame's reflections. The D3D11 and D3D12 halves are read back at different times, in either order
   struct ReflSpan
   {
      uint64_t frame = 0; // 0 = unused
      uint64_t before11 = 0, after11 = 0, freq11 = 0; // M11_AfterLighting, M11_AfterDxrRefl
      uint64_t start12 = 0, end12 = 0, freq12 = 0;    // M12_ReflStart, M12_ReflEnd
      bool has11 = false;
      bool has12 = false;
   };

   // Splits the D3D11 wait for reflections. Only valid if both APIs count on the same clock, which shows as equal frequencies and as
   // the D3D12 batch lying inside the D3D11 wait (the shared fences force that order). Anything else is rejected instead of clamped.
   inline bool ComputeReflDelays(const ReflSpan& r, float& start_ms, float& resume_ms)
   {
      constexpr double kSlackMs = 0.05; // Tolerated timestamp jitter
      if (!r.has11 || !r.has12 || r.freq11 == 0 || r.freq11 != r.freq12) return false;
      if (r.after11 < r.before11 || r.end12 < r.start12) return false;
      const double to_ms = 1000.0 / double(r.freq11);
      auto delta = [&](uint64_t a, uint64_t b) { return (b >= a ? double(b - a) : -double(a - b)) * to_ms; };
      const double start = delta(r.before11, r.start12);
      const double resume = delta(r.end12, r.after11);
      if (start < -kSlackMs || resume < -kSlackMs || start > 500.0 || resume > 500.0) return false;
      start_ms = float((std::max)(start, 0.0));
      resume_ms = float((std::max)(resume, 0.0));
      return true;
   }

   static constexpr uint32_t kD11Ring = 4;
   static constexpr uint32_t kD12Ring = 6; // Matches DXR::kFramesInFlight
   static constexpr uint32_t kReflSpans = 16; // More frames than either side can lag behind

   struct State
   {
      std::mutex mutex;

      // D3D11 ring
      ID3D11Device* dev11 = nullptr;
      ComPtr<ID3D11Query> disjoint11[kD11Ring];
      ComPtr<ID3D11Query> ts11[kD11Ring][M11_Count];
      std::atomic<uint32_t> written11[kD11Ring] = {};
      bool submitted11[kD11Ring] = {};
      bool frame_open11 = false;
      std::atomic<uint32_t> slot11 = 0;
      uint64_t frame11 = 0; // Number of the open (or last) frame, on the immediate context's thread. Starts at 1
      uint64_t slot_frame11[kD11Ring] = {};

      // Record-thread one-shot boundary flags (reset at start of each frame)
      bool rec_saw_caster = false;
      bool rec_saw_caster_end = false;

      // D3D12 ring
      ID3D12Device* dev12 = nullptr;
      uint64_t freq12 = 0;
      ComPtr<ID3D12QueryHeap> heap12;
      ComPtr<ID3D12Resource> rb12;
      uint32_t written12[kD12Ring] = {};
      uint64_t fence12[kD12Ring] = {};
      bool is_refl_batch12[kD12Ring] = {};
      uint64_t batch_frame12[kD12Ring] = {}; // D3D11 frame that a reflections batch belongs to (0 = none)

      // Consecutive frames/batches without DXR Reflections (clears stale Common reflection metrics in Combat)
      uint32_t d11_refl_missed = 0;
      uint32_t d12_refl_missed = 0;
      uint32_t d11_fog_missed = 0;
      uint32_t d11_contact_missed = 0;

      // Set from any thread
      std::atomic<uint32_t> refl_cpu_us = 0;
      std::atomic<uint32_t> prelight_cpu_us = 0;

      ReflSpan refl_spans[kReflSpans] = {};
      RollingWindow total_gpu_window;
      RollingWindow refl_wait_window;
      RollingWindow refl_start_window;
      RollingWindow refl_resume_window;

      // Published results
      Snapshot snap = {};
   };

   inline State& Get()
   {
      static State* s = new State();
      return *s;
   }

   inline void ResetStats()
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      for (auto& m : s.snap.d11) m.Clear();
      for (auto& m : s.snap.d12) m.Clear();
      s.snap.d11_samples = 0;
      s.snap.d12_samples = 0;
      s.d11_refl_missed = 0;
      s.d12_refl_missed = 0;
      s.d11_fog_missed = 0;
      s.d11_contact_missed = 0;
      s.total_gpu_window.Clear();
      s.refl_wait_window.Clear();
      s.refl_start_window.Clear();
      s.refl_resume_window.Clear();
   }

   inline void SetReflCpuUs(uint32_t us) { Get().refl_cpu_us.store(us, std::memory_order_relaxed); }
   inline void SetPreLightCpuUs(uint32_t us) { Get().prelight_cpu_us.store(us, std::memory_order_relaxed); }

   inline void ResetRecordFrame()
   {
      auto& s = Get();
      s.rec_saw_caster = false;
      s.rec_saw_caster_end = false;
   }

   inline Snapshot GetSnapshot()
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      Snapshot out = s.snap;
      out.refl_start_delay_ms = out.d11[S11_ReflStartDelay].avg_ms;
      out.refl_resume_delay_ms = out.d11[S11_ReflResumeDelay].avg_ms;
      out.volumetric_fog_ms = out.d11[S11_VolumetricFog].avg_ms;
      out.total_gpu_pct = s.total_gpu_window.Compute();
      out.dxr_refl_wait_pct = s.refl_wait_window.Compute();
      out.refl_start_delay_pct = s.refl_start_window.Compute();
      out.refl_resume_delay_pct = s.refl_resume_window.Compute();
      out.refl_cpu_us = s.refl_cpu_us.load(std::memory_order_relaxed);
      out.prelight_cpu_us = s.prelight_cpu_us.load(std::memory_order_relaxed);
      return out;
   }

   // Both with State::mutex held
   inline ReflSpan& GetReflSpan(State& s, uint64_t frame)
   {
      ReflSpan& r = s.refl_spans[frame % kReflSpans];
      if (r.frame != frame)
      {
         r = {};
         r.frame = frame;
      }
      return r;
   }

   inline void PublishReflSpan(State& s, ReflSpan& r)
   {
      if (!r.has11 || !r.has12) return;
      float start_ms = 0.f, resume_ms = 0.f;
      if (ComputeReflDelays(r, start_ms, resume_ms))
      {
         s.snap.d11[S11_ReflStartDelay].Push(start_ms);
         s.snap.d11[S11_ReflResumeDelay].Push(resume_ms);
         s.refl_start_window.Push(start_ms);
         s.refl_resume_window.Push(resume_ms);
      }
      r = {};
   }

   // -------------------------------------------------------------------------
   // D3D11 Lifecycle & Recording
   // -------------------------------------------------------------------------
   inline bool EnsureD3D11(ID3D11Device* dev)
   {
      if (!dev) return false;
      auto& s = Get();
      if (s.dev11 == dev && s.disjoint11[0]) return true;

      s.dev11 = dev;
      s.frame_open11 = false;
      s.slot11.store(0, std::memory_order_release);
      for (uint32_t i = 0; i < kD11Ring; i++)
      {
         s.disjoint11[i].Reset();
         s.submitted11[i] = false;
         s.written11[i].store(0, std::memory_order_relaxed);
         D3D11_QUERY_DESC dd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
         if (FAILED(dev->CreateQuery(&dd, &s.disjoint11[i]))) return false;
         for (uint32_t m = 0; m < M11_Count; m++)
         {
            s.ts11[i][m].Reset();
            D3D11_QUERY_DESC td = { D3D11_QUERY_TIMESTAMP, 0 };
            if (FAILED(dev->CreateQuery(&td, &s.ts11[i][m]))) return false;
         }
      }
      return true;
   }

   // Safe to call from EITHER deferred or immediate D3D11 context (D3D11_QUERY_TIMESTAMP::End is valid on deferred contexts).
   inline void MarkD3D11(ID3D11DeviceContext* ctx, D3D11Mark mark)
   {
      if (!enabled || !ctx || mark >= M11_Count) return;
#if DEVELOPMENT
      DrawProfiler::Stamp(ctx, kD3D11MarkNames[mark]);
#endif
      auto& s = Get();
      const uint32_t slot = s.slot11.load(std::memory_order_acquire) % kD11Ring;
      ID3D11Query* q = s.ts11[slot][mark].Get();
      if (!q) return;
      ctx->End(q);
      s.written11[slot].fetch_or(1u << uint32_t(mark), std::memory_order_release);
   }

   inline void MarkShadowCaster(ID3D11DeviceContext* ctx)
   {
      if (!enabled || !ctx) return;
      auto& s = Get();
      if (!s.rec_saw_caster)
      {
         s.rec_saw_caster = true;
         MarkD3D11(ctx, M11_ShadowCastersStart);
      }
   }

   inline void MarkShadowCastersEnd(ID3D11DeviceContext* ctx)
   {
      if (!enabled || !ctx) return;
      auto& s = Get();
      if (s.rec_saw_caster && !s.rec_saw_caster_end)
      {
         s.rec_saw_caster_end = true;
         MarkD3D11(ctx, M11_ShadowCastersEnd);
      }
   }

   struct ScopeD3D11
   {
      ID3D11DeviceContext* ctx = nullptr;
      D3D11Mark end_mark = M11_Count;
      ScopeD3D11(ID3D11DeviceContext* c, bool active, D3D11Mark start_m, D3D11Mark end_m)
      {
         if (!active || !enabled || !c) return;
         ctx = c;
         end_mark = end_m;
         MarkD3D11(c, start_m);
      }
      ~ScopeD3D11()
      {
         if (ctx) MarkD3D11(ctx, end_mark);
      }
   };

   // Must be called on the D3D11 IMMEDIATE context right before the frame's first command list executes.
   inline void BeginFrameD3D11(ID3D11Device* dev, ID3D11DeviceContext* imm)
   {
      if (!enabled || !dev || !imm) return;
      if (imm->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
      if (!EnsureD3D11(dev)) return;
      auto& s = Get();
      if (s.frame_open11) return;
      const uint32_t slot = s.slot11.load(std::memory_order_acquire) % kD11Ring;
      imm->Begin(s.disjoint11[slot].Get());
      imm->End(s.ts11[slot][M11_FrameStart].Get());
      s.written11[slot].fetch_or(1u << uint32_t(M11_FrameStart), std::memory_order_release);
      s.slot_frame11[slot] = ++s.frame11;
      s.frame_open11 = true;
   }

   // Must be called on the D3D11 IMMEDIATE context in OnPresent.
   inline void EndFrameAndHarvestD3D11(ID3D11Device* dev, ID3D11DeviceContext* imm)
   {
      if (!dev || !imm) return;
      auto& s = Get();
      if (!enabled || s.dev11 != dev || !s.disjoint11[0]) return;

      const uint32_t cur_slot = s.slot11.load(std::memory_order_acquire) % kD11Ring;
      if (s.frame_open11)
      {
         imm->End(s.ts11[cur_slot][M11_FrameEnd].Get());
         s.written11[cur_slot].fetch_or(1u << uint32_t(M11_FrameEnd), std::memory_order_release);
         imm->End(s.disjoint11[cur_slot].Get());
         s.submitted11[cur_slot] = true;
         s.frame_open11 = false;
      }

      const uint32_t next_slot = (cur_slot + 1u) % kD11Ring;
      if (s.submitted11[next_slot])
      {
         D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
         if (imm->GetData(s.disjoint11[next_slot].Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
         {
            const uint32_t mask = s.written11[next_slot].load(std::memory_order_acquire);
            if (!dj.Disjoint && dj.Frequency > 0)
            {
               uint64_t ts[M11_Count] = {};
               bool ok[M11_Count] = {};
               for (uint32_t m = 0; m < M11_Count; m++)
               {
                  if ((mask & (1u << m)) == 0u) continue;
                  if (imm->GetData(s.ts11[next_slot][m].Get(), &ts[m], sizeof(uint64_t), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
                     ok[m] = true;
               }
               const double to_ms = 1000.0 / double(dj.Frequency);
               auto delta = [&](D3D11Mark a, D3D11Mark b, float& out) -> bool
               {
                  if (!ok[a] || !ok[b] || ts[b] < ts[a]) return false;
                  const double d = double(ts[b] - ts[a]) * to_ms;
                  if (d < 0.0 || d > 500.0) return false;
                  out = float(d);
                  return true;
               };

               const std::lock_guard lock(s.mutex);
               float ms = 0.f;
               if (delta(M11_FrameStart, M11_FrameEnd, ms)) { s.snap.d11[S11_TotalGpu].Push(ms); s.total_gpu_window.Push(ms); s.snap.d11_samples++; }
               if (delta(M11_FrameStart, M11_ShadowCastersStart, ms)) s.snap.d11[S11_EngineGBuffer].Push(ms);
               if (delta(M11_ShadowCastersStart, M11_ShadowCastersEnd, ms)) s.snap.d11[S11_EngineShadowMaps].Push(ms);

               // Between ShadowCastersEnd and AfterDxrPreLight:
               // Supports both Async Compute overlapped order (PrePack -> Kick -> ContactShadows -> Wait)
               // and legacy serial order (ContactShadows -> PrePack -> Wait) without overlapping D3D11 buckets.
               const bool cs_overlapped = ok[M11_ContactShadowStart] && ok[M11_ContactShadowEnd]
                                       && ok[M11_AfterGBuffer] && ts[M11_ContactShadowStart] >= ts[M11_AfterGBuffer];
               if (cs_overlapped)
               {
                  if (delta(M11_ShadowCastersEnd, M11_DxrPrePackStart, ms)) s.snap.d11[S11_WidAndShadowMask].Push(ms);
                  if (delta(M11_DxrPrePackStart, M11_AfterGBuffer, ms)) s.snap.d11[S11_LumaDxrPrePack].Push(ms);
                  if (delta(M11_ContactShadowStart, M11_ContactShadowEnd, ms)) s.snap.d11[S11_LumaContactShadows].Push(ms);
                  if (delta(M11_ContactShadowEnd, M11_AfterDxrPreLight, ms)) s.snap.d11[S11_DxrPreLightWait].Push(ms);
               }
               else
               {
                  if (ok[M11_ContactShadowStart])
                  {
                     if (delta(M11_ShadowCastersEnd, M11_ContactShadowStart, ms)) s.snap.d11[S11_WidAndShadowMask].Push(ms);
                     if (delta(M11_ContactShadowStart, M11_DxrPrePackStart, ms)) s.snap.d11[S11_LumaContactShadows].Push(ms);
                  }
                  else
                  {
                     if (delta(M11_ShadowCastersEnd, M11_DxrPrePackStart, ms)) s.snap.d11[S11_WidAndShadowMask].Push(ms);
                  }
                  if (delta(M11_DxrPrePackStart, M11_AfterGBuffer, ms)) s.snap.d11[S11_LumaDxrPrePack].Push(ms);
                  if (delta(M11_AfterGBuffer, M11_AfterDxrPreLight, ms)) s.snap.d11[S11_DxrPreLightWait].Push(ms);
               }
               if (ok[M11_ContactShadowStart])
                  s.d11_contact_missed = 0;
               else if (++s.d11_contact_missed > 2u)
                  s.snap.d11[S11_LumaContactShadows].Clear();

               const bool has_dxr_refl = ok[M11_DxrReflPackStart] && ok[M11_AfterDxrRefl];
               if (has_dxr_refl)
               {
                  s.d11_refl_missed = 0;
                  if (delta(M11_AfterDxrPreLight, M11_DxrReflPackStart, ms)) s.snap.d11[S11_EngineDeferredLight].Push(ms);
                  if (delta(M11_DxrReflPackStart, M11_AfterLighting, ms)) s.snap.d11[S11_LumaDxrReflPack].Push(ms);
                  if (delta(M11_AfterLighting, M11_AfterDxrRefl, ms))
                  {
                     s.snap.d11[S11_DxrReflWait].Push(ms);
                     s.refl_wait_window.Push(ms);
                     ReflSpan& r = GetReflSpan(s, s.slot_frame11[next_slot]);
                     r.before11 = ts[M11_AfterLighting];
                     r.after11 = ts[M11_AfterDxrRefl];
                     r.freq11 = dj.Frequency;
                     r.has11 = true;
                     PublishReflSpan(s, r);
                  }

                  if (ok[M11_DlaaVelStart])
                  {
                     if (delta(M11_AfterDxrRefl, M11_DlaaVelStart, ms)) s.snap.d11[S11_EngineForwardTransp].Push(ms);
                     if (delta(M11_DlaaVelStart, M11_BeforeDlaa, ms)) s.snap.d11[S11_LumaDlaaVelocity].Push(ms);
                  }
                  else
                  {
                     if (delta(M11_AfterDxrRefl, M11_PostFxStart, ms)) s.snap.d11[S11_EngineForwardTransp].Push(ms);
                  }
               }
               else
               {
                  s.d11_refl_missed++;
                  const D3D11Mark mid_end = ok[M11_DlaaVelStart] ? M11_DlaaVelStart : M11_PostFxStart;
                  if (delta(M11_AfterDxrPreLight, mid_end, ms)) s.snap.d11[S11_EngineDeferredLight].Push(ms);
                  if (ok[M11_DlaaVelStart])
                  {
                     if (delta(M11_DlaaVelStart, M11_BeforeDlaa, ms)) s.snap.d11[S11_LumaDlaaVelocity].Push(ms);
                  }
                  if (s.d11_refl_missed > 2u)
                  {
                     s.snap.d11[S11_LumaDxrReflPack].Clear();
                     s.snap.d11[S11_DxrReflWait].Clear();
                     s.snap.d11[S11_EngineForwardTransp].Clear();
                     s.snap.d11[S11_ReflStartDelay].Clear();
                     s.snap.d11[S11_ReflResumeDelay].Clear();
                     s.refl_wait_window.Clear();
                     s.refl_start_window.Clear();
                     s.refl_resume_window.Clear();
                  }
               }

               if (ok[M11_FogStart] && ok[M11_FogEnd])
               {
                  s.d11_fog_missed = 0;
                  if (delta(M11_FogStart, M11_FogEnd, ms)) s.snap.d11[S11_VolumetricFog].Push(ms);
               }
               else if (++s.d11_fog_missed > 2u) s.snap.d11[S11_VolumetricFog].Clear();

               if (delta(M11_BeforeDlaa, M11_AfterDlaa, ms)) s.snap.d11[S11_LumaDlaaNgx].Push(ms);
               if (delta(M11_AfterDlaa, M11_PostFxStart, ms)) s.snap.d11[S11_LumaDlaaSteady].Push(ms);
               if (delta(M11_PostFxStart, M11_CompStart, ms)) s.snap.d11[S11_EnginePostFx].Push(ms);
               if (delta(M11_CompStart, M11_CompEnd, ms)) s.snap.d11[S11_FinalComposite].Push(ms);
               if (delta(M11_CompEnd, M11_AfterCopyToBB, ms)) s.snap.d11[S11_HudAndCopyBB].Push(ms);
               if (delta(M11_AfterCopyToBB, M11_FrameEnd, ms)) s.snap.d11[S11_LumaDisplayComp].Push(ms);
            }
            s.submitted11[next_slot] = false;
            s.written11[next_slot].store(0, std::memory_order_release);
         }
         else
         {
            return;
         }
      }
      else
      {
         s.written11[next_slot].store(0, std::memory_order_release);
      }

      s.slot11.store(next_slot, std::memory_order_release);
   }

   // -------------------------------------------------------------------------
   // D3D12 DXR Pass Timestamps
   // -------------------------------------------------------------------------
   inline bool EnsureD3D12(ID3D12Device* dev12, ID3D12CommandQueue* queue12)
   {
      if (!dev12 || !queue12) return false;
      auto& s = Get();
      if (s.dev12 == dev12 && s.heap12 && s.rb12 && s.freq12 > 0) return true;

      s.heap12.Reset();
      s.rb12.Reset();
      s.dev12 = dev12;
      UINT64 freq = 0;
      if (FAILED(queue12->GetTimestampFrequency(&freq)) || freq == 0) return false;
      s.freq12 = freq;

      D3D12_QUERY_HEAP_DESC hd = {};
      hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
      hd.Count = kD12Ring * M12_Count;
      if (FAILED(dev12->CreateQueryHeap(&hd, IID_PPV_ARGS(&s.heap12)))) return false;

      D3D12_HEAP_PROPERTIES hp = {};
      hp.Type = D3D12_HEAP_TYPE_READBACK;
      D3D12_RESOURCE_DESC rd = {};
      rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      rd.Width = uint64_t(kD12Ring) * uint64_t(M12_Count) * sizeof(uint64_t);
      rd.Height = 1;
      rd.DepthOrArraySize = 1;
      rd.MipLevels = 1;
      rd.SampleDesc.Count = 1;
      rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      if (FAILED(dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.rb12))))
      {
         s.heap12.Reset();
         return false;
      }

      for (uint32_t i = 0; i < kD12Ring; i++)
      {
         s.written12[i] = 0;
         s.fence12[i] = 0;
         s.is_refl_batch12[i] = false;
         s.batch_frame12[i] = 0;
      }
      return true;
   }

   inline void HarvestD3D12(ID3D12Fence* fence12)
   {
      if (!enabled || !fence12) return;
      auto& s = Get();
      if (!s.rb12 || s.freq12 == 0) return;

      const uint64_t completed = fence12->GetCompletedValue();
      if (completed == UINT64_MAX) return;

      bool any_ready = false;
      for (uint32_t i = 0; i < kD12Ring; i++)
      {
         if (s.fence12[i] != 0 && s.fence12[i] <= completed) { any_ready = true; break; }
      }
      if (!any_ready) return;

      const SIZE_T total_bytes = SIZE_T(kD12Ring) * SIZE_T(M12_Count) * sizeof(uint64_t);
      D3D12_RANGE rd = { 0, total_bytes };
      void* mapped = nullptr;
      if (FAILED(s.rb12->Map(0, &rd, &mapped)) || !mapped) return;

      const auto* all_ts = reinterpret_cast<const uint64_t*>(mapped);
      const double to_ms = 1000.0 / double(s.freq12);

      {
         const std::lock_guard lock(s.mutex);
         for (uint32_t i = 0; i < kD12Ring; i++)
         {
            if (s.fence12[i] == 0 || s.fence12[i] > completed) continue;
            const uint32_t mask = s.written12[i];
            const uint64_t* ts = all_ts + i * M12_Count;
            auto delta = [&](D3D12Mark a, D3D12Mark b, float& out) -> bool
            {
               if ((mask & (1u << uint32_t(a))) == 0u || (mask & (1u << uint32_t(b))) == 0u) return false;
               if (ts[b] < ts[a]) return false;
               const double d = double(ts[b] - ts[a]) * to_ms;
               if (d < 0.0 || d > 500.0) return false;
               out = float(d);
               return true;
            };

            float ms = 0.f;
            if (!s.is_refl_batch12[i])
            {
               s.d12_refl_missed++;
               if (delta(M12_PreStart, M12_PreEnd, ms)) { s.snap.d12[S12_PreLightTotal].Push(ms); s.snap.d12_samples++; }
               if (delta(M12_PreStart, M12_SkinBlasEnd, ms)) s.snap.d12[S12_SkinBlas].Push(ms);
               if (delta(M12_SkinBlasEnd, M12_TlasEnd, ms)) s.snap.d12[S12_TlasBuild].Push(ms);
               if (delta(M12_ShRayStart, M12_ShRayEnd, ms)) s.snap.d12[S12_ShadowsRay].Push(ms);
               if (delta(M12_ShRayEnd, M12_ShDenoiseEnd, ms)) s.snap.d12[S12_ShadowsDenoise].Push(ms);
               if (delta(M12_GiRayStart, M12_GiRayEnd, ms)) s.snap.d12[S12_GiRay].Push(ms);
               if (delta(M12_GiRayEnd, M12_GiDenoiseEnd, ms)) s.snap.d12[S12_GiDenoise].Push(ms);
            }
            else
            {
               s.d12_refl_missed = 0;
               if (delta(M12_ReflStart, M12_ReflEnd, ms))
               {
                  s.snap.d12[S12_ReflTotal].Push(ms);
                  s.snap.d12_samples++;
                  if (s.batch_frame12[i] != 0)
                  {
                     ReflSpan& r = GetReflSpan(s, s.batch_frame12[i]);
                     r.start12 = ts[M12_ReflStart];
                     r.end12 = ts[M12_ReflEnd];
                     r.freq12 = s.freq12;
                     r.has12 = true;
                     PublishReflSpan(s, r);
                  }
               }
               if (delta(M12_ReflStart, M12_HairBlasEnd, ms)) s.snap.d12[S12_HairBlas].Push(ms);
               if (delta(M12_ReflRayStart, M12_ReflRayEnd, ms)) s.snap.d12[S12_ReflRay].Push(ms);
               if (delta(M12_ReflRayEnd, M12_ReflDenoiseEnd, ms)) s.snap.d12[S12_ReflDenoise].Push(ms);
            }

            if (s.d12_refl_missed > 2u)
            {
               s.snap.d12[S12_ReflTotal].Clear();
               s.snap.d12[S12_HairBlas].Clear();
               s.snap.d12[S12_ReflRay].Clear();
               s.snap.d12[S12_ReflDenoise].Clear();
            }

            if (s.snap.d12[S12_PreLightTotal].valid || s.snap.d12[S12_ReflTotal].valid)
            {
               const float pre = s.snap.d12[S12_PreLightTotal].valid ? s.snap.d12[S12_PreLightTotal].last_ms : 0.f;
               const float rfl = s.snap.d12[S12_ReflTotal].valid ? s.snap.d12[S12_ReflTotal].last_ms : 0.f;
               s.snap.d12[S12_DxrTotal].Push(pre + rfl);
            }

            s.fence12[i] = 0;
            s.written12[i] = 0;
         }
      }

      D3D12_RANGE wr = { 0, 0 };
      s.rb12->Unmap(0, &wr);
   }

   inline void BeginBatchD3D12(ID3D12Device* dev12, ID3D12CommandQueue* queue12, ID3D12Fence* fence12, uint32_t fslot, bool is_refl)
   {
      if (!enabled) return;
      if (!EnsureD3D12(dev12, queue12)) return;
      HarvestD3D12(fence12);
      auto& s = Get();
      const uint32_t slot = fslot % kD12Ring;
      s.written12[slot] = 0;
      s.fence12[slot] = 0;
      s.is_refl_batch12[slot] = is_refl;
      s.batch_frame12[slot] = (is_refl && s.frame_open11) ? s.frame11 : 0;
   }

   inline void MarkD3D12(ID3D12GraphicsCommandList* cmd12, uint32_t fslot, D3D12Mark mark)
   {
      if (!enabled || !cmd12 || mark >= M12_Count) return;
      auto& s = Get();
      if (!s.heap12) return;
      const uint32_t slot = fslot % kD12Ring;
      cmd12->EndQuery(s.heap12.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * M12_Count + uint32_t(mark));
      s.written12[slot] |= (1u << uint32_t(mark));
   }

   inline void ResolveBatchD3D12(ID3D12GraphicsCommandList* cmd12, uint32_t fslot, uint64_t next_fence_val)
   {
      if (!enabled || !cmd12) return;
      auto& s = Get();
      if (!s.heap12 || !s.rb12) return;
      const uint32_t slot = fslot % kD12Ring;
      if (s.written12[slot] == 0u) return;
      const UINT range_start = s.is_refl_batch12[slot] ? UINT(M12_ReflStart) : UINT(M12_PreStart);
      const UINT range_count = s.is_refl_batch12[slot] ? UINT(M12_ReflEnd - M12_ReflStart + 1u) : UINT(M12_PreEnd - M12_PreStart + 1u);
      const UINT start_idx = slot * M12_Count + range_start;
      cmd12->ResolveQueryData(s.heap12.Get(), D3D12_QUERY_TYPE_TIMESTAMP, start_idx, range_count, s.rb12.Get(), uint64_t(start_idx) * sizeof(uint64_t));
      s.fence12[slot] = next_fence_val;
   }

   inline void Shutdown()
   {
      auto& s = Get();
      for (uint32_t i = 0; i < kD11Ring; i++)
      {
         s.disjoint11[i].Reset();
         for (uint32_t m = 0; m < M11_Count; m++) s.ts11[i][m].Reset();
      }
      s.dev11 = nullptr;
      s.frame_open11 = false;
      s.heap12.Reset();
      s.rb12.Reset();
      s.dev12 = nullptr;
      s.freq12 = 0;
   }

   inline void DrawImGuiDevPanel()
   {
      ImGui::Separator();
      ImGui::Checkbox("GPU Per-Pass Profiler (Hardware Timestamps)", &enabled);
      ImGui::SameLine();
      if (ImGui::SmallButton("Reset Peaks##GpuProf")) ResetStats();
      if (!enabled) return;

      const Snapshot snap = GetSnapshot();
      const float budget_ms = 16.6667f;
      const float total_ms = snap.d11[S11_TotalGpu].valid ? snap.d11[S11_TotalGpu].avg_ms : 0.f;
      const float dxr_ms = snap.d12[S12_DxrTotal].valid ? snap.d12[S12_DxrTotal].avg_ms : 0.f;
      const float d11_only = (std::max)(0.f, total_ms - dxr_ms);

      ImGui::Text("GPU Busy: %.2f ms / 16.67 ms (%.0f%%) | D3D11: %.2f ms | DXR 1.1: %.2f ms | Headroom: %.2f ms",
         total_ms, total_ms * (100.f / budget_ms), d11_only, dxr_ms, budget_ms - total_ms);
      auto percentiles = [](const char* name, const Percentiles& p)
      {
         if (p.samples > 0) ImGui::Text("%-32s p50 %5.2f ms  p95 %5.2f ms", name, p.p50_ms, p.p95_ms);
      };
      percentiles("Total GPU Frame", snap.total_gpu_pct);
      percentiles("Refl Wait", snap.dxr_refl_wait_pct);
      percentiles("Refl Start Delay", snap.refl_start_delay_pct);
      percentiles("Refl Resume Delay", snap.refl_resume_delay_pct);

      if (ImGui::TreeNodeEx("Engine vs. Luma Pipeline Stages (avg / max ms)", ImGuiTreeNodeFlags_DefaultOpen))
      {
         for (uint32_t i = 0; i < S11_Count; i++)
         {
            const auto& m = snap.d11[i];
            if (!m.valid) continue;
            ImGui::Text("%-32s %5.2f ms  (max %5.2f)", kD3D11Names[i], m.avg_ms, m.max_ms);
         }
         ImGui::TreePop();
      }

      if (ImGui::TreeNodeEx("D3D12 DXR 1.1 Sub-Passes (avg / max ms)", ImGuiTreeNodeFlags_DefaultOpen))
      {
         for (uint32_t i = 0; i < S12_Count; i++)
         {
            const auto& m = snap.d12[i];
            if (!m.valid) continue;
            ImGui::Text("%-32s %5.2f ms  (max %5.2f)", kD3D12Names[i], m.avg_ms, m.max_ms);
         }
         ImGui::TreePop();
      }
   }
}
