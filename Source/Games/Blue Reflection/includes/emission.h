#pragma once
#include "render_scale.h"

// For HDR: the light that surfaces give off by themselves (crystals, corals, leaves and signs of the Heartscape, enemies), so that the final composite can make them glow.
// The game's emissive materials write it into the GBuffer, and the deferred lighting adds it to the light. It is picked up there, in front of a black scene, and follows the scene from then on:
//  - Capture: the geometry of the lighting draw once more, with a shader that only outputs the emission ("Luma_BR_Emission").
//  - The game's fog shader on that. What it adds by itself (measured with black) is subtracted.
//  - Resolve: right before the composite, without what has been covered since.
// Frames without emissive materials skip all of it.
namespace Emission
{
   constexpr uint32_t lighting_hash = 0x130D9397, fog_hash = 0xF6D20502;
   constexpr uint32_t material_hashes[] = {
      0x13AE4186, 0x72F5A126, 0x7E470D8A, 0x9240AB1E, 0x14C60A24, 0x6ECEE67E, 0x9796845F, 0xBD4AD474, 0x4591B73F, 0xFB59F277, // Pixel shaders of "pbb-em*_gb": surroundings
      0x4D2B3163, 0xE688B968, 0x7CA3E54F, 0x6F45C1FC, 0x3152B1FA, 0x6A383820, 0xBB8230A2, 0x7F13A3AA // Of "pbb-*em*_dsgb": enemies and bosses
   };
   constexpr UINT composite_slot = 24; // 0 to 23 are for the game and depth of field
   constexpr UINT mip_count = 7; // For depth of field

   inline std::atomic<uint32_t> captures = 0, fogs = 0, resolves = 0;

   // Render target of our own
   struct Texture
   {
      com_ptr<ID3D11Texture2D> texture;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11ShaderResourceView> srv;
      UINT width = 0, height = 0;

