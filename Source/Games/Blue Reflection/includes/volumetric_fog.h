#pragma once

// Shadowed Volumetric Fog replacement for heightfog passes (0xF6D20502 / 0xFCBACB51).
//  - Replaces the hard C1 kink at startDist (e.g. 900 cm in school hallways, 500 cm outdoors) with an exact C2-smooth
//    optical-depth ramp that preserves Hinako's clarity near the camera and exact vanilla optical depth at distance.
//  - Runs a single half-resolution 32-step shadow-cascade volumetric raymarch + 5x5 depth-aware bilateral blur per frame,
//    then applies full-resolution bilateral-upsampled shadowed atmospheric scattering and subtle 3D sunbeams.
namespace VolumetricFog
{
   constexpr uint32_t fog_a_hash = 0xF6D20502u;
   constexpr uint32_t fog_b_hash = 0xFCBACB51u;

   inline bool enabled = true;
   inline float shaft_strength = 1.f;
   inline float shadow_contrast = 1.f;
   inline std::atomic<uint32_t> draws = 0, marched_frames = 0;

   struct Constants
   {
      float mW2S[Shadows::map_count][16];
      float window[Shadows::map_count][4];
      float texture_scale[Shadows::map_count][4];
      float map_size[4];
      float full_size_and_inv[4];
      float half_size_and_inv[4];
      float vol_params[4]; // x = hasShadows, y = shaftStrength, z = shadowContrast, w = isVariantB
   };

   struct BlurConstants
   {
      float blur_info[4]; // xy = halfSize, zw = 1 / halfSize
   };

   struct Target
   {
      com_ptr<ID3D11Texture2D> texture;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11ShaderResourceView> srv;
      UINT width = 0, height = 0;

