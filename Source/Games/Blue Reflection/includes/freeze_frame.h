#pragma once

#include "hdr_output.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

// Upgrades low-resolution freeze-frame captures (cutscene freeze effects & school room-transition freeze frames,
// which the game downscales from 4K to 960x540 via 0x987DC89C into a B8G8R8A8_TYPELESS RT and then displays
// fullscreen via 0xE2A52FDE / 0x639234B9 / 0xC0F1085B / 0x60CE6F46) to full native resolution + HDR sidecar.
// Threads: the slots belong to the thread that records the frame, like the HDR sidecars that go with them. Only "OnClearTarget()" can come from any thread, see "key_mutex".
namespace FreezeFrame
{
   inline bool enabled = true;
   inline std::atomic<uint32_t> captures = 0;
   inline std::atomic<uint32_t> substitutions = 0;

   constexpr bool IsCaptureShader(uint32_t hash)
   {
      return hash == 0x987DC89Cu || hash == 0x5D15CFEEu || hash == 0xC08AEF45u || hash == 0x639234B9u;
   }

   constexpr bool IsDisplayShader(uint32_t hash)
   {
      switch (hash)
      {
      case 0xE2A52FDEu: // Layout UI / fullscreen sprite blit (used for room-transition & cutscene freeze frames)
      case 0x9458C19Au: // Layout UI alt
      case 0x987DC89Cu: // BLUE_REFLECTION ps#4 (2D copy)
      case 0x639234B9u: // ipu ps#1 (2D copy)
      case 0x60CE6F46u: // ipushading (7x7 Gaussian blur)
      case 0xC0F1085Bu: // PostEffectCrossFade
      case 0xBF0D8DF0u: // PostEffectWave
      case 0xD701336Bu: // PostEffectBlur
      case 0x46E7631Au: // PostEffectBlurOld
      case 0x5F60B7C7u: // PostEffectWaveOutside
      case 0xA7838016u: // PostEffectColor
      case 0xBFA9A843u: // PostEffectMonotone
      case 0x794A5AD0u: // PostEffectMonotone weighted
      case 0x857D9C94u: // PostEffectHue
      case 0x20A31303u: // PostEffectFade
         return true;
      default:
         return false;
      }
   }

   constexpr DXGI_FORMAT ConcreteSrvFormat(DXGI_FORMAT fmt)
   {
      switch (fmt)
      {
      case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
      case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
      default: return fmt;
      }
   }

   // Guards writes to "Slot::key", and reads of it from other threads. Never held during a D3D11 call, releasing something included
   inline std::mutex key_mutex;

   struct Slot
   {
      com_ptr<ID3D11Resource> key; // The game's low-res freeze-frame RT. Keeps its address from being reused by another texture, which would then show this picture
      com_ptr<ID3D11Texture2D> tex;
      com_ptr<ID3D11ShaderResourceView> srv;
      UINT width = 0, height = 0;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      uint64_t last_use = 0;
      uint64_t last_frame = 0;
      std::atomic<bool> valid = false;

      void SetKey(ID3D11Resource* resource)
      {
         com_ptr<ID3D11Resource> other = resource; // The old one is released after the lock
         const std::lock_guard lock(key_mutex);
         std::swap(key, other);
         valid = resource != nullptr;
      }

      void Reset(ID3D11Device* device)
      {
         if (device && tex) HDROutput::ReleaseSidecar(device, tex.get());
         SetKey(nullptr);
         srv.reset();
         tex.reset();
         width = height = 0;
         format = DXGI_FORMAT_UNKNOWN;
         last_use = 0;
         last_frame = 0;
      }
   };

   struct DeviceState
   {
      ID3D11Device* owner_device = nullptr;
      Slot slots[4];
      uint64_t frame_index = 0;
      uint64_t use_seq = 0;

      void ResetAll()
      {
         for (auto& s : slots) s.Reset(owner_device);
         owner_device = nullptr;
      }
   };

   inline DeviceState& Get()
   {
      static DeviceState* s = new DeviceState();
      return *s;
   }

   // Null for any device. Before the device's "HDROutput::DeviceState" goes away
   inline void OnDestroyDevice(ID3D11Device* device)
   {
      auto& st = Get();
      if (!device || st.owner_device == device)
         st.ResetAll();
   }

