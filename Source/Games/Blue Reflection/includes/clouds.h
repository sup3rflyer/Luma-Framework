#pragma once

// Clouds: the game makes a texture of cloud heights out of noise in every frame, and stretches it over the whole sky. Up to 40 pixels share one of its texels, so the clouds have steps and corners.
// Ours makes the heights for every pixel from the same noise and the same settings. For that, the pass with the heights is remembered.
namespace Clouds
{
   constexpr uint32_t height_hash = 0x25A4CF48, plane_hash = 0x27591952;

   inline bool enabled = true;
   inline bool skip_dead_height = true;
   inline std::atomic<uint32_t> draws = 0, skipped_height_passes = 0;

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      com_ptr<ID3D11ShaderResourceView> noise;
      com_ptr<ID3D11Resource> heights; // What they were drawn to
      com_ptr<ID3D11Buffer> settings; // A copy: the game may use its buffer for something else by then
      bool plane_engaged_this_frame = false;
      bool plane_engaged_last_frame = false;
   };

   inline void RegisterShaders()
   {
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Cloud Plane"), ShaderDefinition{ "Luma_BR_CloudPlane", reshade::api::pipeline_subobject_type::pixel_shader });
   }

   // Before the pass with the heights. Returns true if the game's dead cloudheight pass (0x25A4CF48) can be skipped
   inline bool Remember(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state)
   {
      state.plane_engaged_last_frame = state.plane_engaged_this_frame;
      state.plane_engaged_this_frame = false;
      state.noise = nullptr;
      state.heights = nullptr;
      if (!enabled) return false;
      com_ptr<ID3D11RenderTargetView> target;
      com_ptr<ID3D11Buffer> buffer;
      com_ptr<ID3D11ShaderResourceView> noise;
      context->OMGetRenderTargets(1, &target, nullptr);
      context->PSGetConstantBuffers(0, 1, &buffer);
      context->PSGetShaderResources(0, 1, &noise);
      if (!target || !buffer || !noise) return false;
      D3D11_BUFFER_DESC desc, copy_desc = {};
      buffer->GetDesc(&desc);
      if (desc.ByteWidth < 64) return false;
      if (state.settings) state.settings->GetDesc(&copy_desc);
      if (copy_desc.ByteWidth != desc.ByteWidth)
      {
         state.settings = nullptr;
         const CD3D11_BUFFER_DESC new_desc(desc.ByteWidth, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&new_desc, nullptr, &state.settings))) return false;
      }
      context->CopyResource(state.settings.get(), buffer.get());
      target->GetResource(&state.heights);
      state.noise = noise;
      if (skip_dead_height && state.plane_engaged_last_frame && FindPixelShader(device_data, CompileTimeStringHash("BR Cloud Plane")))
      {
         skipped_height_passes++;
         return true;
      }
      return false;
   }

   // Swaps the shader of the draw, and adds what it needs, as long as it exists
   struct Scope
   {
      Scope(ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash)
      {
         if (shader_hash != plane_hash || !enabled || !state.noise || !state.heights || !state.settings) return;
         com_ptr<ID3D11ShaderResourceView> heights;
         new_context->PSGetShaderResources(0, 1, &heights);
         if (!heights) return;
         com_ptr<ID3D11Resource> resource;
         heights->GetResource(&resource);
         if (resource.get() != state.heights.get()) return; // Not made by the pass that was remembered
         const com_ptr<ID3D11PixelShader> ours = FindPixelShader(device_data, CompileTimeStringHash("BR Cloud Plane"));
         if (!ours) return;
         new_context->PSGetShader(&shader, nullptr, nullptr);
         new_context->PSGetShaderResources(1, 1, &srv);
         new_context->PSGetConstantBuffers(1, 1, &buffer);
         ID3D11ShaderResourceView* const noise = state.noise.get();
         ID3D11Buffer* const settings = state.settings.get();
         new_context->PSSetShader(ours.get(), nullptr, 0);
         new_context->PSSetShaderResources(1, 1, &noise);
         new_context->PSSetConstantBuffers(1, 1, &settings);
         context = new_context;
         state.plane_engaged_this_frame = true;
         draws++;
      }
      ~Scope()
      {
         if (!context) return;
         ID3D11ShaderResourceView* const original_srv = srv.get();
         ID3D11Buffer* const original_buffer = buffer.get();
         context->PSSetShader(shader.get(), nullptr, 0);
         context->PSSetShaderResources(1, 1, &original_srv);
         context->PSSetConstantBuffers(1, 1, &original_buffer);
      }
      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change
      com_ptr<ID3D11PixelShader> shader;
      com_ptr<ID3D11ShaderResourceView> srv;
      com_ptr<ID3D11Buffer> buffer;
   };
}
