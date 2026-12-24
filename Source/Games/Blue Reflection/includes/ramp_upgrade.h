#pragma once

#include "ramp_rebuild.h"
#include "ramp_shader_slots.h"

// Swaps the character shading ramps for 16 bit versions with their gradients rebuilt (see "ramp_rebuild.h").
// They are found through the shaders that sample them, so it doesn't matter how or when the game loads them, and nothing from the game is shipped with the mod.
// The replacement is attached to the game's own view, so it's reused by every draw and goes away together with it.
namespace RampUpgrade
{
   // {1D7A7A55-3B0F-4F0B-9E0E-6C1B0A5C2E11}
   inline constexpr GUID replacement_guid = { 0x1d7a7a55, 0x3b0f, 0x4f0b, { 0x9e, 0x0e, 0x6c, 0x1b, 0x0a, 0x5c, 0x2e, 0x11 } };
   // {1D7A7A55-3B0F-4F0B-9E0E-6C1B0A5C2E12}
   inline constexpr GUID checked_guid = { 0x1d7a7a55, 0x3b0f, 0x4f0b, { 0x9e, 0x0e, 0x6c, 0x1b, 0x0a, 0x5c, 0x2e, 0x12 } };
   // {1D7A7A55-3B0F-4F0B-9E0E-6C1B0A5C2E13}
   inline constexpr GUID tracked_guid = { 0x1d7a7a55, 0x3b0f, 0x4f0b, { 0x9e, 0x0e, 0x6c, 0x1b, 0x0a, 0x5c, 0x2e, 0x13 } };
   // {1D7A7A55-3B0F-4F0B-9E0E-6C1B0A5C2E14}
   inline constexpr GUID version_guid = { 0x1d7a7a55, 0x3b0f, 0x4f0b, { 0x9e, 0x0e, 0x6c, 0x1b, 0x0a, 0x5c, 0x2e, 0x14 } };

   inline std::atomic<uint32_t> upgraded_count = 0;
   inline std::atomic<uint32_t> any_ramp_modified = 0;
   inline std::atomic<uint32_t> frame_rebuilt_count = 0; // Since the last "TakeFrameRebuiltCount()", from both the pending queue and immediate contexts

   // For the hitch telemetry: ramps rebuilt since the last call. Call once per frame
   inline uint32_t TakeFrameRebuiltCount()
   {
      return frame_rebuilt_count.exchange(0u, std::memory_order_relaxed);
   }

