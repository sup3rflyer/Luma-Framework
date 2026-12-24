#pragma once

// Bloom: the game's blurs everything above a threshold by a small, fixed amount. Ours is made out of the finished one right before the final composite reads it:
// a part of its light goes into wider and wider layers, so it fades out softly. The same amount of light, the same colours, and the game's own weight.
namespace Bloom
{
   constexpr UINT bloom_slot = 9; // Of the final composite
   constexpr UINT layers = 4;
   constexpr float shares[layers] = { 0.4f, 0.28f, 0.2f, 0.12f }; // How the spread light is divided, from narrow to wide

   inline bool enabled = true;
   inline float spread = 0.5f; // Share of the light that leaves the game's narrow halo
   inline std::atomic<uint32_t> draws = 0;

   struct Layer
   {
      com_ptr<ID3D11ShaderResourceView> srv;
      com_ptr<ID3D11UnorderedAccessView> uav;
      UINT width = 0, height = 0;
   };

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      Layer halves[layers], sums[layers]; // The first of the sums is the result, at twice the size of the game's bloom
      com_ptr<ID3D11Buffer> settings;
      UINT width = 0, height = 0;
   };

   inline void RegisterShaders()
   {
      constexpr auto type = reshade::api::pipeline_subobject_type::compute_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Bloom Halve"), ShaderDefinition{ "Luma_BR_Bloom", type, nullptr, "main", { { "STEP", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Bloom Add"), ShaderDefinition{ "Luma_BR_Bloom", type, nullptr, "main", { { "STEP", "1" } } });
   }

   inline bool Create(ID3D11Device* device, Layer& layer, UINT width, UINT height)
   {
      layer = {};
      const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture))) return false;
      layer.width = width;
      layer.height = height;
      return SUCCEEDED(device->CreateShaderResourceView(texture.get(), nullptr, &layer.srv)) && SUCCEEDED(device->CreateUnorderedAccessView(texture.get(), nullptr, &layer.uav));
   }

   inline bool Create(ID3D11Device* device, DeviceState& state, UINT width, UINT height)
   {
      if (state.settings && state.width == width && state.height == height) return true;
      state = {};
      const CD3D11_BUFFER_DESC settings_desc(16, D3D11_BIND_CONSTANT_BUFFER);
      for (UINT i = 0; i < layers; i++)
      {
         if (!Create(device, state.halves[i], (std::max)(width >> (i + 1), 1u), (std::max)(height >> (i + 1), 1u))) return false;
         if (!Create(device, state.sums[i], i ? (std::max)(width >> i, 1u) : width * 2, i ? (std::max)(height >> i, 1u) : height * 2)) return false;
      }
      if (FAILED(device->CreateBuffer(&settings_desc, nullptr, &state.settings))) return false;
      state.width = width;
      state.height = height;
      return true;
   }

   inline bool Spread(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, ID3D11ShaderResourceView* bloom, ID3D11ShaderResourceView* room_key_srv = nullptr)
   {
      const com_ptr<ID3D11ComputeShader> halve = FindComputeShader(device_data, CompileTimeStringHash("BR Bloom Halve")), add = FindComputeShader(device_data, CompileTimeStringHash("BR Bloom Add"));
      com_ptr<ID3D11Resource> resource;
      bloom->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      if (!halve || !add || FAILED(resource->QueryInterface(&texture))) return false;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      if (desc.Width < 32 || desc.Height < 32 || desc.Width > 4096 || desc.SampleDesc.Count != 1) return false; // Also the 1x1 texture that some scenes have instead
      if (!Create(device, state, desc.Width, desc.Height)) return false;

      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(context, device_data.uav_max_count);
      const auto Run = [&](ID3D11ComputeShader* shader, ID3D11ShaderResourceView* finer, ID3D11ShaderResourceView* coarser, ID3D11ShaderResourceView* key_srv, const Layer& output)
      {
         ID3D11ShaderResourceView* const inputs[3] = { finer, coarser, key_srv };
         ID3D11ShaderResourceView* const no_inputs[3] = {};
         ID3D11UnorderedAccessView* const uav = output.uav.get();
         ID3D11UnorderedAccessView* const no_uav = nullptr;
         context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
         context->CSSetShaderResources(0, 3, inputs);
         context->CSSetShader(shader, nullptr, 0);
         context->Dispatch((output.width + 7) / 8, (output.height + 7) / 8, 1);
         context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
         context->CSSetShaderResources(0, 3, no_inputs);
      };
      ID3D11Buffer* const settings = state.settings.get();
      ID3D11SamplerState* const sampler = device_data.sampler_state_linear.get();
      context->CSSetConstantBuffers(0, 1, &settings);
      context->CSSetSamplers(0, 1, &sampler);
      for (UINT i = 0; i < layers; i++) Run(halve.get(), i ? state.halves[i - 1].srv.get() : bloom, nullptr, nullptr, state.halves[i]);
      const float amount = std::clamp(spread, 0.f, 1.f);
      for (UINT i = layers; i-- > 0;)
      {
         const bool apply_key = (i == 0 && room_key_srv != nullptr);
         const float weights[4] = { i ? amount * shares[i - 1] : 1.f - amount, i == layers - 1 ? amount * shares[i] : 1.f, apply_key ? 1.f : 0.f, 0.f };
         context->UpdateSubresource(settings, 0, nullptr, weights, 0, 0);
         Run(add.get(), i ? state.halves[i - 1].srv.get() : bloom, i == layers - 1 ? state.halves[i].srv.get() : state.sums[i + 1].srv.get(), apply_key ? room_key_srv : nullptr, state.sums[i]);
      }
      compute_state.Restore(context);
      return true;
   }

   // Swaps the texture of the final composite as long as it exists
   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, ID3D11ShaderResourceView* room_key_srv = nullptr)
      {
         if (shader_hash != HDROutput::composite_hash || !enabled || spread <= 0.f) return;
         new_context->PSGetShaderResources(bloom_slot, 1, &original);
         if (!original || !Spread(device, new_context, device_data, state, original.get(), room_key_srv)) return;
         ID3D11ShaderResourceView* const ours = state.sums[0].srv.get();
         new_context->PSSetShaderResources(bloom_slot, 1, &ours);
         context = new_context;
         draws++;
      }
      ~Scope()
      {
         if (!context) return;
         ID3D11ShaderResourceView* const srv = original.get();
         context->PSSetShaderResources(bloom_slot, 1, &srv);
      }
      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change
      com_ptr<ID3D11ShaderResourceView> original;
   };
}
