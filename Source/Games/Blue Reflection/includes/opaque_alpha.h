#pragma once
#include "draw_targets.h"

// R11G11B10_FLOAT has no alpha: it always reads as 1, in shaders and in blending. The RGBA16F textures that replace it do have one, and the game's passes write all sorts of values to it,
// which would then leak into passes that look at it (the generic copy shader 0x987DC89C discards pixels with a low source alpha, the water reads it from the refraction map, blends could use DEST_ALPHA).
// This keeps the alpha of the replacements at 1, like the original: draws never write it, clears set it to 1, and textures start with it.
namespace OpaqueAlpha
{
   // {4D4A9A0B-58E5-4C0E-9B0C-2A5B2E0F7C11}: on textures, 1 = not ours, 2 = ours but not filled yet, 3 = ours and filled
   constexpr GUID state_guid = { 0x4d4a9a0b, 0x58e5, 0x4c0e, { 0x9b, 0x0c, 0x2a, 0x5b, 0x2e, 0x0f, 0x7c, 0x11 } };
   constexpr uint8_t foreign = 1, unfilled = 2, filled = 3;

   inline bool enabled = false;

   using ClearResourceFn = void(*)(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* resource);
   using CopyResourceFn = void(*)(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, ID3D11Resource* source, ID3D11Resource* dest);
   inline ClearResourceFn on_clear_rtv = nullptr;
   inline CopyResourceFn on_copy_resource = nullptr;

   // Belongs to the device, see "GameDeviceData"
   struct BlendStates
   {
      struct Entry
      {
         com_ptr<ID3D11BlendState> original; // Keeps the key's address from being reused
         com_ptr<ID3D11BlendState> ours;
      };
      std::mutex mutex;
      std::map<std::pair<ID3D11BlendState*, uint32_t>, Entry> entries; // By the game's blend state and the slots to protect
   };

   inline uint8_t GetState(ID3D11Resource* resource, DeviceData& device_data)
   {
      uint8_t state = 0;
      UINT size = sizeof(state);
      if (SUCCEEDED(resource->GetPrivateData(state_guid, &size, &state)) && size == sizeof(state)) return state;
      {
         // Only the formats in "texture_upgrade_formats" are upgraded in place, and that is just R11G11B10_FLOAT. The finished image is upgraded through mirrors, which aren't in here
         const std::shared_lock lock(device_data.mutex);
         state = device_data.resource_upgrades.upgraded_resources.contains(reinterpret_cast<uint64_t>(resource)) ? unfilled : foreign;
      }
      resource->SetPrivateData(state_guid, sizeof(state), &state);
      return state;
   }

   inline void SetFilled(ID3D11Resource* resource)
   {
      resource->SetPrivateData(state_guid, sizeof(filled), &filled);
   }