   inline void OnClearTarget(ID3D11Resource* resource)
   {
      if (!resource) return;
      auto& st = Get();
      if (std::none_of(std::begin(st.slots), std::end(st.slots), [](const Slot& s) { return s.valid.load(); })) return;
      const std::lock_guard lock(key_mutex);
      for (auto& s : st.slots)
      {
         if (s.key == resource)
            s.valid = false;
      }
   }

   // Once per frame, on the thread that records it
   inline void ResetFrameOnRecordThread()
   {
      auto& st = Get();
      st.frame_index++;
      if (!enabled)
      {
         if (st.owner_device) st.ResetAll();
         return;
      }
      // Reclaim unused shadow textures after ~10 seconds of idle
      for (auto& s : st.slots)
      {
         if (s.tex && st.frame_index > s.last_frame + 600u)
            s.Reset(st.owner_device);
      }
   }

   inline Slot* FindSlot(DeviceState& st, ID3D11Resource* key)
   {
      if (!key) return nullptr;
      for (auto& s : st.slots)
      {
         if (s.valid && s.key == key && s.tex && s.srv) return &s;
      }
      return nullptr;
   }

   inline void TryCapture(ID3D11Device* device, ID3D11DeviceContext* ctx, DeviceData& device_data, uint32_t shader_hash)
   {
      if (!enabled || !device || !ctx || !IsCaptureShader(shader_hash)) return;

      com_ptr<ID3D11RenderTargetView> rtv0;
      ctx->OMGetRenderTargets(1, &rtv0, nullptr);
      if (!rtv0) return;

      com_ptr<ID3D11Resource> dst_res;
      rtv0->GetResource(&dst_res);
      if (!dst_res) return;

      // Never treat the swapchain back buffer as a low-res freeze-frame RT
      {
         const std::shared_lock lock(device_data.mutex);
         if (device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(dst_res.get()))) return;
      }

      com_ptr<ID3D11Texture2D> dst_tex;
      if (FAILED(dst_res->QueryInterface(&dst_tex)) || !dst_tex) return;
      D3D11_TEXTURE2D_DESC dst_desc = {};
      dst_tex->GetDesc(&dst_desc);
      // Target must be a mid-resolution downscaled capture RT (e.g. 960x540 or 1280x720, not tiny bloom/blur mips)
      if (dst_desc.SampleDesc.Count != 1u || dst_desc.Width < 480u || dst_desc.Height < 270u) return;

      com_ptr<ID3D11ShaderResourceView> srv0;
      ctx->PSGetShaderResources(0, 1, &srv0);
      if (!srv0) return;
      com_ptr<ID3D11Resource> src_res;
      srv0->GetResource(&src_res);
      if (!src_res || src_res.get() == dst_res.get()) return;

      com_ptr<ID3D11Texture2D> src_tex;
      if (FAILED(src_res->QueryInterface(&src_tex)) || !src_tex) return;
      D3D11_TEXTURE2D_DESC src_desc = {};
      src_tex->GetDesc(&src_desc);
      // Source must be significantly higher resolution than destination (e.g. 3840x2160 -> 960x540) with matching aspect ratio
      if (src_desc.SampleDesc.Count != 1u || src_desc.Width < 1280u || src_desc.Height < 720u) return;
      if (dst_desc.Width >= src_desc.Width || dst_desc.Height >= src_desc.Height) return;
      const float src_ar = float(src_desc.Width) / float(src_desc.Height);
      const float dst_ar = float(dst_desc.Width) / float(dst_desc.Height);
      if (std::fabs(src_ar - dst_ar) > 0.15f) return;

      auto& st = Get();
      if (st.owner_device && st.owner_device != device)
         st.ResetAll();
      st.owner_device = device;

      Slot* chosen = nullptr;
      for (auto& s : st.slots)
      {
         if (s.key == dst_res.get()) { chosen = &s; break; }
      }
      if (!chosen)
      {
         chosen = &st.slots[0];
         for (auto& s : st.slots)
         {
            if (!s.valid) { chosen = &s; break; }
            if (s.last_use < chosen->last_use) chosen = &s;
         }
      }

