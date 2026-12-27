#pragma once

#include "constant_watch.h"
#include <cmath>

// Light shafts (god rays): the same passes with shaders that take more samples on the artists' falloff, so there are no steps. Length, brightness and colour are the original's.
// An extra pass at the end gives the rays more contrast against the gaps between them.
namespace LightShafts
{
   constexpr uint32_t mask_hash = 0x3CC880F7, radial1_hash = 0xA8705B8E, radial2_hash = 0x732D11CD;

   inline bool enabled = true;
   inline float contrast = 1.5f;
   inline std::atomic<uint32_t> draws = 0;

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      com_ptr<ID3D11Texture2D> copy;
      com_ptr<ID3D11ShaderResourceView> copy_srv;
      com_ptr<ID3D11Texture2D> history;
      com_ptr<ID3D11ShaderResourceView> history_srv;
      com_ptr<ID3D11Buffer> settings;
      com_ptr<ID3D11Buffer> jitter_cb;
      float last_jitter[2] = { FLT_MAX, FLT_MAX };
      float last_light_pos[3] = { 0.f, 0.f, 0.f };
      bool has_last_light_pos = false;
      uint64_t last_history_record_frame = 0;
      uint32_t last_history_present_frame = 0;
      bool has_history = false;
      bool scene_changed_reset = false;
   };

   inline void NotifySceneChanged(DeviceState& state)
   {
      state.scene_changed_reset = true;
   }

   inline void RegisterShaders()
   {
      constexpr auto type = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Light Shaft Mask"), ShaderDefinition{ "Luma_BR_LightShaftMask", type });
      // Different on purpose: the gaps between the samples of one are filled by the other
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Light Shaft Radial 1"), ShaderDefinition{ "Luma_BR_LightShaftRadial", type, nullptr, "main", { { "SAMPLES", "24" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Light Shaft Radial 2"), ShaderDefinition{ "Luma_BR_LightShaftRadial", type, nullptr, "main", { { "SAMPLES", "32" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Light Shaft Contrast"), ShaderDefinition{ "Luma_BR_LightShaftContrast", type });
   }

   // Swaps the shader of a draw as long as it exists (and binds DLAA depth jitter on b1 for LightShaftMask!)
   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, float depth_jitter_x = 0.f, float depth_jitter_y = 0.f)
      {
         if (!enabled || (shader_hash != mask_hash && shader_hash != radial1_hash && shader_hash != radial2_hash)) return;
         const com_ptr<ID3D11PixelShader> ours = FindPixelShader(device_data, shader_hash == mask_hash ? CompileTimeStringHash("BR Light Shaft Mask") : shader_hash == radial1_hash ? CompileTimeStringHash("BR Light Shaft Radial 1") : CompileTimeStringHash("BR Light Shaft Radial 2"));
         if (!ours) return;
         new_context->PSGetShader(&original, nullptr, nullptr);
         new_context->PSSetShader(ours.get(), nullptr, 0);
         context = new_context;
         if (shader_hash == mask_hash && device)
         {
            if (!state.jitter_cb)
            {
               const CD3D11_BUFFER_DESC desc(16, D3D11_BIND_CONSTANT_BUFFER);
               device->CreateBuffer(&desc, nullptr, &state.jitter_cb);
            }
            if (state.jitter_cb)
            {
               if (state.last_jitter[0] != depth_jitter_x || state.last_jitter[1] != depth_jitter_y)
               {
                  const float jdata[4] = { depth_jitter_x, depth_jitter_y, 0.f, 0.f };
                  context->UpdateSubresource(state.jitter_cb.get(), 0, nullptr, jdata, 0, 0);
                  state.last_jitter[0] = depth_jitter_x;
                  state.last_jitter[1] = depth_jitter_y;
               }
               context->PSGetConstantBuffers(1, 1, &original_cb1);
               ID3D11Buffer* cb = state.jitter_cb.get();
               context->PSSetConstantBuffers(1, 1, &cb);
               bound_cb1 = true;
            }
         }
         draws++;
      }
      ~Scope()
      {
         if (!context) return;
         context->PSSetShader(original.get(), nullptr, 0);
         if (bound_cb1)
         {
            ID3D11Buffer* cb = original_cb1.get();
            context->PSSetConstantBuffers(1, 1, &cb);
         }
      }
      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change
      com_ptr<ID3D11PixelShader> original;
      com_ptr<ID3D11Buffer> original_cb1;
      bool bound_cb1 = false;
   };

   // After the last pass, inside of its scope: that puts the shader back
   inline void AddContrast(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, std::function<void()>* original_draw, bool dlaa_jittered = false)
   {
      if (shader_hash != radial2_hash || (contrast == 1.f && !dlaa_jittered)) return;
      const com_ptr<ID3D11PixelShader> shader = FindPixelShader(device_data, CompileTimeStringHash("BR Light Shaft Contrast"));
      com_ptr<ID3D11RenderTargetView> target;
      context->OMGetRenderTargets(1, &target, nullptr);
      if (!shader || !target) return;
      com_ptr<ID3D11Resource> resource;
      target->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(resource->QueryInterface(&texture))) return;
      D3D11_RENDER_TARGET_VIEW_DESC view;
      target->GetDesc(&view);
      D3D11_TEXTURE2D_DESC desc, copy_desc = {};
      texture->GetDesc(&desc);
      if (view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || view.Texture2D.MipSlice != 0 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1) return;
      bool resized = false;
      if (state.copy) state.copy->GetDesc(&copy_desc);
      if (copy_desc.Width != desc.Width || copy_desc.Height != desc.Height || copy_desc.Format != desc.Format || !state.copy_srv || !state.history_srv)
      {
         state.copy = nullptr;
         state.copy_srv = nullptr;
         state.history = nullptr;
         state.history_srv = nullptr;
         const CD3D11_TEXTURE2D_DESC new_desc(desc.Format, desc.Width, desc.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE);
         const CD3D11_SHADER_RESOURCE_VIEW_DESC new_view(D3D11_SRV_DIMENSION_TEXTURE2D, view.Format, 0, 1);
         if (FAILED(device->CreateTexture2D(&new_desc, nullptr, &state.copy)) || FAILED(device->CreateShaderResourceView(state.copy.get(), &new_view, &state.copy_srv)) ||
             FAILED(device->CreateTexture2D(&new_desc, nullptr, &state.history)) || FAILED(device->CreateShaderResourceView(state.history.get(), &new_view, &state.history_srv)))
            return;
         resized = true;
      }
      if (!state.settings)
      {
         const CD3D11_BUFFER_DESC settings_desc(16, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&settings_desc, nullptr, &state.settings))) return;
      }
      const uint64_t rec_frame = HDROutput::record_frame_counter.load(std::memory_order_relaxed);
      const uint32_t pres_frame = cb_luma_global_settings.FrameIndex;
      bool camera_cut = state.scene_changed_reset;
      state.scene_changed_reset = false;
      {
         com_ptr<ID3D11Buffer> cb0;
         context->PSGetConstantBuffers(0, 1, &cb0);
         float lpos[4] = {};
         if (cb0 && ConstantWatch::Get(cb0.get(), sizeof(lpos), lpos))
         {
            if (state.has_last_light_pos)
            {
               const float dx = std::fabs(lpos[0] - state.last_light_pos[0]);
               const float dy = std::fabs(lpos[1] - state.last_light_pos[1]);
               const float dz = std::fabs(lpos[2] - state.last_light_pos[2]);
               if (dx > 0.35f || dy > 0.35f || dz > 0.05f) camera_cut = true;
            }
            state.last_light_pos[0] = lpos[0];
            state.last_light_pos[1] = lpos[1];
            state.last_light_pos[2] = lpos[2];
            state.has_last_light_pos = true;
         }
         else
         {
            state.has_last_light_pos = false;
         }
      }
      const bool consecutive_frame = state.has_history
         && (rec_frame == state.last_history_record_frame + 1)
         && (pres_frame - state.last_history_present_frame <= 2u);
      const bool valid_history = dlaa_jittered && !resized && !camera_cut && consecutive_frame;
      const float temporal_alpha = valid_history ? 0.25f : 1.f;
      const float values[4] = { contrast, temporal_alpha, 0.f, 0.f };
      context->UpdateSubresource(state.settings.get(), 0, nullptr, values, 0, 0);
      context->CopySubresourceRegion(state.copy.get(), 0, 0, 0, 0, texture.get(), 0, nullptr);

      com_array<ID3D11ShaderResourceView, 2> original_srvs;
      com_ptr<ID3D11Buffer> original_buffer;
      context->PSGetShaderResources(0, 2, &original_srvs[0]);
      context->PSGetConstantBuffers(1, 1, &original_buffer);
      ID3D11ShaderResourceView* srvs[2] = { state.copy_srv.get(), valid_history ? state.history_srv.get() : state.copy_srv.get() };
      ID3D11Buffer* buffer = state.settings.get();
      context->PSSetShaderResources(0, 2, srvs);
      context->PSSetConstantBuffers(1, 1, &buffer);
      context->PSSetShader(shader.get(), nullptr, 0);
      (*original_draw)();
      ID3D11ShaderResourceView* restore_srvs[2] = { original_srvs[0].get(), original_srvs[1].get() };
      buffer = original_buffer.get();
      context->PSSetShaderResources(0, 2, restore_srvs);
      context->PSSetConstantBuffers(1, 1, &buffer);

      if (dlaa_jittered)
      {
         context->CopySubresourceRegion(state.history.get(), 0, 0, 0, 0, texture.get(), 0, nullptr);
         state.last_history_record_frame = rec_frame;
         state.last_history_present_frame = pres_frame;
         state.has_history = true;
      }
      else
      {
         state.has_history = false;
      }
   }
}
