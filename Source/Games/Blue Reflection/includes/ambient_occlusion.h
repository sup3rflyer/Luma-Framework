#pragma once

#include "constant_watch.h"
#include <cmath>

// Ambient occlusion and one bounce of light, instead of the game's AO (package "hbao", smeared dark bands along walls and around feet).
//  - The game multiplies its AO into the occlusion of the material (alpha of the albedo in the GBuffer). That one draw is left out, everything before it still runs.
//  - Right before the deferred lighting of the scene everything that we need is bound: depth, GBuffer, ambient light, shadow mask and the main lights. Ours is made there and multiplied into the same alpha.
//    The bounce light is added to the ambient light, so the game's own shaders put it on surfaces, characters and skin. It comes from the lit surfaces of the same frame, so nothing trails behind.
//  - Radius, strength, darkest value and the distance where it ends are read from the game's constants.
// If the lighting pass doesn't follow (a scene type that was never seen), the game's AO comes back from the next frame on.
namespace AmbientOcclusion
{
   constexpr uint32_t depth_downscale_hash = 0x0BB63901, game_hash = 0xDEA3D80A, apply_hash = 0x4E06C8C4, lighting_hash = 0x130D9397;
   constexpr uint32_t cs_blur_h_hash = 0xABA2A9AD, cs_blur_v_hash = 0x044C88E9, ao_copy_hash = 0x987DC89C;
   constexpr UINT levels = 5, first_input = 4, input_count = 6; // Inputs of the lighting pass: depth, GBuffer 0 to 3, ambient light with the shadow mask in alpha
   constexpr UINT pause = 600; // Frames

   inline bool enabled = true;
   inline bool contact_shadows = true;
   inline bool skip_dead_hbao = true; // Skip the 5 dead native HBAO passes (depth downscale, HBAO main, CS H/V blur, GBuffer0 copy) when our AO or DXR GI replaces them
   inline float strength = 1.f, bounce = 1.f;
   inline bool changing_pattern = false; // A new sample pattern in every frame. Only for something that averages over frames
   inline std::atomic<uint32_t> draws = 0, missed = 0, skipped_hbao_passes = 0;