      if (!chosen->tex || !chosen->srv ||
          chosen->width != src_desc.Width || chosen->height != src_desc.Height || chosen->format != src_desc.Format)
      {
         chosen->Reset(device);
         D3D11_TEXTURE2D_DESC desc = {};
         desc.Width = src_desc.Width;
         desc.Height = src_desc.Height;
         desc.MipLevels = 1;
         desc.ArraySize = 1;
         desc.Format = src_desc.Format;
         desc.SampleDesc.Count = 1;
         desc.Usage = D3D11_USAGE_DEFAULT;
         desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

         com_ptr<ID3D11Texture2D> new_tex;
         if (FAILED(device->CreateTexture2D(&desc, nullptr, &new_tex)) || !new_tex) return;

         D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
         srv_desc.Format = ConcreteSrvFormat(src_desc.Format);
         srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         srv_desc.Texture2D.MipLevels = 1;
         com_ptr<ID3D11ShaderResourceView> new_srv;
         if (FAILED(device->CreateShaderResourceView(new_tex.get(), &srv_desc, &new_srv)) || !new_srv) return;

         chosen->tex = std::move(new_tex);
         chosen->srv = std::move(new_srv);
         chosen->width = src_desc.Width;
         chosen->height = src_desc.Height;
         chosen->format = src_desc.Format;
      }

      ctx->CopyResource(chosen->tex.get(), src_tex.get());
      HDROutput::CopySidecar(device, ctx, src_tex.get(), chosen->tex.get(), true);
      chosen->last_use = ++st.use_seq;
      chosen->last_frame = st.frame_index;
      chosen->SetKey(dst_res.get());
      captures.fetch_add(1, std::memory_order_relaxed);
   }

   // Transparently substitutes our full-resolution shadow SRV whenever a display/transition shader reads a tracked low-res freeze-frame RT.
   struct Scope
   {
      ID3D11DeviceContext* context = nullptr;
      com_array<ID3D11ShaderResourceView, 2> saved_srv;
      bool swapped[2] = { false, false };

      Scope(ID3D11Device* device, ID3D11DeviceContext* ctx, DeviceData& device_data, uint32_t shader_hash)
      {
         if (!enabled || !device || !ctx) return;

         // First check if this draw IS a downscaling freeze-frame capture (do not substitute on the capture itself)
         if (IsCaptureShader(shader_hash))
            TryCapture(device, ctx, device_data, shader_hash);

         if (!IsDisplayShader(shader_hash)) return;

         auto& st = Get();
         if (st.owner_device != device) return;

         bool any_valid = false;
         for (const auto& s : st.slots) { if (s.valid) { any_valid = true; break; } }
         if (!any_valid) return;

         // Verify the current render target is large enough to benefit (skip tiny downscale/mip targets) and isn't the key itself
         com_ptr<ID3D11RenderTargetView> rtv0;
         ctx->OMGetRenderTargets(1, &rtv0, nullptr);
         ID3D11Resource* dst_ptr = nullptr;
         com_ptr<ID3D11Resource> dst_res;
         if (rtv0)
         {
            rtv0->GetResource(&dst_res);
            dst_ptr = dst_res.get();
            com_ptr<ID3D11Texture2D> dst_tex;
            if (dst_res && SUCCEEDED(dst_res->QueryInterface(&dst_tex)) && dst_tex)
            {
               D3D11_TEXTURE2D_DESC ddesc = {};
               dst_tex->GetDesc(&ddesc);
               if (ddesc.Width < 1280u || ddesc.Height < 720u) return;
            }
         }

         const UINT check_slots = (shader_hash == 0xC0F1085Bu) ? 2u : 1u;
         com_ptr<ID3D11ShaderResourceView> cur[2];
         ctx->PSGetShaderResources(0, check_slots, &cur[0]);
         for (UINT i = 0; i < check_slots; i++)
         {
            if (!cur[i]) continue;
            com_ptr<ID3D11Resource> res;
            cur[i]->GetResource(&res);
            if (!res || res.get() == dst_ptr) continue;
            if (Slot* slot = FindSlot(st, res.get()))
            {
               saved_srv[i] = cur[i];
               ID3D11ShaderResourceView* hi_srv = slot->srv.get();
               ctx->PSSetShaderResources(i, 1, &hi_srv);
               HDROutput::TouchSidecar(device, slot->tex.get());
               slot->last_use = ++st.use_seq;
               slot->last_frame = st.frame_index;
               swapped[i] = true;
               context = ctx;
               substitutions.fetch_add(1, std::memory_order_relaxed);
            }
         }
      }

      ~Scope()
      {
         if (!context) return;
         for (UINT i = 0; i < 2; i++)
         {
            if (swapped[i])
            {
               ID3D11ShaderResourceView* orig = saved_srv[i].get();
               context->PSSetShaderResources(i, 1, &orig);
            }
         }
      }

      Scope(const Scope&) = delete;
   };
}