      bool Resize(ID3D11Device* device, UINT w, UINT h)
      {
         if (srv && width == w && height == h) return true;
         *this = {};
         const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
         if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture))
             || FAILED(device->CreateRenderTargetView(texture.get(), nullptr, &rtv))
             || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, &srv)))
         {
            *this = {};
            return false;
         }
         width = w;
         height = h;
         return true;
      }
   };

   struct DeviceState
   {
      Target vol_raw;
      Target vol_blur;
      com_ptr<ID3D11Buffer> vol_cb;
      com_ptr<ID3D11Buffer> blur_cb;
      com_ptr<ID3D11SamplerState> point_clamp;
      com_ptr<ID3D11DepthStencilState> no_depth;
      com_ptr<ID3D11BlendState> no_blend;
      com_ptr<ID3D11RasterizerState> no_cull;
      bool marched_this_frame = false;
      bool has_shadows_this_frame = false;
      UINT last_full_w = 0, last_full_h = 0;
      uint32_t idle_frames = 0;
   };

   inline void RegisterShaders()
   {
      constexpr auto ps = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VolFog March"), ShaderDefinition{ "Luma_BR_VolumetricFog", ps, nullptr, "main", { { "VOL_PASS", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VolFog Blur"), ShaderDefinition{ "Luma_BR_VolumetricFog", ps, nullptr, "main", { { "VOL_PASS", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VolFog Apply A"), ShaderDefinition{ "Luma_BR_VolumetricFog", ps, nullptr, "main", { { "VOL_PASS", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VolFog Apply B"), ShaderDefinition{ "Luma_BR_VolumetricFog", ps, nullptr, "main", { { "VOL_PASS", "3" } } });
   }

   inline bool CreateStates(ID3D11Device* device, DeviceState& state)
   {
      if (!state.vol_cb)
      {
         const CD3D11_BUFFER_DESC desc(sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&desc, nullptr, &state.vol_cb))) return false;
      }
      if (!state.blur_cb)
      {
         const CD3D11_BUFFER_DESC desc(sizeof(BlurConstants), D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&desc, nullptr, &state.blur_cb))) return false;
      }
      if (!state.point_clamp)
      {
         D3D11_SAMPLER_DESC desc = CD3D11_SAMPLER_DESC(CD3D11_DEFAULT());
         desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
         desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
         if (FAILED(device->CreateSamplerState(&desc, &state.point_clamp))) return false;
      }
      if (!state.no_depth)
      {
         D3D11_DEPTH_STENCIL_DESC desc = CD3D11_DEPTH_STENCIL_DESC(CD3D11_DEFAULT());
         desc.DepthEnable = FALSE;
         desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
         desc.StencilEnable = FALSE;
         if (FAILED(device->CreateDepthStencilState(&desc, &state.no_depth))) return false;
      }
      if (!state.no_blend)
      {
         const D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(CD3D11_DEFAULT());
         if (FAILED(device->CreateBlendState(&desc, &state.no_blend))) return false;
      }
      if (!state.no_cull)
      {
         D3D11_RASTERIZER_DESC desc = CD3D11_RASTERIZER_DESC(CD3D11_DEFAULT());
         desc.CullMode = D3D11_CULL_NONE;
         desc.DepthClipEnable = FALSE;
         if (FAILED(device->CreateRasterizerState(&desc, &state.no_cull))) return false;
      }
      return true;
   }

   inline void ReleaseResources(DeviceState& state)
   {
      state.vol_raw = {};
      state.vol_blur = {};
      state.marched_this_frame = false;
      state.has_shadows_this_frame = false;
   }

   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      if (!enabled)
      {
         if (state.vol_raw.srv || state.vol_blur.srv) ReleaseResources(state);
         state.idle_frames = 0;
         return;
      }
      if (!state.marched_this_frame)
      {
         if (++state.idle_frames > 180 && (state.vol_raw.srv || state.vol_blur.srv))
            ReleaseResources(state);
      }
      else
      {
         state.idle_frames = 0;
      }
      state.marched_this_frame = false;
      state.has_shadows_this_frame = false;
   }

   inline void OnPresent(DeviceState& state)
   {
      ResetFrameOnRecordThread(state);
   }

   // Scopes replacement of 0xF6D20502 / 0xFCBACB51 heightfog draws.
   // On the first heightfog draw of the frame (when shadow cascades are available), runs the half-res
   // 32-step raymarch + 5x5 depth-aware bilateral blur once, then keeps the Apply PS + vol_blur SRV bound
   // across both Emission::OnDraw and the game's actual heightfog draw.
   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, const Shadows::DeviceState& shadows_state, uint32_t shader_hash, std::function<void()>* original_draw)
      {
         if (!enabled || !device || !new_context || !original_draw) return;
         const bool is_a = (shader_hash == fog_a_hash);
         const bool is_b = (shader_hash == fog_b_hash);
         if (!is_a && !is_b) return;
         if (!CreateStates(device, state)) return;

         const com_ptr<ID3D11PixelShader> apply_ps = FindPixelShader(device_data, is_b ? CompileTimeStringHash("BR VolFog Apply B") : CompileTimeStringHash("BR VolFog Apply A"));
         if (!apply_ps) return;

         // Query render target dimensions
         com_ptr<ID3D11RenderTargetView> rtv0;
         new_context->OMGetRenderTargets(1, &rtv0, nullptr);
         if (!rtv0) return;
         com_ptr<ID3D11Resource> rt_res;
         rtv0->GetResource(&rt_res);
         com_ptr<ID3D11Texture2D> rt_tex;
         if (!rt_res || FAILED(rt_res->QueryInterface(&rt_tex))) return;
         D3D11_TEXTURE2D_DESC rt_desc = {};
         rt_tex->GetDesc(&rt_desc);
         if (rt_desc.SampleDesc.Count != 1 || rt_desc.Width < 64 || rt_desc.Height < 64) return;

         const UINT full_w = rt_desc.Width;
         const UINT full_h = rt_desc.Height;
         const UINT half_w = (full_w + 1) / 2;
         const UINT half_h = (full_h + 1) / 2;

         const bool shadow_ready = shadows_state.vol_shadow.valid
            && shadows_state.vol_shadow.frame == shadows_state.frame
            && shadows_state.vol_shadow.maps[0] != nullptr;

         // Prepare constants
         Constants cb = {};
         cb.full_size_and_inv[0] = float(full_w);
         cb.full_size_and_inv[1] = float(full_h);
         cb.full_size_and_inv[2] = 1.f / float(full_w);
         cb.full_size_and_inv[3] = 1.f / float(full_h);
         cb.half_size_and_inv[0] = float(half_w);
         cb.half_size_and_inv[1] = float(half_h);
         cb.half_size_and_inv[2] = 1.f / float(half_w);
         cb.half_size_and_inv[3] = 1.f / float(half_h);
         cb.vol_params[0] = 0.f;
         cb.vol_params[1] = shaft_strength;
         cb.vol_params[2] = shadow_contrast;
         cb.vol_params[3] = is_b ? 1.f : 0.f;

         if (shadow_ready)
         {
            for (UINT i = 0; i < Shadows::map_count; i++)
            {
               std::memcpy(cb.mW2S[i], shadows_state.vol_shadow.mW2S[i], 16 * sizeof(float));
               std::memcpy(cb.window[i], shadows_state.vol_shadow.window[i], 4 * sizeof(float));
               std::memcpy(cb.texture_scale[i], shadows_state.vol_shadow.texture_scale[i], 4 * sizeof(float));
               cb.map_size[i] = shadows_state.vol_shadow.map_size[i];
            }
            cb.vol_params[0] = 1.f;
         }

         // Run half-res raymarch + bilateral blur ONCE per frame on Height Fog A (matching cb0 layout + resolution)
         const bool need_march = is_a && shadow_ready && (!state.marched_this_frame || state.last_full_w != full_w || state.last_full_h != full_h);
         if (need_march)
         {
            const com_ptr<ID3D11PixelShader> march_ps = FindPixelShader(device_data, CompileTimeStringHash("BR VolFog March"));
            const com_ptr<ID3D11PixelShader> blur_ps = FindPixelShader(device_data, CompileTimeStringHash("BR VolFog Blur"));
            const com_ptr<ID3D11VertexShader> copy_vs = FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
            if (march_ps && blur_ps && copy_vs && state.vol_raw.Resize(device, half_w, half_h) && state.vol_blur.Resize(device, half_w, half_h))
            {
               new_context->UpdateSubresource(state.vol_cb.get(), 0, nullptr, &cb, 0, 0);

               DrawStateStack<DrawStateStackType::FullGraphics> saved;
               saved.Cache(new_context, device_data.uav_max_count);

               // Pass 0: Half-res 32-step shadow raymarch (reuses the game's bound VS, cb0, t0=sSceneDepth, s0)
               ID3D11RenderTargetView* const raw_rtv = state.vol_raw.rtv.get();
               new_context->OMSetRenderTargets(1, &raw_rtv, nullptr);
               new_context->OMSetBlendState(state.no_blend.get(), nullptr, 0xFFFFFFFF);
               new_context->OMSetDepthStencilState(state.no_depth.get(), 0);
               const D3D11_VIEWPORT half_vp = { 0.f, 0.f, float(half_w), float(half_h), 0.f, 1.f };
               new_context->RSSetViewports(1, &half_vp);
               ID3D11Buffer* const vol_cb_ptr = state.vol_cb.get();
               new_context->PSSetConstantBuffers(1, 1, &vol_cb_ptr);
               ID3D11ShaderResourceView* shadow_srvs[Shadows::map_count] = {};
               for (UINT i = 0; i < Shadows::map_count; i++) shadow_srvs[i] = shadows_state.vol_shadow.maps[i].get();
               new_context->PSSetShaderResources(4, Shadows::map_count, shadow_srvs);
               ID3D11SamplerState* const pt_smp = state.point_clamp.get();
               new_context->PSSetSamplers(4, 1, &pt_smp);
               new_context->PSSetShader(march_ps.get(), nullptr, 0);
               (*original_draw)();

               // Unbind shadow SRVs and switch to Pass 1H + 1V: separable 7-tap depth-aware bilateral blur (7x7 support!)
               ID3D11ShaderResourceView* const null_srvs[Shadows::map_count] = {};
               new_context->PSSetShaderResources(4, Shadows::map_count, null_srvs);

               const BlurConstants bcb_h = { { float(half_w), float(half_h), 1.f, 0.f } };
               new_context->UpdateSubresource(state.blur_cb.get(), 0, nullptr, &bcb_h, 0, 0);

               ID3D11RenderTargetView* const blur_rtv = state.vol_blur.rtv.get();
               new_context->OMSetRenderTargets(1, &blur_rtv, nullptr);
               new_context->RSSetState(state.no_cull.get());
               new_context->IASetInputLayout(nullptr);
               new_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
               new_context->VSSetShader(copy_vs.get(), nullptr, 0);
               new_context->PSSetShader(blur_ps.get(), nullptr, 0);
               ID3D11Buffer* const blur_cb_ptr = state.blur_cb.get();
               new_context->PSSetConstantBuffers(0, 1, &blur_cb_ptr);
               ID3D11ShaderResourceView* const raw_srv = state.vol_raw.srv.get();
               new_context->PSSetShaderResources(0, 1, &raw_srv);
               new_context->Draw(4, 0);

               // Pass 1V: vol_blur -> vol_raw (final filtered result lives in vol_raw.srv!)
               ID3D11ShaderResourceView* const null1 = nullptr;
               new_context->PSSetShaderResources(0, 1, &null1);
               const BlurConstants bcb_v = { { float(half_w), float(half_h), 0.f, 1.f } };
               new_context->UpdateSubresource(state.blur_cb.get(), 0, nullptr, &bcb_v, 0, 0);
               new_context->OMSetRenderTargets(1, &raw_rtv, nullptr);
               ID3D11ShaderResourceView* const blur_srv = state.vol_blur.srv.get();
               new_context->PSSetShaderResources(0, 1, &blur_srv);
               new_context->Draw(4, 0);

               new_context->PSSetShaderResources(0, 1, &null1);
               new_context->OMSetRenderTargets(0, nullptr, nullptr);
               saved.Restore(new_context);

               state.marched_this_frame = true;
               state.has_shadows_this_frame = true;
               state.last_full_w = full_w;
               state.last_full_h = full_h;
               marched_frames++;
            }
         }

         const bool use_vol_tex = state.has_shadows_this_frame && state.vol_raw.srv && state.last_full_w == full_w && state.last_full_h == full_h;
         cb.vol_params[0] = use_vol_tex ? 1.f : 0.f;
         new_context->UpdateSubresource(state.vol_cb.get(), 0, nullptr, &cb, 0, 0);

         context = new_context;
         context->PSGetShader(&orig_ps, nullptr, nullptr);
         context->PSGetConstantBuffers(1, 1, &orig_cb1);
         context->PSGetShaderResources(2, 1, &orig_srv2);

         ID3D11Buffer* const vol_cb_ptr = state.vol_cb.get();
         ID3D11ShaderResourceView* const vol_srv = use_vol_tex ? state.vol_raw.srv.get() : nullptr;
         context->PSSetConstantBuffers(1, 1, &vol_cb_ptr);
         context->PSSetShaderResources(2, 1, &vol_srv);
         context->PSSetShader(apply_ps.get(), nullptr, 0);
         draws++;
      }

      ~Scope()
      {
         if (!context) return;
         context->PSSetShader(orig_ps.get(), nullptr, 0);
         ID3D11Buffer* const cb1 = orig_cb1.get();
         context->PSSetConstantBuffers(1, 1, &cb1);
         ID3D11ShaderResourceView* const srv2 = orig_srv2.get();
         context->PSSetShaderResources(2, 1, &srv2);
      }
      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr;
      com_ptr<ID3D11PixelShader> orig_ps;
      com_ptr<ID3D11Buffer> orig_cb1;
      com_ptr<ID3D11ShaderResourceView> orig_srv2;
   };
}