      bool Resize(ID3D11Device* device, UINT new_width, UINT new_height, UINT mips = 1)
      {
         if (srv && width == new_width && height == new_height) return true;
         *this = {};
         const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R16G16B16A16_FLOAT, new_width, new_height, 1, mips, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, 1, 0, mips > 1 ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0);
         if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) || FAILED(device->CreateRenderTargetView(texture.get(), nullptr, &rtv)) || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, &srv))) return false;
         width = new_width;
         height = new_height;
         return true;
      }
   };

   struct DeviceState
   {
      Texture surface, fogged, lights;
      com_ptr<ID3D11BlendState> subtract;
      bool has_materials = false, captured = false, has_fog = false; // In this frame
   };

   inline void RegisterShaders()
   {
      constexpr auto type = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Emission Capture"), ShaderDefinition{ "Luma_BR_Emission", type, nullptr, "main", { { "CAPTURE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Emission Resolve"), ShaderDefinition{ "Luma_BR_Emission", type });
   }

   // Puts the targets, blending, shader and second texture of a draw back
   struct Scope
   {
      Scope(ID3D11DeviceContext* new_context) : context(new_context)
      {
         context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
         context->OMGetBlendState(&blend, factor, &sample_mask);
         context->PSGetShader(&shader, nullptr, nullptr);
         context->PSGetShaderResources(1, 1, &srv);
      }
      ~Scope()
      {
         ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) targets[i] = rtvs[i].get();
         context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, dsv.get());
         context->OMSetBlendState(blend.get(), factor, sample_mask);
         context->PSSetShader(shader.get(), nullptr, 0);
         ID3D11ShaderResourceView* const original = srv.get();
         context->PSSetShaderResources(1, 1, &original);
      }
      Scope(const Scope&) = delete;

      // Of the first target, 0 if it isn't a plain texture
      std::pair<UINT, UINT> GetSize() const
      {
         com_ptr<ID3D11Resource> resource;
         com_ptr<ID3D11Texture2D> texture;
         if (rtvs[0]) rtvs[0]->GetResource(&resource);
         if (!resource || FAILED(resource->QueryInterface(&texture))) return {};
         D3D11_TEXTURE2D_DESC desc;
         texture->GetDesc(&desc);
         return desc.SampleDesc.Count == 1 ? std::pair(desc.Width, desc.Height) : std::pair(0u, 0u);
      }

      ID3D11DeviceContext* context;
      com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      com_ptr<ID3D11DepthStencilView> dsv;
      com_ptr<ID3D11BlendState> blend;
      com_ptr<ID3D11PixelShader> shader;
      com_ptr<ID3D11ShaderResourceView> srv;
      FLOAT factor[4];
      UINT sample_mask;
   };

   // Before every draw of the game. Draws extra, and leaves the game's draw and state alone
   inline void OnDraw(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, std::function<void()>* original_draw)
   {
      constexpr FLOAT black[4] = {};
      if (shader_hash == lighting_hash)
      {
         if (!state.has_materials) return;
         const com_ptr<ID3D11PixelShader> capture = FindPixelShader(device_data, CompileTimeStringHash("BR Emission Capture"));
         const Scope scope(context);
         const auto [width, height] = scope.GetSize();
         if (!capture || width == 0 || !state.surface.Resize(device, width, height)) return;
         if (!state.captured) context->ClearRenderTargetView(state.surface.rtv.get(), black);
         ID3D11RenderTargetView* const target = state.surface.rtv.get();
         context->OMSetRenderTargets(1, &target, scope.dsv.get()); // With the game's stencil test: only surfaces that this pass lights
         context->OMSetBlendState(nullptr, nullptr, scope.sample_mask);
         context->PSSetShader(capture.get(), nullptr, 0);
         (*original_draw)();
         state.captured = true;
         captures++;
      }
      else if (shader_hash == fog_hash)
      {
         if (!state.captured || state.has_fog) return;
         const Scope scope(context);
         const auto [width, height] = scope.GetSize();
         if (width != state.surface.width || height != state.surface.height || !state.fogged.Resize(device, width, height)) return;
         if (!state.subtract)
         {
            D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(CD3D11_DEFAULT());
            desc.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_REV_SUBTRACT, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_REV_SUBTRACT, D3D11_COLOR_WRITE_ENABLE_ALL };
            if (FAILED(device->CreateBlendState(&desc, &state.subtract))) return;
         }
         context->ClearRenderTargetView(state.fogged.rtv.get(), black);
         ID3D11RenderTargetView* const target = state.fogged.rtv.get();
         context->OMSetRenderTargets(1, &target, scope.dsv.get());
         ID3D11ShaderResourceView* scene = state.surface.srv.get();
         context->PSSetShaderResources(1, 1, &scene);
         context->OMSetBlendState(nullptr, nullptr, scope.sample_mask);
         (*original_draw)();
         scene = nullptr; // Reads as black
         context->PSSetShaderResources(1, 1, &scene);
         context->OMSetBlendState(state.subtract.get(), nullptr, scope.sample_mask);
         (*original_draw)();
         state.has_fog = true;
         fogs++;
      }
      else if (!state.has_materials && std::find(std::begin(material_hashes), std::end(material_hashes), shader_hash) != std::end(material_hashes))
      {
         state.has_materials = true;
      }
   }

   // Right before the composite, with its textures bound. Changes more state than it puts back. Returns the texture for "composite_slot", null if nothing gives off light
   inline ID3D11ShaderResourceView* Resolve(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, ID3D11VertexShader* vs, UINT width, UINT height)
   {
      if (!state.captured) return nullptr;
      if (state.surface.width != width || state.surface.height != height)
      {
         if (!RenderScale::IsActive() || state.surface.width != RenderScale::render_width || state.surface.height != RenderScale::render_height) return nullptr;
         width = state.surface.width; // The composite enlarges it
         height = state.surface.height;
      }
      const com_ptr<ID3D11PixelShader> resolve = FindPixelShader(device_data, CompileTimeStringHash("BR Emission Resolve"));
      if (!resolve || !state.lights.Resize(device, width, height, mip_count)) return nullptr;
      context->OMSetRenderTargets(0, nullptr, nullptr);
      ID3D11ShaderResourceView* const surface = state.surface.srv.get();
      context->PSSetShaderResources(4, 1, &surface);
      DrawCustomPixelShader(context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), device_data.sampler_state_linear.get(), vs, resolve.get(), (state.has_fog ? state.fogged : state.surface).srv.get(), state.lights.rtv.get(), width, height, true, "BR Emission Resolve");
      context->OMSetRenderTargets(0, nullptr, nullptr);
      context->GenerateMips(state.lights.srv.get());
      resolves++;
      return state.lights.srv.get();
   }

   inline void OnPresent(DeviceState& state)
   {
      state.has_materials = state.captured = state.has_fog = false;
   }
}