   // New textures have no defined content, so nothing is lost by clearing them before their first draw
   inline void Fill(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* resource)
   {
      SetFilled(resource);
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(resource->QueryInterface(&texture))) return;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      for (UINT mip = 0; mip < desc.MipLevels; mip++)
      {
         const CD3D11_RENDER_TARGET_VIEW_DESC view_desc(desc.SampleDesc.Count > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R16G16B16A16_FLOAT, mip, 0, desc.ArraySize);
         com_ptr<ID3D11RenderTargetView> view;
         constexpr FLOAT color[4] = { 0.f, 0.f, 0.f, 1.f };
         if (SUCCEEDED(device->CreateRenderTargetView(resource, &view_desc, &view))) context->ClearRenderTargetView(view.get(), color);
      }
   }

   inline com_ptr<ID3D11BlendState> GetBlendState(ID3D11Device* device, BlendStates& blend_states, ID3D11BlendState* original, uint32_t slots)
   {
      const std::lock_guard lock(blend_states.mutex);
      BlendStates::Entry& entry = blend_states.entries[{ original, slots }];
      if (!entry.ours)
      {
         D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(CD3D11_DEFAULT());
         if (original)
         {
            entry.original = original;
            original->GetDesc(&desc);
         }
         if (!desc.IndependentBlendEnable)
         {
            std::fill(std::begin(desc.RenderTarget) + 1, std::end(desc.RenderTarget), desc.RenderTarget[0]);
            desc.IndependentBlendEnable = TRUE;
         }
         for (uint32_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
         {
            if ((slots & (1u << i)) != 0) desc.RenderTarget[i].RenderTargetWriteMask &= ~D3D11_COLOR_WRITE_ENABLE_ALPHA;
         }
         device->CreateBlendState(&desc, &entry.ours);
      }
      return entry.ours;
   }

   // Draws in place of the game if any target is one of ours
   inline bool Draw(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, BlendStates& blend_states, std::function<void()>* original_draw, DrawTargets* cached = nullptr)
   {
      if (!original_draw) return false;
      DrawTargets local;
      DrawTargets& targets = cached ? *cached : local;
      targets.Load(context);
      uint32_t slots = 0;
      for (uint32_t i = 0; i < targets.max_slot; i++)
      {
         if (!targets.resources[i]) continue;
         const uint8_t state = GetState(targets.resources[i].get(), device_data);
         if (state == foreign) continue;
         slots |= 1u << i;
         if (state == unfilled) Fill(device, context, targets.resources[i].get());
      }
      if (slots == 0) return false;

      com_ptr<ID3D11BlendState> original;
      FLOAT factor[4];
      UINT sample_mask;
      context->OMGetBlendState(&original, factor, &sample_mask);
      const com_ptr<ID3D11BlendState> ours = GetBlendState(device, blend_states, original.get(), slots);
      if (!ours) return false;
      context->OMSetBlendState(ours.get(), factor, sample_mask);
      (*original_draw)();
      context->OMSetBlendState(original.get(), factor, sample_mask);
      return true;
   }

   inline bool OnClearRenderTargetView(reshade::api::command_list* cmd_list, reshade::api::resource_view rtv, const float color[4], uint32_t rect_count, const reshade::api::rect* rects)
   {
      if (!enabled || rect_count != 0) return false;
      DeviceData* device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      auto* view = reinterpret_cast<ID3D11RenderTargetView*>(rtv.handle);
      if (!device_data || !view) return false;
      com_ptr<ID3D11Resource> resource;
      view->GetResource(&resource);
      if (!resource) return false;
      auto* context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
      if (on_clear_rtv && context)
      {
         com_ptr<ID3D11Device> device;
         context->GetDevice(&device);
         on_clear_rtv(device.get(), context, resource.get());
      }
      const uint8_t state = GetState(resource.get(), *device_data);
      if (state == foreign) return false;
      if (state == unfilled)
      {
         com_ptr<ID3D11Device> device;
         context->GetDevice(&device);
         Fill(device.get(), context, resource.get()); // This might only clear one of its mips or slices
      }
      const FLOAT opaque[4] = { color[0], color[1], color[2], 1.f };
      context->ClearRenderTargetView(view, opaque);
      return true;
   }

   // The source of a copy has the same format, so it's one of ours too
   inline bool OnCopyResource(reshade::api::command_list* cmd_list, reshade::api::resource source, reshade::api::resource dest)
   {
      DeviceData* device_data = enabled ? cmd_list->get_device()->get_private_data<DeviceData>() : nullptr;
      auto* src_resource = reinterpret_cast<ID3D11Resource*>(source.handle);
      auto* resource = reinterpret_cast<ID3D11Resource*>(dest.handle);
      if (device_data && src_resource && resource && on_copy_resource)
      {
         if (auto* context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native()))
         {
            com_ptr<ID3D11Device> device;
            context->GetDevice(&device);
            on_copy_resource(device.get(), context, *device_data, src_resource, resource);
         }
      }
      if (device_data && resource && GetState(resource, *device_data) == unfilled) SetFilled(resource);
      return false;
   }

   inline bool OnCopyTextureRegion(reshade::api::command_list* cmd_list, reshade::api::resource source, uint32_t source_subresource, const reshade::api::subresource_box* source_box, reshade::api::resource dest, uint32_t dest_subresource, const reshade::api::subresource_box* dest_box, reshade::api::filter_mode filter)
   {
      DeviceData* device_data = enabled ? cmd_list->get_device()->get_private_data<DeviceData>() : nullptr;
      auto* resource = reinterpret_cast<ID3D11Resource*>(dest.handle);
      if (device_data && resource && GetState(resource, *device_data) == unfilled)
      {
         auto* context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
         com_ptr<ID3D11Device> device;
         context->GetDevice(&device);
         Fill(device.get(), context, resource); // The region might not cover all of it
      }
      return false;
   }

   // After "CoreMain()", so that Luma's own handlers come first
   inline void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::clear_render_target_view>(OnClearRenderTargetView);
      reshade::register_event<reshade::addon_event::copy_resource>(OnCopyResource);
      reshade::register_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
   }

   inline void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::clear_render_target_view>(OnClearRenderTargetView);
      reshade::unregister_event<reshade::addon_event::copy_resource>(OnCopyResource);
      reshade::unregister_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
   }
}