   struct Settings // Same as in the shader
   {
      float size[2];
      float full_size[2];
      float strength;
      float bounce;
      uint32_t frame;
      uint32_t padding;
      float jitter[2];
      float contact_shadows;
      float jitter_pad;
   };

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      struct Pyramid
      {
         com_ptr<ID3D11ShaderResourceView> all, level[levels];
         com_ptr<ID3D11UnorderedAccessView> uav[levels];
      };
      struct Layer
      {
         com_ptr<ID3D11ShaderResourceView> srv;
         com_ptr<ID3D11UnorderedAccessView> uav;
      };
      struct Target // View of one of the game's textures
      {
         com_ptr<ID3D11Resource> texture;
         com_ptr<ID3D11RenderTargetView> rtv;
         com_ptr<ID3D11ShaderResourceView> stencil;
      };
      struct MicroTarget
      {
         com_ptr<ID3D11ShaderResourceView> srv;
         com_ptr<ID3D11RenderTargetView> rtv;
      };
      Pyramid pyramids[3]; // Distance, normal, light
      Layer layers[2];
      MicroTarget micro_depth, micro_ao; // Half-res depth snapshot + micro-contact AO (pure Graphics PS, ~10 MB)
      UINT width = 0, height = 0; // Of the full resolution (full AO pyramids)
      UINT micro_width = 0, micro_height = 0; // Of the full resolution (contact_only micro targets)
      Target albedo, ambient, depth;
      com_ptr<ID3D11Buffer> game_constants, fallback_constants, settings;
      UINT game_constants_size = 0;
      com_ptr<ID3D11BlendState> merge, contact_merge, no_blend;
      com_ptr<ID3D11DepthStencilState> no_depth;
      uint32_t frame = 0;
      UINT paused = 0;
      bool has_constants = false, pending = false; // In this frame. Pending: the game's AO was left out, ours has to follow
      bool skip_next_ao_copy = false; // Armed for 1 draw right after skipping HBAO CS V-blur (0x044C88E9)
   };

   inline void RegisterShaders()
   {
      constexpr auto compute = reshade::api::pipeline_subobject_type::compute_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO Prepare"), ShaderDefinition{ "Luma_BR_AOPrepare", compute, nullptr, "main", { { "FROM_SCENE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO Smaller"), ShaderDefinition{ "Luma_BR_AOPrepare", compute, nullptr, "main", { { "FROM_SCENE", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO Gather"), ShaderDefinition{ "Luma_BR_AOGather", compute });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO Filter 1"), ShaderDefinition{ "Luma_BR_AOFilter", compute, nullptr, "main", { { "LAST", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO Filter 2"), ShaderDefinition{ "Luma_BR_AOFilter", compute, nullptr, "main", { { "LAST", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO Apply"), ShaderDefinition{ "Luma_BR_AOApply", reshade::api::pipeline_subobject_type::pixel_shader });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO MicroPrep"), ShaderDefinition{ "Luma_BR_AOApply", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "main", { { "MICRO_PREP", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO MicroHalf"), ShaderDefinition{ "Luma_BR_AOApply", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "main", { { "MICRO_HALF", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR AO ContactOnly"), ShaderDefinition{ "Luma_BR_AOApply", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "main", { { "CONTACT_ONLY", "1" } } });
   }

   struct Shaders
   {
      com_ptr<ID3D11ComputeShader> prepare, smaller, gather, filters[2];
      com_ptr<ID3D11PixelShader> apply;

      bool Find(const DeviceData& device_data)
      {
         prepare = FindComputeShader(device_data, CompileTimeStringHash("BR AO Prepare"));
         smaller = FindComputeShader(device_data, CompileTimeStringHash("BR AO Smaller"));
         gather = FindComputeShader(device_data, CompileTimeStringHash("BR AO Gather"));
         filters[0] = FindComputeShader(device_data, CompileTimeStringHash("BR AO Filter 1"));
         filters[1] = FindComputeShader(device_data, CompileTimeStringHash("BR AO Filter 2"));
         apply = FindPixelShader(device_data, CompileTimeStringHash("BR AO Apply"));
         return prepare && smaller && gather && filters[0] && filters[1] && apply;
      }
   };

   // The constants of the game's AO: its buffer may hold something else by the time of the lighting
   inline void CopyConstants(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state)
   {
      state.has_constants = false;
      com_ptr<ID3D11Buffer> source;
      context->PSGetConstantBuffers(0, 1, &source);
      if (!source) return;
      D3D11_BUFFER_DESC desc;
      source->GetDesc(&desc);
      if (desc.ByteWidth < 176) return;
      if (state.game_constants_size != desc.ByteWidth)
      {
         state.game_constants = nullptr;
         state.game_constants_size = 0;
         const CD3D11_BUFFER_DESC copy_desc(desc.ByteWidth, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&copy_desc, nullptr, &state.game_constants))) return;
         state.game_constants_size = desc.ByteWidth;
      }
      context->CopyResource(state.game_constants.get(), source.get());
      state.has_constants = true;
   }

   // Builds fallback GameAO (b1) constants when the game's own HBAO pass (0xDEA3D80A) did not execute,
   // deriving live vDepthParam and vViewParam from ds-cll's mP2W matrix (cb0) with verified game defaults.
   inline ID3D11Buffer* EnsureFallbackConstants(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, ID3D11Buffer* light_constants, UINT full_w, UINT full_h)
   {
      struct FallbackGameAO
      {
         float vResolutionParam[4];
         float vDepthParam[4];
         float vViewParam[4];
         float vRadiusParam[2][4];
         float vRadiusParam2[2][4];
         float vRayParam[2][4];
         float vOccParam[2][4];
         uint32_t nSwitchRef;
         float pad[3];
      };
      static_assert(sizeof(FallbackGameAO) == 192, "FallbackGameAO must match GameAO cbuffer size");

      if (!state.fallback_constants)
      {
         const CD3D11_BUFFER_DESC desc(sizeof(FallbackGameAO), D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&desc, nullptr, &state.fallback_constants))) return nullptr;
      }

      const float hw = float((full_w + 1u) / 2u);
      const float hh = float((full_h + 1u) / 2u);
      float depth_a = -0.01999f, depth_b = 0.02f;
      float tan_y = 0.198912f;
      float tan_x = tan_y * (float(full_w) / (std::max)(float(full_h), 1.f));

      float cb0[68] = {};
      if (light_constants && ConstantWatch::Get(light_constants, sizeof(cb0), cb0))
      {
         // ds-cll cb0: mP2W starts at float index 52 (row-major 4x4)
         const float tx = std::sqrt(cb0[52] * cb0[52] + cb0[53] * cb0[53] + cb0[54] * cb0[54]);
         const float ty = std::sqrt(cb0[56] * cb0[56] + cb0[57] * cb0[57] + cb0[58] * cb0[58]);
         const float da = cb0[63];
         const float db = cb0[67];
         if (std::isfinite(tx) && tx > 0.05f && tx < 5.f && std::isfinite(ty) && ty > 0.05f && ty < 5.f)
         {
            tan_x = tx;
            tan_y = ty;
         }
         if (std::isfinite(da) && std::isfinite(db) && db > 1e-5f && da < 0.f && (da + db) > 0.f)
         {
            depth_a = da;
            depth_b = db;
         }
      }

      FallbackGameAO fb = {};
      fb.vResolutionParam[0] = hw;
      fb.vResolutionParam[1] = hh;
      fb.vResolutionParam[2] = 1.f / (std::max)(hw, 1.f);
      fb.vResolutionParam[3] = 1.f / (std::max)(hh, 1.f);
      fb.vDepthParam[0] = depth_a;
      fb.vDepthParam[1] = depth_b;
      fb.vDepthParam[2] = 99970.f;
      fb.vDepthParam[3] = 0.f;
      fb.vViewParam[0] = 2.f * tan_x;
      fb.vViewParam[1] = -2.f * tan_y;
      fb.vViewParam[2] = -tan_x;
      fb.vViewParam[3] = tan_y;
      for (int i = 0; i < 2; i++)
      {
         fb.vRadiusParam[i][0] = 40000.f;
         fb.vRadiusParam[i][1] = -2.5e-5f;
         fb.vRadiusParam[i][2] = 542953.f;
         fb.vRadiusParam[i][3] = hh * 0.1f;
         fb.vRadiusParam2[i][0] = 200.f;
         fb.vRadiusParam2[i][1] = 1.f;
         fb.vRadiusParam2[i][2] = -15.2836f;
         fb.vRadiusParam2[i][3] = -84059.6f;
         fb.vRayParam[i][0] = 8.f;
         fb.vRayParam[i][1] = 6.f;
         fb.vRayParam[i][2] = 0.125f;
         fb.vRayParam[i][3] = 0.176327f;
         fb.vOccParam[i][0] = 2.5f;
         fb.vOccParam[i][1] = 0.4f;
         fb.vOccParam[i][2] = hw * 0.25f;
         fb.vOccParam[i][3] = hh * 0.25f;
      }
      fb.nSwitchRef = 2u;
      fb.pad[0] = 1.f;
      fb.pad[1] = 25.6f;
      fb.pad[2] = 25.6f;
      context->UpdateSubresource(state.fallback_constants.get(), 0, nullptr, &fb, 0, 0);
      return state.fallback_constants.get();
   }

   inline bool CreateStates(ID3D11Device* device, DeviceState& state)
   {
      if (state.settings) return true;
      D3D11_BLEND_DESC blend = {};
      blend.IndependentBlendEnable = TRUE;
      blend.RenderTarget[0] = { TRUE, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALPHA };
      blend.RenderTarget[1] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
      state.merge = nullptr;
      state.contact_merge = nullptr;
      state.no_blend = nullptr;
      state.no_depth = nullptr;
      if (FAILED(device->CreateBlendState(&blend, &state.merge))) return false;
      D3D11_BLEND_DESC contact_blend = {};
      contact_blend.RenderTarget[0] = { TRUE, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALPHA };
      if (FAILED(device->CreateBlendState(&contact_blend, &state.contact_merge))) return false;
      const D3D11_BLEND_DESC plain_blend = CD3D11_BLEND_DESC(CD3D11_DEFAULT());
      if (FAILED(device->CreateBlendState(&plain_blend, &state.no_blend))) return false;
      CD3D11_DEPTH_STENCIL_DESC depth{ CD3D11_DEFAULT() };
      depth.DepthEnable = FALSE;
      if (FAILED(device->CreateDepthStencilState(&depth, &state.no_depth))) return false;
      const CD3D11_BUFFER_DESC settings(sizeof(Settings), D3D11_BIND_CONSTANT_BUFFER);
      return SUCCEEDED(device->CreateBuffer(&settings, nullptr, &state.settings));
   }

   inline bool Resize(ID3D11Device* device, DeviceState& state, UINT width, UINT height)
   {
      if (state.width == width && state.height == height) return true;
      state.width = state.height = 0;
      const UINT half_width = (width + 1) / 2, half_height = (height + 1) / 2;
      constexpr DXGI_FORMAT formats[3] = { DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R11G11B10_FLOAT };
      for (UINT i = 0; i < 3; i++)
      {
         DeviceState::Pyramid& pyramid = state.pyramids[i];
         pyramid = {};
         com_ptr<ID3D11Texture2D> texture;
         const CD3D11_TEXTURE2D_DESC desc(formats[i], half_width, half_height, 1, levels, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, &pyramid.all))) return false;
         for (UINT level = 0; level < levels; level++)
         {
            const CD3D11_SHADER_RESOURCE_VIEW_DESC srv(D3D11_SRV_DIMENSION_TEXTURE2D, formats[i], level, 1);
            const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav(D3D11_UAV_DIMENSION_TEXTURE2D, formats[i], level);
            if (FAILED(device->CreateShaderResourceView(texture.get(), &srv, &pyramid.level[level])) || FAILED(device->CreateUnorderedAccessView(texture.get(), &uav, &pyramid.uav[level]))) return false;
         }
      }
      for (DeviceState::Layer& layer : state.layers)
      {
         layer = {};
         com_ptr<ID3D11Texture2D> texture;
         const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R16G16B16A16_FLOAT, half_width, half_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, &layer.srv)) || FAILED(device->CreateUnorderedAccessView(texture.get(), nullptr, &layer.uav))) return false;
      }
      state.width = width;
      state.height = height;
      return true;
   }

   inline bool EnsureMicroTargets(ID3D11Device* device, DeviceState& state, UINT width, UINT height)
   {
      if (state.micro_width == width && state.micro_height == height && state.micro_depth.srv && state.micro_ao.srv) return true;
      state.micro_width = state.micro_height = 0;
      state.micro_depth = {};
      state.micro_ao = {};
      const UINT half_w = (width + 1u) / 2u, half_h = (height + 1u) / 2u;
      com_ptr<ID3D11Texture2D> dtex, atex;
      const CD3D11_TEXTURE2D_DESC ddesc(DXGI_FORMAT_R32_FLOAT, half_w, half_h, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
      const CD3D11_TEXTURE2D_DESC adesc(DXGI_FORMAT_R8_UNORM, half_w, half_h, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
      if (FAILED(device->CreateTexture2D(&ddesc, nullptr, &dtex))
          || FAILED(device->CreateShaderResourceView(dtex.get(), nullptr, &state.micro_depth.srv))
          || FAILED(device->CreateRenderTargetView(dtex.get(), nullptr, &state.micro_depth.rtv))
          || FAILED(device->CreateTexture2D(&adesc, nullptr, &atex))
          || FAILED(device->CreateShaderResourceView(atex.get(), nullptr, &state.micro_ao.srv))
          || FAILED(device->CreateRenderTargetView(atex.get(), nullptr, &state.micro_ao.rtv)))
      {
         state.micro_depth = {};
         state.micro_ao = {};
         return false;
      }
      state.micro_width = width;
      state.micro_height = height;
      return true;
   }

   // Our view of a texture that the lighting pass reads: to draw into it, or of its stencil
   inline bool GetTarget(ID3D11Device* device, ID3D11ShaderResourceView* srv, DeviceState::Target& target, bool stencil, UINT width, UINT height)
   {
      if (!srv) return false;
      com_ptr<ID3D11Resource> resource;
      srv->GetResource(&resource);
      if (target.texture.get() == resource.get()) return stencil ? target.stencil != nullptr : target.rtv != nullptr;
      target = {};
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(resource->QueryInterface(&texture))) return false;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      D3D11_SHADER_RESOURCE_VIEW_DESC view;
      srv->GetDesc(&view);
      if (desc.Width != width || desc.Height != height || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || view.Texture2D.MostDetailedMip != 0) return false;
      target.texture = resource; // Also if the rest fails: then it isn't tried again in every frame
      if (stencil)
      {
         const bool wide = desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS;
         if (!wide && desc.Format != DXGI_FORMAT_R24G8_TYPELESS) return false;
         const CD3D11_SHADER_RESOURCE_VIEW_DESC stencil_view(D3D11_SRV_DIMENSION_TEXTURE2D, wide ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT, 0, 1);
         return SUCCEEDED(device->CreateShaderResourceView(resource.get(), &stencil_view, &target.stencil));
      }
      if ((desc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0) return false;
      const CD3D11_RENDER_TARGET_VIEW_DESC target_view(D3D11_RTV_DIMENSION_TEXTURE2D, view.Format);
      return SUCCEEDED(device->CreateRenderTargetView(resource.get(), &target_view, &target.rtv));
   }

   // Right before the game's deferred lighting of the scene.
   // When contact_only is true (used when DXR RTGI handles AO/GI while 4K raster shadows handle direct sun),
   // skips ALL half-res AO Prepare/Gather/Filter compute dispatches and runs a dedicated full-res contact-shadow
   // pixel shader directly into ds-cll_t9.a (1 RTV, alpha-only multiply)!
   inline bool Draw(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, std::function<void()>* original_draw, float jitter_x = 0.f, float jitter_y = 0.f, bool contact_only = false, bool allow_contact_shadows = true)
   {
      if (!CreateStates(device, state)) return false;
      Shaders shaders;
      com_ptr<ID3D11PixelShader> micro_prep_ps, micro_half_ps, contact_ps;
      if (contact_only)
      {
         const std::shared_lock lock(s_mutex_shader_objects);
         const auto& ps_map = device_data.native_pixel_shaders;
         if (const auto it = ps_map.find(CompileTimeStringHash("BR AO MicroPrep")); it != ps_map.end()) micro_prep_ps = it->second;
         if (const auto it = ps_map.find(CompileTimeStringHash("BR AO MicroHalf")); it != ps_map.end()) micro_half_ps = it->second;
         if (const auto it = ps_map.find(CompileTimeStringHash("BR AO ContactOnly")); it != ps_map.end()) contact_ps = it->second;
         if (!micro_prep_ps || !micro_half_ps || !contact_ps) return false;
      }
      else
      {
         if (!shaders.Find(device_data)) return false;
      }
      com_ptr<ID3D11ShaderResourceView> inputs[input_count];
      context->PSGetShaderResources(first_input, input_count, &inputs[0]);
      com_ptr<ID3D11Buffer> light_constants;
      context->PSGetConstantBuffers(0, 1, &light_constants);
      for (const auto& input : inputs)
      {
         if (!input) return false;
      }
      if (!light_constants) return false;
      D3D11_BUFFER_DESC buffer_desc;
      light_constants->GetDesc(&buffer_desc);
      if (buffer_desc.ByteWidth < 288) return false;
      com_ptr<ID3D11Resource> depth_resource;
      inputs[0]->GetResource(&depth_resource);
      com_ptr<ID3D11Texture2D> depth_texture;
      if (FAILED(depth_resource->QueryInterface(&depth_texture))) return false;
      D3D11_TEXTURE2D_DESC desc;
      depth_texture->GetDesc(&desc);
      if (desc.Width < 64 || desc.Height < 64
          || !GetTarget(device, inputs[0].get(), state.depth, true, desc.Width, desc.Height)
          || !GetTarget(device, inputs[1].get(), state.albedo, false, desc.Width, desc.Height)
          || !GetTarget(device, inputs[5].get(), state.ambient, false, desc.Width, desc.Height))
         return false;

      const UINT width = (desc.Width + 1) / 2, height = (desc.Height + 1) / 2;
      ID3D11Buffer* const game_ao_cb = state.has_constants ? state.game_constants.get() : EnsureFallbackConstants(device, context, state, light_constants.get(), desc.Width, desc.Height);
      if (!game_ao_cb) return false;
      const Settings settings = { { float(width), float(height) }, { float(desc.Width), float(desc.Height) }, contact_only ? 0.f : strength, contact_only ? 0.f : bounce, changing_pattern ? state.frame : 0, 0, { jitter_x, jitter_y }, contact_shadows ? 1.f : 0.f, allow_contact_shadows ? 1.f : 0.f };
      context->UpdateSubresource(state.settings.get(), 0, nullptr, &settings, 0, 0);

      ID3D11Buffer* const buffers[3] = { light_constants.get(), game_ao_cb, state.settings.get() };
      const D3D11_VIEWPORT viewport = { 0.f, 0.f, float(desc.Width), float(desc.Height), 0.f, 1.f };

      if (contact_only)
      {
         if (!EnsureMicroTargets(device, state, desc.Width, desc.Height)) return false;
         DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
         graphics_state.Cache(context, device_data.uav_max_count);
         context->OMSetRenderTargets(0, nullptr, nullptr); // Unbind depth/albedo/ambient before reading depth+stencil and multiplying albedo.a + ambient.a

         ID3D11ShaderResourceView* scene[input_count] = {};
         scene[0] = inputs[0].get();            // t4: sDepth
         scene[3] = inputs[3].get();            // t7: sGBuf2 (full-res normal)
         scene[4] = state.depth.stencil.get();  // t8: sStencil
         ID3D11ShaderResourceView* const null_srvs2[2] = {};
         const D3D11_VIEWPORT half_vp = { 0.f, 0.f, float(width), float(height), 0.f, 1.f };

         // Pure Graphics-Queue Pass 1 & 2 (1920x1080): zero Compute context switches so D3D12 Async Compute (DXR PreLight) overlaps freely!
         context->PSSetShaderResources(0, 2, null_srvs2);
         context->PSSetShaderResources(first_input, input_count, scene);
         context->PSSetConstantBuffers(0, 3, buffers);
         context->OMSetBlendState(state.no_blend.get(), nullptr, 0xFFFFFFFF);
         context->OMSetDepthStencilState(state.no_depth.get(), 0);
         context->RSSetViewports(1, &half_vp);

         ID3D11RenderTargetView* rtv0 = state.micro_depth.rtv.get();
         context->OMSetRenderTargets(1, &rtv0, nullptr);
         context->PSSetShader(micro_prep_ps.get(), nullptr, 0);
         (*original_draw)();

         rtv0 = state.micro_ao.rtv.get();
         context->OMSetRenderTargets(1, &rtv0, nullptr);
         ID3D11ShaderResourceView* md_srv = state.micro_depth.srv.get();
         context->PSSetShaderResources(0, 1, &md_srv);
         context->PSSetShader(micro_half_ps.get(), nullptr, 0);
         (*original_draw)();

         // Pass 3 (Full-res PS): depth-plane bilateral upsample of micro-AO + hybrid full/half-res contact shadow march
         ID3D11RenderTargetView* const targets[2] = { state.albedo.rtv.get(), state.ambient.rtv.get() };
         context->OMSetRenderTargets(2, targets, nullptr);
         ID3D11ShaderResourceView* const micro_srvs[2] = { state.micro_ao.srv.get(), state.micro_depth.srv.get() };
         context->PSSetShaderResources(0, 2, micro_srvs);
         context->OMSetBlendState(state.contact_merge.get(), nullptr, 0xFFFFFFFF);
         context->RSSetViewports(1, &viewport);
         context->PSSetShader(contact_ps.get(), nullptr, 0);
         (*original_draw)();

         context->PSSetShaderResources(0, 2, null_srvs2);
         context->OMSetRenderTargets(0, nullptr, nullptr);
         graphics_state.Restore(context);
         draws++;
         return true;
      }

      if (!Resize(device, state, desc.Width, desc.Height)) return false;

      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(context, device_data.uav_max_count);
      compute_state.Cache(context, device_data.uav_max_count);
      context->OMSetRenderTargets(0, nullptr, nullptr); // The depth buffer may be bound with its stencil
      ID3D11ShaderResourceView* scene[input_count + 1];
      for (UINT i = 0; i < input_count; i++) scene[i] = inputs[i].get();
      scene[input_count] = state.depth.stencil.get();
      ID3D11UnorderedAccessView* const no_uavs[3] = {};
      ID3D11ShaderResourceView* const no_srvs[3] = {};
      context->CSSetConstantBuffers(0, 3, buffers);
      context->CSSetShaderResources(0, 3, no_srvs);
      context->CSSetShaderResources(first_input, input_count + 1, scene);
      const auto Dispatch = [&](ID3D11ComputeShader* shader, UINT level)
      {
         context->CSSetShader(shader, nullptr, 0);
         context->Dispatch(((std::max)(width >> level, 1u) + 7) / 8, ((std::max)(height >> level, 1u) + 7) / 8, 1);
         context->CSSetUnorderedAccessViews(0, 3, no_uavs, nullptr);
      };
      for (UINT level = 0; level < levels; level++)
      {
         ID3D11ShaderResourceView* srvs[3] = {};
         ID3D11UnorderedAccessView* uavs[3];
         for (UINT i = 0; i < 3; i++)
         {
            if (level != 0) srvs[i] = state.pyramids[i].level[level - 1].get();
            uavs[i] = state.pyramids[i].uav[level].get();
         }
         context->CSSetShaderResources(0, 3, srvs);
         context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
         Dispatch(level == 0 ? shaders.prepare.get() : shaders.smaller.get(), level);
      }
      ID3D11ShaderResourceView* pyramids[3] = { state.pyramids[0].all.get(), state.pyramids[1].all.get(), state.pyramids[2].all.get() };
      context->CSSetShaderResources(0, 3, pyramids);
      ID3D11UnorderedAccessView* output = state.layers[0].uav.get();
      context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
      Dispatch(shaders.gather.get(), 0);
      for (UINT i = 0; i < 2; i++)
      {
         ID3D11ShaderResourceView* const input = state.layers[i].srv.get();
         output = state.layers[1 - i].uav.get();
         context->CSSetShaderResources(2, 1, &input);
         context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
         Dispatch(shaders.filters[i].get(), 0);
      }
      compute_state.Restore(context);

      // The game's draw covers the whole screen, the stencil only limits it to the scene. Ours goes everywhere
      pyramids[2] = state.layers[0].srv.get();
      scene[1] = scene[2] = scene[3] = scene[5] = nullptr; // Two of them are the targets
      scene[4] = state.depth.stencil.get();
      ID3D11RenderTargetView* const targets[2] = { state.albedo.rtv.get(), state.ambient.rtv.get() };
      context->PSSetShaderResources(0, 3, pyramids);
      context->PSSetShaderResources(first_input, input_count, scene);
      context->OMSetRenderTargets(2, targets, nullptr);
      context->OMSetBlendState(state.merge.get(), nullptr, 0xFFFFFFFF);
      context->OMSetDepthStencilState(state.no_depth.get(), 0);
      context->RSSetViewports(1, &viewport);
      context->PSSetConstantBuffers(0, 3, buffers);
      context->PSSetShader(shaders.apply.get(), nullptr, 0);
      (*original_draw)();
      context->PSSetShaderResources(0, 3, no_srvs);
      context->OMSetRenderTargets(0, nullptr, nullptr);
      graphics_state.Restore(context);
      draws++;
      return true;
   }

   // Fast check that all replacement AO shaders are compiled (single shared_lock)
   inline bool ShadersReady(const DeviceData& device_data)
   {
      const std::shared_lock lock(s_mutex_shader_objects);
      const auto& cs = device_data.native_compute_shaders;
      const auto& ps = device_data.native_pixel_shaders;
      const auto has_cs = [&](uint32_t h) { const auto it = cs.find(h); return it != cs.end() && it->second != nullptr; };
      const auto has_ps = [&](uint32_t h) { const auto it = ps.find(h); return it != ps.end() && it->second != nullptr; };
      return has_cs(CompileTimeStringHash("BR AO Prepare"))
          && has_cs(CompileTimeStringHash("BR AO Smaller"))
          && has_cs(CompileTimeStringHash("BR AO Gather"))
          && has_cs(CompileTimeStringHash("BR AO Filter 1"))
          && has_cs(CompileTimeStringHash("BR AO Filter 2"))
          && has_ps(CompileTimeStringHash("BR AO Apply"));
   }

   inline bool CanSkipDeadHBAO(const DeviceData& device_data, const DeviceState& state, bool dxr_gi_active)
   {
      return skip_dead_hbao && OpaqueAlpha::enabled && ((enabled && state.paused == 0 && ShadersReady(device_data)) || dxr_gi_active);
   }

   // Verifies that the 0x987DC89C copy immediately after HBAO CS V-blur copies GBuffer0 (B8G8R8A8/R8G8B8A8) into a full-res R16G16B16A16_FLOAT target
   inline bool IsGBuffer0Copy(ID3D11DeviceContext* context)
   {
      com_ptr<ID3D11ShaderResourceView> srv0;
      context->PSGetShaderResources(0, 1, &srv0);
      if (!srv0) return false;
      com_ptr<ID3D11Resource> src_res;
      srv0->GetResource(&src_res);
      com_ptr<ID3D11Texture2D> src_tex;
      if (!src_res || FAILED(src_res->QueryInterface(&src_tex))) return false;
      D3D11_TEXTURE2D_DESC src_desc = {};
      src_tex->GetDesc(&src_desc);
      const bool src_is_gbuf0 = src_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM
                             || src_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                             || src_desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS
                             || src_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM
                             || src_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                             || src_desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
      if (!src_is_gbuf0 || src_desc.Width < 640 || src_desc.Height < 360 || src_desc.SampleDesc.Count != 1) return false;

      com_ptr<ID3D11RenderTargetView> rtvs[2];
      context->OMGetRenderTargets(2, &rtvs[0], nullptr);
      if (!rtvs[0] || rtvs[1]) return false;
      com_ptr<ID3D11Resource> dst_res;
      rtvs[0]->GetResource(&dst_res);
      com_ptr<ID3D11Texture2D> dst_tex;
      if (!dst_res || FAILED(dst_res->QueryInterface(&dst_tex))) return false;
      D3D11_TEXTURE2D_DESC dst_desc = {};
      dst_tex->GetDesc(&dst_desc);
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
      rtvs[0]->GetDesc(&rtv_desc);
      const bool dst_is_rgba16f = dst_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT
                               || rtv_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
      return dst_is_rgba16f && dst_desc.Width == src_desc.Width && dst_desc.Height == src_desc.Height && dst_desc.SampleDesc.Count == 1;
   }

   // Returns true if the game's HBAO compute blur dispatch can be skipped
   inline bool ShouldSkipCompute(const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, bool dxr_gi_active)
   {
      if (shader_hash != cs_blur_h_hash && shader_hash != cs_blur_v_hash) return false;
      if (!CanSkipDeadHBAO(device_data, state, dxr_gi_active)) return false;
      if (!dxr_gi_active && !state.has_constants) return false;
      if (shader_hash == cs_blur_v_hash) state.skip_next_ao_copy = true;
      skipped_hbao_passes++;
      return true;
   }

   // Returns true if the game's draw has to be left out
   inline bool OnDraw(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, uint32_t shader_hash, std::function<void()>* original_draw, float jitter_x = 0.f, float jitter_y = 0.f, bool dxr_gi_active = false, bool allow_contact_shadows = true)
   {
      const bool try_skip_ao_copy = state.skip_next_ao_copy;
      state.skip_next_ao_copy = false; // Strict 1-draw window: always clear immediately

      if (try_skip_ao_copy && shader_hash == ao_copy_hash)
      {
         if (CanSkipDeadHBAO(device_data, state, dxr_gi_active) && (dxr_gi_active || state.has_constants) && IsGBuffer0Copy(context))
         {
            skipped_hbao_passes++;
            return true;
         }
         return false;
      }

      if (shader_hash == depth_downscale_hash)
      {
         if (CanSkipDeadHBAO(device_data, state, dxr_gi_active))
         {
            skipped_hbao_passes++;
            return true;
         }
      }
      else if (shader_hash == game_hash)
      {
         // Always capture HBAO constants first (needed by our AO and DXR contact-only pass)
         if (enabled || dxr_gi_active) CopyConstants(device, context, state);
         if (CanSkipDeadHBAO(device_data, state, dxr_gi_active) && (dxr_gi_active || state.has_constants))
         {
            skipped_hbao_passes++;
            return true;
         }
      }
      else if (shader_hash == apply_hash)
      {
         if (dxr_gi_active) return true;
         Shaders shaders;
         if (!enabled || state.paused != 0 || state.pending || !shaders.Find(device_data)) return false;
         state.pending = true;
         return true;
      }
      else if (shader_hash == lighting_hash && state.pending)
      {
         state.pending = !Draw(device, context, device_data, state, original_draw, jitter_x, jitter_y, false, allow_contact_shadows); // If it failed, "OnPresent" brings back the game's
      }
      return false;
   }

   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      if (state.paused != 0) state.paused--;
      if (state.pending)
      {
         state.paused = 30; // Brief backoff (0.5s) instead of 600 frames if AO lighting pass was skipped mid-transition
         missed++;
      }
      state.pending = state.has_constants = state.skip_next_ao_copy = false;
      state.frame++;
   }

   inline void OnPresent(DeviceState& state)
   {
      ResetFrameOnRecordThread(state);
   }
}