   inline bool IsRamp(const D3D11_TEXTURE2D_DESC& desc, const D3D11_SHADER_RESOURCE_VIEW_DESC& view_desc)
   {
      const bool rgba8 = view_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || view_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || view_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || view_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
      // The game creates static ramps as D3D11_USAGE_DEFAULT (never DYNAMIC/STAGING) with CPUAccessFlags == 0.
      // Reject DYNAMIC/STAGING textures and any render-target/UAV textures; DEFAULT writes are tracked via OnTextureModified().
      const bool static_usage = (desc.Usage == D3D11_USAGE_IMMUTABLE || desc.Usage == D3D11_USAGE_DEFAULT) && desc.CPUAccessFlags == 0;
      // The game's ramps are 256x128 and 256x256. Shaders that aren't using a ramp have a small dummy texture bound instead.
      return rgba8 && static_usage && view_desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && desc.Width == 256 && desc.Height <= 256 && desc.MipLevels == 1 && desc.ArraySize == 1 && desc.SampleDesc.Count == 1
         && (desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS)) == 0;
   }

   inline uint32_t ReadVersion(ID3D11DeviceChild* obj)
   {
      if (!obj) return 0u;
      uint32_t ver = 0u;
      UINT sz = sizeof(ver);
      if (SUCCEEDED(obj->GetPrivateData(version_guid, &sz, &ver)) && sz == sizeof(ver))
         return ver;
      return 0u;
   }

   // Called when a texture is written via UpdateSubresource or Map(write). Fast no-op for non-ramp textures.
   inline void OnTextureModified(reshade::api::resource res)
   {
      if (res.handle == 0) return;
      auto* const d3d_res = reinterpret_cast<ID3D11Resource*>(res.handle);
      uint8_t tracked = 0;
      UINT sz = sizeof(tracked);
      if (FAILED(d3d_res->GetPrivateData(tracked_guid, &sz, &tracked)) || !tracked)
         return;
      const uint32_t next_ver = ReadVersion(d3d_res) + 1u;
      d3d_res->SetPrivateData(version_guid, sizeof(next_ver), &next_ver);
      any_ramp_modified.fetch_add(1u, std::memory_order_release);
   }

   struct Description
   {
      D3D11_TEXTURE2D_DESC texture;
      D3D11_SHADER_RESOURCE_VIEW_DESC view;
   };

   // A ramp that was copied by a deferred context. Its pixels can only be read once the immediate context executed that copy
   struct Pending
   {
      ID3D11Device* device; // Only to compare
      com_ptr<ID3D11ShaderResourceView> view;
      com_ptr<ID3D11Texture2D> staging;
      Description description;
      uint32_t initial_version = 0;
      uint32_t tries = 0;
   };
   constexpr uint32_t max_tries = 1000; // Then the command list with the copy was thrown away
   inline std::mutex pending_mutex;
   inline std::vector<Pending>& pending = *new std::vector<Pending>; // Never destroyed: the device can be gone by the time that the addon unloads
   inline std::atomic<uint32_t> pending_count = 0;
   // Rebuilding a ramp is CPU work on the thread of the immediate context, so a room full of new ramps is spread over frames.
   // Per frame and not only per call, because "ProcessPending()" also runs after every command list, so many times per frame.
   constexpr uint32_t max_rebuilds_per_frame = 2;
   inline uint32_t rebuild_frame_index = UINT32_MAX; // Guarded by "pending_mutex"
   inline uint32_t rebuilds_this_frame = 0; // Guarded by "pending_mutex"

   // Lets go of the ramps that still wait for a copy on this device
   inline void OnDestroyDevice(ID3D11Device* device)
   {
      std::vector<Pending> dropped; // Released after the lock
      const std::lock_guard lock(pending_mutex);
      const auto first = std::stable_partition(pending.begin(), pending.end(), [device](const Pending& item) { return item.device != device; });
      dropped.assign(std::make_move_iterator(first), std::make_move_iterator(pending.end()));
      pending.erase(first, pending.end());
      pending_count.store(uint32_t(pending.size()), std::memory_order_release);
   }

   // What is in the texture before the copy, to tell if it was executed
   inline std::vector<uint8_t> GetPlaceholder(size_t size)
   {
      std::vector<uint8_t> data(size);
      uint32_t value = 0x2545F491;
      for (uint8_t& byte : data) value = value * 1664525 + 1013904223, byte = uint8_t(value >> 24);
      return data;
   }

   // Copies the ramp into a texture that the CPU can read. Null if it isn't a ramp
   inline com_ptr<ID3D11Texture2D> Copy(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11ShaderResourceView* view, Description& description, bool placeholder, uint32_t* out_version = nullptr)
   {
      com_ptr<ID3D11Resource> resource;
      view->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      if (!resource || FAILED(resource->QueryInterface(&texture)))
         return nullptr;
      texture->GetDesc(&description.texture);
      view->GetDesc(&description.view);
      if (!IsRamp(description.texture, description.view))
         return nullptr;
      if (description.texture.Usage == D3D11_USAGE_DEFAULT)
      {
         const uint8_t tracked = 1;
         resource->SetPrivateData(tracked_guid, sizeof(tracked), &tracked);
      }
      if (out_version) *out_version = ReadVersion(resource.get());

      D3D11_TEXTURE2D_DESC staging_desc = description.texture;
      staging_desc.Usage = D3D11_USAGE_STAGING;
      staging_desc.BindFlags = 0;
      staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging_desc.MiscFlags = 0;
      const UINT pitch = staging_desc.Width * 4;
      const std::vector<uint8_t> initial = GetPlaceholder(placeholder ? size_t(pitch) * staging_desc.Height : 0);
      const D3D11_SUBRESOURCE_DATA data = { initial.data(), pitch, 0 };
      com_ptr<ID3D11Texture2D> staging;
      if (FAILED(device->CreateTexture2D(&staging_desc, placeholder ? &data : nullptr, &staging)))
         return nullptr;
      context->CopyResource(staging.get(), texture.get());
      return staging;
   }

   inline com_ptr<ID3D11ShaderResourceView> Create(ID3D11Device* device, const D3D11_MAPPED_SUBRESOURCE& mapped, const Description& description)
   {
      D3D11_TEXTURE2D_DESC desc = description.texture;
      const DXGI_FORMAT format = description.view.Format;
      const bool srgb = format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
      std::vector<uint16_t> pixels = RampRebuild::Rebuild(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch, desc.Width, desc.Height, srgb);
      if (format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
      {
         for (size_t i = 0; i < pixels.size(); i += 4)
            std::swap(pixels[i], pixels[i + 2]);
      }

      desc.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
      desc.Usage = D3D11_USAGE_IMMUTABLE;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags = 0;
      const D3D11_SUBRESOURCE_DATA data = { pixels.data(), UINT(desc.Width * 4 * sizeof(uint16_t)), 0 };
      com_ptr<ID3D11Texture2D> upgraded;
      com_ptr<ID3D11ShaderResourceView> upgraded_view;
      if (FAILED(device->CreateTexture2D(&desc, &data, &upgraded)) || FAILED(device->CreateShaderResourceView(upgraded.get(), nullptr, &upgraded_view)))
         return nullptr;
      upgraded_count++;
      frame_rebuilt_count.fetch_add(1u, std::memory_order_relaxed);
      return upgraded_view;
   }

   inline void Attach(ID3D11ShaderResourceView* view, ID3D11ShaderResourceView* replacement, uint32_t version = 0u)
   {
      const uint8_t checked = 1;
      replacement->SetPrivateData(checked_guid, sizeof(checked), &checked);
      view->SetPrivateData(version_guid, sizeof(version), &version);
      view->SetPrivateDataInterface(replacement_guid, replacement);
   }

   // Finishes the ramps that deferred contexts copied. Call on the thread of the immediate context, once per frame or whenever it executed a command list. Never waits for the GPU.
   // Rebuilds at most "max_rebuilds_per_frame" ramps, the others keep the original until a later frame
   inline void ProcessPending(ID3D11Device* device, ID3D11DeviceContext* immediate_context)
   {
      if (pending_count.load(std::memory_order_acquire) == 0)
         return;
      std::vector<Pending> work;
      uint32_t budget = 0;
      {
         const std::lock_guard lock(pending_mutex);
         if (rebuild_frame_index != cb_luma_global_settings.FrameIndex)
         {
            rebuild_frame_index = cb_luma_global_settings.FrameIndex;
            rebuilds_this_frame = 0;
         }
         if (rebuilds_this_frame >= max_rebuilds_per_frame)
            return;
         budget = max_rebuilds_per_frame - rebuilds_this_frame;
         work.swap(pending);
      }
      uint32_t rebuilds = 0;
      std::erase_if(work, [&](Pending& item)
         {
            if (item.device != device || rebuilds >= budget) // Waiting for its turn doesn't count as a try
               return false;
            const bool expired = ++item.tries > max_tries;
            D3D11_MAPPED_SUBRESOURCE mapped;
            const HRESULT hr = immediate_context->Map(item.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            bool copied = false;
            if (SUCCEEDED(hr))
            {
               const std::vector<uint8_t> placeholder = GetPlaceholder(size_t(item.description.texture.Width) * 4);
               copied = std::memcmp(mapped.pData, placeholder.data(), placeholder.size()) != 0;
               if (copied)
               {
                  com_ptr<ID3D11Resource> res;
                  item.view->GetResource(&res);
                  if (res && ReadVersion(res.get()) != item.initial_version)
                  {
                     item.view->SetPrivateData(checked_guid, 0, nullptr); // Source texture changed while copy was in flight
                  }
                  else
                  {
                     rebuilds++;
                     if (const com_ptr<ID3D11ShaderResourceView> replacement = Create(device, mapped, item.description))
                        Attach(item.view.get(), replacement.get(), item.initial_version);
                  }
               }
               immediate_context->Unmap(item.staging.get(), 0);
            }
            if (copied || (FAILED(hr) && hr != DXGI_ERROR_WAS_STILL_DRAWING))
               return true;
            if (expired)
               item.view->SetPrivateData(checked_guid, 0, nullptr); // The next draw with it tries again
            return expired;
         });
      const std::lock_guard lock(pending_mutex);
      rebuilds_this_frame += rebuilds;
      pending.insert(pending.end(), std::make_move_iterator(work.begin()), std::make_move_iterator(work.end()));
      pending_count.store(uint32_t(pending.size()), std::memory_order_release);
   }

   // Call before a draw with a pixel shader that might sample a ramp
   inline void OnDraw(ID3D11Device* device, ID3D11DeviceContext* context, uint32_t pixel_shader_hash)
   {
      const auto slot = ramp_shader_slots.find(pixel_shader_hash);
      if (slot == ramp_shader_slots.end())
         return;
      com_ptr<ID3D11ShaderResourceView> view;
      context->PSGetShaderResources(slot->second, 1, &view);
      if (!view)
         return;

      com_ptr<ID3D11ShaderResourceView> replacement;
      UINT size = sizeof(ID3D11ShaderResourceView*);
      view->GetPrivateData(replacement_guid, &size, &replacement);
      if (replacement && any_ramp_modified.load(std::memory_order_acquire) != 0u)
      {
         com_ptr<ID3D11Resource> res;
         view->GetResource(&res);
         if (res && ReadVersion(res.get()) != ReadVersion(view.get()))
         {
            // Underlying DEFAULT texture was modified via UpdateSubresource/Map; drop stale replacement and rebuild
            view->SetPrivateDataInterface(replacement_guid, nullptr);
            view->SetPrivateData(checked_guid, 0, nullptr);
            replacement = nullptr;
         }
      }
      if (!replacement)
      {
         uint8_t checked = 0;
         size = sizeof(checked);
         if (SUCCEEDED(view->GetPrivateData(checked_guid, &size, &checked)) && checked)
            return; // Not a ramp, or already one of ours
         checked = 1;
         view->SetPrivateData(checked_guid, sizeof(checked), &checked);
         const bool immediate = context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
         Description description;
         uint32_t version = 0u;
         com_ptr<ID3D11Texture2D> staging = Copy(device, context, view.get(), description, !immediate, &version);
         if (!staging)
            return;
         if (!immediate) // They can't read back. The original stays until "ProcessPending()" is done with it, a frame or two later
         {
            const std::lock_guard lock(pending_mutex);
            pending.push_back({ device, view, std::move(staging), description, version });
            pending_count.store(uint32_t(pending.size()), std::memory_order_release);
            return;
         }
         D3D11_MAPPED_SUBRESOURCE mapped;
         if (FAILED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) // Only stalls once per ramp, at load
            return;
         replacement = Create(device, mapped, description);
         context->Unmap(staging.get(), 0);
         if (!replacement)
            return;
         Attach(view.get(), replacement.get(), version);
      }
      ID3D11ShaderResourceView* const replacement_const = replacement.get();
      context->PSSetShaderResources(slot->second, 1, &replacement_const);
   }
}
