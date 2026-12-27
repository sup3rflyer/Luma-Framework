#pragma once

#include "character_patches.h"
#include "shadows.h"
#include <chrono>
#include <cmath>

// Depth of field: the game blurs at a quarter of the resolution with 16 taps. Right before the final composite, this makes two layers (near, and everything behind it) with a better blur,
// from the same inputs: the scene with the artists' amount of blur in alpha, the exposure, and the effects layer (mist). Our version of the composite puts them together. See "DepthOfField.hlsl" for what is different.
// The game's own blur still runs: the composite falls back to it when the layers aren't bound, and exposure and bloom use a part of it.
// Also splits sheer translucent reflector outfits (0x8706CDC6) into opaque depth-writing and sheer read-only-depth passes so transparent capes don't punch sharp holes into DoF,
// and blurs out-of-focus post-DoF effects (composite t8) at quarter resolution.
namespace DepthOfField
{
   constexpr uint32_t amount_hash = 0xA13896DC; // Writes the scene with the amount of blur
   constexpr uint32_t translucent_cloth_hash = 0x8706CDC6; // Sheer reflector outfits (alpha-blended with DepthWriteMask=ALL in vanilla)
   constexpr uint32_t common_effect_hash = 0x31BA98AF; // Heartscape/Common ambient effect (present in 8/8 Common scenes, 0/11 Real World scenes)
   constexpr uint32_t star_glare_hash = 0xA1F79753; // Post: Star Glare (12x/frame, unused when fStarWeight == 0 && fLensFlareWeight == 0)
   constexpr uint32_t star_merge_hash = 0xF5B64247; // Post: Star Merge (1x/frame)
   constexpr uint32_t flare_copy_hash = 0x987DC89C; // BLUE_REFLECTION ps#4 (1x/frame sub-res flare copy right after Star Merge)
   constexpr uint32_t dof_blur_front_hash = 0x3E7C3954; // Post: DoF Blur Front (1x/frame, unused when our DoF replaces fKIDSDOFType == 0)
   constexpr uint32_t dof_blur_back_hash = 0x170B9B40;  // Post: DoF Blur Back (6x/frame)
   constexpr float translucent_alpha_threshold = 0.75f;
   constexpr float translucent_near_alpha_threshold = 0.20f;
   constexpr UINT translucent_near_cb_slot = 9u;
   constexpr UINT blur_front_slot = 2, exposure_slot = 3, merge_slot = 4, blur_back_slot = 5, effects_slot = 8, layers_slot = 14, layers_count = 10, effects_blur_slot = 25; // Of the composite, which uses 0 to 12 itself (t24 = emission)

   inline bool enabled = true;
   inline bool adaptive = true; // Adapts focus/blur to camera pitch: clearer far vistas when looking ahead, closer optical blur when looking down
   inline bool skip_dead_post = true; // Skip dead Star Glare/Flare passes (14x) when weights are 0 and dead native DoF blur passes (7x) when our DoF is active
   inline float size = 1.f;     // 1 is the blur of the game at 1080p, relative to the picture
   inline float bokeh = 0.85f;  // Circular/hexagonal optical bokeh in The Common & subtle optical lens character in Real World (0 = pure smooth blur)
   inline std::atomic<uint32_t> draws = 0, translucent_splits = 0, adaptive_draws = 0;
   inline std::atomic<uint32_t> skipped_star_passes = 0, skipped_dof_passes = 0;
   inline std::atomic<uint32_t> camera_cut_serial = 0;

   inline void NotifyCameraCut()
   {
      camera_cut_serial.fetch_add(1, std::memory_order_release);
   }

   inline std::shared_mutex translucent_code_mutex;
   inline std::vector<uint8_t> translucent_opaque_code, translucent_sheer_code;
   inline std::vector<uint8_t> translucent_opaque_shadow_code, translucent_sheer_shadow_code;

   enum TranslucentVariant : uint32_t { TranslucentOpaque, TranslucentSheer, TranslucentOpaqueShadow, TranslucentSheerShadow, TranslucentVariantCount };
   inline std::atomic<uint32_t> pending_translucent = 0; // Bit per variant: patched, but not created on the device yet, see "WarmupPendingShaders()"
   inline std::atomic<uint32_t> frame_shaders_created = 0;

   // Shaders created on the device since the last call, by draws and by the warmup
   inline uint32_t TakeFrameShadersCreated()
   {
      return frame_shaders_created.exchange(0, std::memory_order_relaxed);
   }

   struct Layer
   {
      com_ptr<ID3D11Texture2D> texture;
      com_ptr<ID3D11ShaderResourceView> srv;
      com_ptr<ID3D11UnorderedAccessView> uav;

      bool Create(ID3D11Device* device, DXGI_FORMAT format, UINT width, UINT height)
      {
         *this = {};
         const CD3D11_TEXTURE2D_DESC desc(format, width, height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &texture)) && SUCCEEDED(device->CreateShaderResourceView(texture.get(), nullptr, &srv)) && SUCCEEDED(device->CreateUnorderedAccessView(texture.get(), nullptr, &uav));
      }
   };

   struct Level
   {
      Layer layers[7]; // Near, behind, radii, guide, then blurred: near, behind, guide
      UINT width = 0, height = 0;

      bool Resize(ID3D11Device* device, UINT new_width, UINT new_height)
      {
         if (width == new_width && height == new_height) return true;
         width = height = 0;
         for (UINT i = 0; i < std::size(layers); i++)
         {
            if (!layers[i].Create(device, i == 3 || i == 6 ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, new_width, new_height)) return false;
         }
         width = new_width;
         height = new_height;
         return true;
      }
   };

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      Level levels[3]; // Half, a quarter and an eighth of the resolution
      Layer effects[3]; // At an eighth: average of the effects layer, average amount of blur, and how the first follows the second
      Layer effects_blur[2]; // At a quarter: downsampled effects, then CoC-blurred effects (bound to t25)
      UINT effects_width = 0, effects_height = 0;
      UINT effects_blur_width = 0, effects_blur_height = 0;
      com_ptr<ID3D11Buffer> settings, amount_settings, translucent_near_cb;
      float last_translucent_near_z = -1.f;
      std::mutex translucent_mutex; // Of "translucent_shaders": the thread that records the draws and the one that presents create them
      com_ptr<ID3D11PixelShader> translucent_shaders[TranslucentVariantCount]; // Never replaced once they exist
      // Private copy of scene depth so sheer reflector cape layers (alpha < 0.75) self-occlude 100% identically
      // to vanilla (DepthWrite=ALL) without overwriting the main scene depth buffer read by DoF!
      com_ptr<ID3D11Texture2D> translucent_depth;
      com_ptr<ID3D11DepthStencilView> translucent_depth_dsv;
      std::map<ID3D11DepthStencilState*, std::pair<com_ptr<ID3D11DepthStencilState>, com_ptr<ID3D11DepthStencilState>>> translucent_less_depth_states;
      UINT translucent_depth_w = 0, translucent_depth_h = 0;
      DXGI_FORMAT translucent_depth_tex_fmt = DXGI_FORMAT_UNKNOWN, translucent_depth_dsv_fmt = DXGI_FORMAT_UNKNOWN;
      ID3D11Resource* translucent_depth_src = nullptr;
      bool translucent_depth_synced = false;
      float scale = 0.f;          // In "settings"
      float last_bokeh = -1.f;    // In "settings"
      float last_hex = -1.f;      // In "settings"
      float common_blend = 0.f;   // Smooth 0 (Real World) -> 1 (The Common) transition
      float smoothed_pitch = 0.2f;
      float last_pitch_down = 0.2f;
      bool has_smoothed_pitch = false;
      bool has_common_blend = false;
      uint32_t last_pitch_cut_serial = 0;
      uint32_t last_common_cut_serial = 0;
      std::chrono::steady_clock::time_point last_pitch_time = {};
      std::chrono::steady_clock::time_point last_common_time = {};
      bool seen_common = false;   // Set during frame when Common-only shaders (0x8706CDC6 / 0x31BA98AF) draw
      bool has_amount = false;    // In this frame
      // Neutral 1x1 (0, 0, 0, 0.5) in-focus fallback texture when Blur() fails after native DoF blur was skipped
      com_ptr<ID3D11Texture2D> neutral_dof_tex;
      com_ptr<ID3D11ShaderResourceView> neutral_dof_srv;
      bool skipped_native_dof_this_frame = false;
      // Dead post-pass skipping state (confirmed from our custom FinalComposite 0x72486A64 cb0)
      UINT composite_width = 0, composite_height = 0;
      UINT star_merge_width = 0, star_merge_height = 0;
      float last_dof_type = 0.f;          // c4.w (byte offset 76): fKIDSDOFType
      bool seen_composite = false;        // True once our custom FinalComposite ran with readable cb0
      bool captured_this_frame = false;   // True when FinalComposite ran this frame (guards against stale state across menus/cutscenes)
      bool last_blur_ok = false;          // True when Blur() succeeded on the previous frame
      bool star_active_prev_frame = true; // Conservative default: true until fStarWeight == 0 && fLensFlareWeight == 0 confirmed
      bool star_targets_need_clear = true;// Clear skipped star/flare RTVs to black once when transitioning active -> inactive
      bool skip_next_flare_copy = false;  // Armed for 1 draw immediately after skipping Star Merge (0xF5B64247)
   };

   inline void MarkCommon(DeviceState& state)
   {
      state.seen_common = true;
   }

   inline void OnShader(uint32_t shader_hash, const std::byte* code, size_t size, const std::byte* shader_object, size_t shader_object_size)
   {
      if (shader_hash != translucent_cloth_hash || !code || !shader_object || size % sizeof(uint32_t) != 0) return;
      const uint32_t* const tokens = reinterpret_cast<const uint32_t*>(code);
      const size_t count = size / sizeof(uint32_t);
      const auto opaque = CharacterPatches::AlphaSplit(tokens, count, translucent_alpha_threshold, true, translucent_near_alpha_threshold, translucent_near_cb_slot);
      const auto sheer = CharacterPatches::AlphaSplit(tokens, count, translucent_alpha_threshold, false, translucent_near_alpha_threshold, translucent_near_cb_slot);
      if (opaque.empty() || sheer.empty()) return;
      auto build = [&](const CharacterPatches::Tokens& prog)
      {
         return prog.empty() ? std::vector<uint8_t>() : Patch::BuildPatchedContainer(shader_object, shader_object_size, size_t(code - shader_object), prog.data(), prog.size() * sizeof(uint32_t));
      };
      std::vector<uint8_t> op_c = build(opaque), sh_c = build(sheer), op_sc, sh_sc;
      uint32_t vsmof = 0, scsmd = 0, scsm2d = 0;
      uint8_t fs = 2, cc = 4;
      if (Shadows::ReflectForwardShadow(shader_object, shader_object_size, vsmof, scsmd, scsm2d, fs, cc))
      {
         op_sc = build(CharacterPatches::RedirectForwardShadows(opaque.data(), opaque.size(), vsmof, scsmd, scsm2d, Shadows::forward_cb_slot));
         sh_sc = build(CharacterPatches::RedirectForwardShadows(sheer.data(), sheer.size(), vsmof, scsmd, scsm2d, Shadows::forward_cb_slot));
      }
      if (op_c.empty() || sh_c.empty()) return;
      {
         const std::unique_lock lock(translucent_code_mutex);
         translucent_opaque_code = std::move(op_c);
         translucent_sheer_code = std::move(sh_c);
         translucent_opaque_shadow_code = std::move(op_sc);
         translucent_sheer_shadow_code = std::move(sh_sc);
      }
      pending_translucent.fetch_or((1u << TranslucentVariantCount) - 1u, std::memory_order_release);
   }

   // Null if there is no such version. No lock of ours is held during a call of D3D11: the other thread could own D3D11's internal lock and wait for ours.
   // If both make the same one, the first stays. "created" is set if this call went to the driver.
   inline ID3D11PixelShader* GetTranslucentShader(ID3D11Device* device, DeviceState& state, uint32_t variant, bool* created = nullptr)
   {
      {
         const std::lock_guard lock(state.translucent_mutex);
         if (state.translucent_shaders[variant]) return state.translucent_shaders[variant].get();
      }
      std::vector<uint8_t> code; // A copy, "OnShader()" can replace the original
      {
         const std::vector<uint8_t>* const codes[TranslucentVariantCount] = { &translucent_opaque_code, &translucent_sheer_code, &translucent_opaque_shadow_code, &translucent_sheer_shadow_code };
         const std::shared_lock lock(translucent_code_mutex);
         code = *codes[variant];
      }
      if (code.empty()) return nullptr;
      com_ptr<ID3D11PixelShader> shader;
      device->CreatePixelShader(code.data(), code.size(), nullptr, &shader);
      frame_shaders_created.fetch_add(1, std::memory_order_relaxed);
      if (created) *created = true;
      const std::lock_guard lock(state.translucent_mutex);
      if (!state.translucent_shaders[variant]) state.translucent_shaders[variant] = std::move(shader);
      return state.translucent_shaders[variant].get();
   }

   // Call once per present. Creates the versions of the sheer cloth shader as soon as the game loaded it, before the first draw needs them.
   // Returns how many were created. Without this, "DrawTranslucent()" creates them at the first draw.
   inline uint32_t WarmupPendingShaders(ID3D11Device* device, DeviceState& state, uint32_t max_per_call = 4)
   {
      uint32_t count = 0;
      if (!device || pending_translucent.load(std::memory_order_relaxed) == 0) return count;
      for (uint32_t variant = 0; variant < TranslucentVariantCount && count < max_per_call; variant++)
      {
         const uint32_t bit = 1u << variant;
         if ((pending_translucent.fetch_and(~bit, std::memory_order_acquire) & bit) == 0) continue;
         bool created = false;
         GetTranslucentShader(device, state, variant, &created);
         if (created) count++;
      }
      return count;
   }

   inline void RegisterShaders()
   {
      constexpr auto type = reshade::api::pipeline_subobject_type::compute_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DOF Prefilter FineWide"), ShaderDefinition{ "Luma_BR_DOFPrefilter", type, nullptr, "main", { { "FUSED_MODE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DOF Prefilter BroadFx"), ShaderDefinition{ "Luma_BR_DOFPrefilter", type, nullptr, "main", { { "FUSED_MODE", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DOF Gather Fine"), ShaderDefinition{ "Luma_BR_DOFGather", type, nullptr, "main", { { "SIZE", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DOF Gather Wide"), ShaderDefinition{ "Luma_BR_DOFGather", type, nullptr, "main", { { "SIZE", "4" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DOF Gather Broad"), ShaderDefinition{ "Luma_BR_DOFGather", type, nullptr, "main", { { "SIZE", "8" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DOF Effects Slope"), ShaderDefinition{ "Luma_BR_DOFEffects", type, nullptr, "main", { { "STEP", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DOF Effects Blur"), ShaderDefinition{ "Luma_BR_DOFEffectsBlur", type, nullptr, "main", { { "STEP", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DOF Amount"), ShaderDefinition{ "Luma_BR_DOFAmount", reshade::api::pipeline_subobject_type::pixel_shader });
   }

   // Around 0xA13896DC (PostEffectSimHDRAndDOF CoC pass): replaces with camera-pitch adaptive CoC shader when enabled
   // outside letterboxed cutscenes so looking far ahead keeps vistas crisp while looking down brings DoF closer.
   struct AmountScope
   {
      AmountScope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, float pitch_down, bool has_pitch, bool cutscene_override)
      {
         if (shader_hash == amount_hash && cutscene_override)
            state.has_smoothed_pitch = false;
         if (!enabled || !adaptive || !OpaqueAlpha::enabled || shader_hash != amount_hash || !has_pitch || cutscene_override) return;
         const com_ptr<ID3D11PixelShader> ps = FindPixelShader(device_data, CompileTimeStringHash("BR DOF Amount"));
         if (!ps) return;
         if (!state.amount_settings)
         {
            const CD3D11_BUFFER_DESC bd(16, D3D11_BIND_CONSTANT_BUFFER);
            if (FAILED(device->CreateBuffer(&bd, nullptr, &state.amount_settings))) return;
         }
         const auto now = std::chrono::steady_clock::now();
         const uint32_t cut_serial = camera_cut_serial.load(std::memory_order_acquire);
         const float dt_raw = state.has_smoothed_pitch ? std::chrono::duration<float>(now - state.last_pitch_time).count() : 0.f;
         const bool cut = (cut_serial != state.last_pitch_cut_serial)
            || (state.has_smoothed_pitch && (std::fabs(pitch_down - state.last_pitch_down) > 0.25f || dt_raw > 0.5f));
         state.last_pitch_cut_serial = cut_serial;
         if (!state.has_smoothed_pitch || cut)
         {
            state.smoothed_pitch = pitch_down;
            state.has_smoothed_pitch = true;
         }
         else
         {
            const float dt = std::clamp(dt_raw, 0.f, 0.25f);
            constexpr float tau_pitch = 0.10255f; // Matches 0.15/frame at 60 fps: 1 - exp(-(1/60) / tau) == 0.15
            const float alpha = 1.f - std::exp(-dt / tau_pitch);
            state.smoothed_pitch += (pitch_down - state.smoothed_pitch) * alpha;
         }
         state.last_pitch_down = pitch_down;
         state.last_pitch_time = now;
         const float cb_data[4] = { state.smoothed_pitch, state.common_blend, 1.f, 0.f };
         new_context->UpdateSubresource(state.amount_settings.get(), 0, nullptr, cb_data, 0, 0);
         context = new_context;
         context->PSGetShader(&orig_ps, nullptr, nullptr);
         context->PSGetConstantBuffers(0, 1, &orig_cb0);
         ID3D11Buffer* cb = state.amount_settings.get();
         context->PSSetConstantBuffers(0, 1, &cb);
         context->PSSetShader(ps.get(), nullptr, 0);
         adaptive_draws++;
      }
      ~AmountScope()
      {
         if (!context) return;
         context->PSSetShader(orig_ps.get(), nullptr, 0);
         ID3D11Buffer* cb = orig_cb0.get();
         context->PSSetConstantBuffers(0, 1, &cb);
      }
      AmountScope(const AmountScope&) = delete;

      ID3D11DeviceContext* context = nullptr;
      com_ptr<ID3D11PixelShader> orig_ps;
      com_ptr<ID3D11Buffer> orig_cb0;
   };

   // Splits translucent reflector-outfit draws (0x8706CDC6) using a private depth buffer copy:
   //   1) Opaque pixels (alpha >= 0.75) render & write depth normally into the main scene depth buffer (staying sharp in DoF),
   //   2) Scene depth is copied to a private depth buffer, and sheer pixels (alpha < 0.75) render with ORIGINAL DepthWrite=ALL
   //      against that private copy — preserving 100% vanilla self-occlusion on overlapping translucent cape folds while keeping
   //      the background depth intact in the main scene depth buffer so DoF never gets a sharp cutout hole!
   inline bool DrawTranslucent(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, uint32_t shader_hash, bool use_forward_shadow, std::function<void()>* original_draw, float near_blur_z = 0.f)
   {
      if (!enabled || !OpaqueAlpha::enabled || shader_hash != translucent_cloth_hash || !original_draw) return false;
      com_ptr<ID3D11BlendState> blend;
      FLOAT factor[4];
      UINT sample_mask;
      context->OMGetBlendState(&blend, factor, &sample_mask);
      if (!blend) return false;
      D3D11_BLEND_DESC bdesc = {};
      blend->GetDesc(&bdesc);
      if (!bdesc.RenderTarget[0].BlendEnable) return false;

      com_ptr<ID3D11DepthStencilState> dss;
      UINT stencil_ref = 0;
      context->OMGetDepthStencilState(&dss, &stencil_ref);
      D3D11_DEPTH_STENCIL_DESC ddesc = CD3D11_DEPTH_STENCIL_DESC(CD3D11_DEFAULT());
      if (dss) dss->GetDesc(&ddesc);
      if (!ddesc.DepthEnable || ddesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO) return false;

      com_ptr<ID3D11RenderTargetView> rtvs[2];
      com_ptr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(2, &rtvs[0], &dsv);
      if (!rtvs[0] || rtvs[1] || !dsv) return false;
      ID3D11RenderTargetView* const rtv_raw = rtvs[0].get();
      com_ptr<ID3D11Resource> depth_res;
      dsv->GetResource(&depth_res);
      com_ptr<ID3D11Texture2D> depth_tex;
      if (!depth_res || FAILED(depth_res->QueryInterface(&depth_tex))) return false;
      D3D11_TEXTURE2D_DESC tdesc = {};
      depth_tex->GetDesc(&tdesc);
      D3D11_DEPTH_STENCIL_VIEW_DESC vdesc = {};
      dsv->GetDesc(&vdesc);
      if (tdesc.SampleDesc.Count != 1 || tdesc.ArraySize != 1) return false;

      ID3D11PixelShader* const op_ps = GetTranslucentShader(device, state, use_forward_shadow ? TranslucentOpaqueShadow : TranslucentOpaque);
      ID3D11PixelShader* const sh_ps = op_ps ? GetTranslucentShader(device, state, use_forward_shadow ? TranslucentSheerShadow : TranslucentSheer) : nullptr;
      if (!op_ps || !sh_ps) return false;

      if (!state.translucent_depth_dsv || state.translucent_depth_w != tdesc.Width || state.translucent_depth_h != tdesc.Height
          || state.translucent_depth_tex_fmt != tdesc.Format || state.translucent_depth_dsv_fmt != vdesc.Format)
      {
         state.translucent_depth = nullptr;
         state.translucent_depth_dsv = nullptr;
         D3D11_TEXTURE2D_DESC copy_desc = tdesc;
         copy_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
         copy_desc.CPUAccessFlags = 0;
         copy_desc.MiscFlags = 0;
         if (FAILED(device->CreateTexture2D(&copy_desc, nullptr, &state.translucent_depth))) return false;
         D3D11_DEPTH_STENCIL_VIEW_DESC copy_vdesc = vdesc;
         copy_vdesc.Flags = 0;
         if (FAILED(device->CreateDepthStencilView(state.translucent_depth.get(), &copy_vdesc, &state.translucent_depth_dsv))) return false;
         state.translucent_depth_w = tdesc.Width;
         state.translucent_depth_h = tdesc.Height;
         state.translucent_depth_tex_fmt = tdesc.Format;
         state.translucent_depth_dsv_fmt = vdesc.Format;
      }

      ID3D11DepthStencilState* pass2_dss = dss.get();
      if (ddesc.DepthFunc == D3D11_COMPARISON_LESS_EQUAL)
      {
         const auto [entry, added] = state.translucent_less_depth_states.try_emplace(dss.get());
         if (added)
         {
            entry->second.first = dss;
            D3D11_DEPTH_STENCIL_DESC less_desc = ddesc;
            less_desc.DepthFunc = D3D11_COMPARISON_LESS; // Keep DepthWriteMask=ALL; Early-Z rejects Pass-1 opaque trim pixels
            device->CreateDepthStencilState(&less_desc, &entry->second.second);
         }
         if (entry->second.second) pass2_dss = entry->second.second.get();
      }

      if (!state.translucent_near_cb)
      {
         const CD3D11_BUFFER_DESC bd(16, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&bd, nullptr, &state.translucent_near_cb))) return false;
      }
      if (state.last_translucent_near_z != near_blur_z)
      {
         const float cb_data[4] = { near_blur_z, 0.f, 0.f, 0.f };
         context->UpdateSubresource(state.translucent_near_cb.get(), 0, nullptr, cb_data, 0, 0);
         state.last_translucent_near_z = near_blur_z;
      }

      com_ptr<ID3D11PixelShader> orig_ps;
      context->PSGetShader(&orig_ps, nullptr, nullptr);
      com_ptr<ID3D11Buffer> orig_cb;
      context->PSGetConstantBuffers(translucent_near_cb_slot, 1, &orig_cb);
      ID3D11Buffer* const near_cb = state.translucent_near_cb.get();
      context->PSSetConstantBuffers(translucent_near_cb_slot, 1, &near_cb);

      // Pass 1: opaque trim/ribbons (and near-blurred foreground cape folds) write to main scene depth normally
      context->PSSetShader(op_ps, nullptr, 0);
      (*original_draw)();

      // Pass 2: ensure private translucent depth has all prior scene depth + Pass-1 opaque trim without repeating
      // 33 MB 4K depth copies on consecutive 0x8706CDC6 draws (runs 1 full CopyResource per contiguous run, then
      // tiny ~3 us depth-only sync of Pass-1 opaque trim into translucent_depth_dsv for draws 2..N!).
      if (!state.translucent_depth_synced || state.translucent_depth_src != depth_tex.get())
      {
         context->CopyResource(state.translucent_depth.get(), depth_tex.get());
         state.translucent_depth_src = depth_tex.get();
         state.translucent_depth_synced = true;
      }
      else
      {
         context->OMSetRenderTargets(0, nullptr, state.translucent_depth_dsv.get());
         context->PSSetShader(op_ps, nullptr, 0);
         (*original_draw)();
      }
      context->OMSetRenderTargets(1, &rtv_raw, state.translucent_depth_dsv.get());
      if (pass2_dss != dss.get()) context->OMSetDepthStencilState(pass2_dss, stencil_ref);
      context->PSSetShader(sh_ps, nullptr, 0);
      (*original_draw)();

      if (pass2_dss != dss.get()) context->OMSetDepthStencilState(dss.get(), stencil_ref);
      context->OMSetRenderTargets(1, &rtv_raw, dsv.get());
      context->PSSetShader(orig_ps.get(), nullptr, 0);
      ID3D11Buffer* const restore_cb = orig_cb.get();
      context->PSSetConstantBuffers(translucent_near_cb_slot, 1, &restore_cb);
      translucent_splits++;
      return true;
   }

   // Returns false if the layers couldn't be made
   inline bool Blur(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state)
   {
      if (!enabled || !OpaqueAlpha::enabled || !state.has_amount) return false;
      const com_ptr<ID3D11ComputeShader> prefilter_fw = FindComputeShader(device_data, CompileTimeStringHash("BR DOF Prefilter FineWide"));
      const com_ptr<ID3D11ComputeShader> prefilter_bfx = FindComputeShader(device_data, CompileTimeStringHash("BR DOF Prefilter BroadFx"));
      const com_ptr<ID3D11ComputeShader> gathers[3] = { FindComputeShader(device_data, CompileTimeStringHash("BR DOF Gather Fine")), FindComputeShader(device_data, CompileTimeStringHash("BR DOF Gather Wide")), FindComputeShader(device_data, CompileTimeStringHash("BR DOF Gather Broad")) };
      const com_ptr<ID3D11ComputeShader> effects_slope = FindComputeShader(device_data, CompileTimeStringHash("BR DOF Effects Slope"));
      const com_ptr<ID3D11ComputeShader> effects_blur = FindComputeShader(device_data, CompileTimeStringHash("BR DOF Effects Blur"));
      if (!prefilter_fw || !prefilter_bfx || !gathers[0] || !gathers[1] || !gathers[2] || !effects_slope) return false;
      com_ptr<ID3D11ShaderResourceView> exposure, merge, effects;
      context->PSGetShaderResources(exposure_slot, 1, &exposure);
      context->PSGetShaderResources(merge_slot, 1, &merge);
      context->PSGetShaderResources(effects_slot, 1, &effects);
      if (!exposure || !merge || !effects) return false;
      com_ptr<ID3D11Resource> resource;
      merge->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(resource->QueryInterface(&texture))) return false;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      if (desc.SampleDesc.Count != 1) return false;

      const float common_target = state.seen_common ? 1.f : 0.f;
      state.seen_common = false;
      const auto now = std::chrono::steady_clock::now();
      const uint32_t cut_serial = camera_cut_serial.load(std::memory_order_acquire);
      const float dt_raw = state.has_common_blend ? std::chrono::duration<float>(now - state.last_common_time).count() : 0.f;
      const bool cut = (cut_serial != state.last_common_cut_serial) || (state.has_common_blend && dt_raw > 0.5f);
      state.last_common_cut_serial = cut_serial;
      if (!state.has_common_blend || cut)
      {
         state.common_blend = common_target;
         state.has_common_blend = true;
      }
      else
      {
         const float dt = std::clamp(dt_raw, 0.f, 0.25f);
         constexpr float tau_common = 0.20f; // Matches ~0.08/frame at 60 fps: 1 - exp(-(1/60) / tau) ~= 0.08
         const float alpha = 1.f - std::exp(-dt / tau_common);
         state.common_blend += (common_target - state.common_blend) * alpha;
      }
      state.last_common_time = now;

      const float scale = (std::max)(float(desc.Height) / 1080.f * size, 0.01f);
      const float clamped_bokeh = std::clamp(bokeh, 0.f, 1.f);
      // Real World: silky smooth optical lens blur (gentle ~0.17 disc weight, 0 hex).
      // The Common: rich circular/6-bladed rounded hexagonal bokeh (up to 1.0 disc, 0.65 hex).
      const float bokeh_strength = clamped_bokeh * (0.20f + 0.80f * state.common_blend);
      const float bokeh_hex = clamped_bokeh * 0.68f * state.common_blend;
      if (!state.settings)
      {
         const CD3D11_BUFFER_DESC buffer_desc(16, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&buffer_desc, nullptr, &state.settings))) return false;
         state.scale = -1.f;
      }
      if (state.scale != scale || state.last_bokeh != bokeh_strength || state.last_hex != bokeh_hex)
      {
         const float data[4] = { scale, bokeh_strength, bokeh_hex, 0.f };
         context->UpdateSubresource(state.settings.get(), 0, nullptr, data, 0, 0);
         state.scale = scale;
         state.last_bokeh = bokeh_strength;
         state.last_hex = bokeh_hex;
      }
      const UINT effects_width = (desc.Width + 7) / 8, effects_height = (desc.Height + 7) / 8;
      if (state.effects_width != effects_width || state.effects_height != effects_height)
      {
         state.effects_width = state.effects_height = 0;
         if (!state.effects[0].Create(device, DXGI_FORMAT_R16G16B16A16_FLOAT, effects_width, effects_height) || !state.effects[1].Create(device, DXGI_FORMAT_R32G32_FLOAT, effects_width, effects_height) || !state.effects[2].Create(device, DXGI_FORMAT_R16G16B16A16_FLOAT, effects_width, effects_height)) return false;
         state.effects_width = effects_width;
         state.effects_height = effects_height;
      }
      for (UINT i = 0; i < std::size(state.levels); i++)
      {
         const UINT divisor = 2u << i;
         if (!state.levels[i].Resize(device, (desc.Width + divisor - 1) / divisor, (desc.Height + divisor - 1) / divisor)) return false;
      }
      const UINT blur_w = state.levels[1].width, blur_h = state.levels[1].height;
      if (effects_blur && (state.effects_blur_width != blur_w || state.effects_blur_height != blur_h))
      {
         state.effects_blur_width = state.effects_blur_height = 0;
         if (state.effects_blur[0].Create(device, DXGI_FORMAT_R16G16B16A16_FLOAT, blur_w, blur_h) && state.effects_blur[1].Create(device, DXGI_FORMAT_R16G16B16A16_FLOAT, blur_w, blur_h))
         {
            state.effects_blur_width = blur_w;
            state.effects_blur_height = blur_h;
         }
      }

      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(context, device_data.uav_max_count);
      ID3D11UnorderedAccessView* const no_uavs[8] = {};
      ID3D11Buffer* const settings = state.settings.get();
      ID3D11SamplerState* const sampler = device_data.sampler_state_linear.get();
      context->CSSetConstantBuffers(0, 1, &settings);
      context->CSSetSamplers(0, 1, &sampler);

      // Fused Pass 1: Fine (1/2) + Wide (1/4) prefilter from a single Merge pass (8 UAVs)
      {
         ID3D11ShaderResourceView* const inputs[4] = { merge.get(), exposure.get(), nullptr, nullptr };
         ID3D11UnorderedAccessView* const outputs[8] = {
            state.levels[0].layers[0].uav.get(), state.levels[0].layers[1].uav.get(), state.levels[0].layers[2].uav.get(), state.levels[0].layers[3].uav.get(),
            state.levels[1].layers[0].uav.get(), state.levels[1].layers[1].uav.get(), state.levels[1].layers[2].uav.get(), state.levels[1].layers[3].uav.get()
         };
         context->CSSetShaderResources(0, 4, inputs);
         context->CSSetUnorderedAccessViews(0, 8, outputs, nullptr);
         context->CSSetShader(prefilter_fw.get(), nullptr, 0);
         context->Dispatch((state.levels[0].width + 7) / 8, (state.levels[0].height + 7) / 8, 1);
         context->CSSetUnorderedAccessViews(0, 8, no_uavs, nullptr);
      }
      // Fused Pass 2: Broad (1/8) + EffectsSmall/AmountSmall (1/8) + EffectsQuarter (1/4) from a single Merge+Effects pass (7 UAVs)
      {
         ID3D11ShaderResourceView* const inputs[4] = { merge.get(), exposure.get(), effects.get(), nullptr };
         ID3D11UnorderedAccessView* const outputs[7] = {
            state.levels[2].layers[0].uav.get(), state.levels[2].layers[1].uav.get(), state.levels[2].layers[2].uav.get(), state.levels[2].layers[3].uav.get(),
            state.effects[0].uav.get(), state.effects[1].uav.get(),
            (effects_blur && state.effects_blur[0].uav) ? state.effects_blur[0].uav.get() : nullptr
         };
         context->CSSetShaderResources(0, 4, inputs);
         context->CSSetUnorderedAccessViews(0, 7, outputs, nullptr);
         context->CSSetShader(prefilter_bfx.get(), nullptr, 0);
         context->Dispatch((state.levels[2].width + 1) / 2, (state.levels[2].height + 1) / 2, 1);
         context->CSSetUnorderedAccessViews(0, 7, no_uavs, nullptr);
      }

      for (UINT i = 0; i < std::size(state.levels); i++)
      {
         const Level& level = state.levels[i];
         const UINT groups_x = (level.width + 7) / 8, groups_y = (level.height + 7) / 8;
         ID3D11ShaderResourceView* const inputs[4] = { level.layers[0].srv.get(), level.layers[1].srv.get(), level.layers[2].srv.get(), level.layers[3].srv.get() };
         ID3D11UnorderedAccessView* const outputs[3] = { level.layers[4].uav.get(), level.layers[5].uav.get(), level.layers[6].uav.get() };
         context->CSSetShaderResources(0, 4, inputs);
         context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
         context->CSSetShader(gathers[i].get(), nullptr, 0);
         context->Dispatch(groups_x, groups_y, 1);
         context->CSSetUnorderedAccessViews(0, 3, no_uavs, nullptr);
      }
      {
         ID3D11ShaderResourceView* const inputs[4] = { state.effects[0].srv.get(), state.effects[1].srv.get(), nullptr, nullptr };
         ID3D11UnorderedAccessView* const outputs[1] = { state.effects[2].uav.get() };
         context->CSSetShaderResources(0, 4, inputs);
         context->CSSetUnorderedAccessViews(0, 1, outputs, nullptr);
         context->CSSetShader(effects_slope.get(), nullptr, 0);
         context->Dispatch((state.effects_width + 7) / 8, (state.effects_height + 7) / 8, 1);
         context->CSSetUnorderedAccessViews(0, 1, no_uavs, nullptr);
      }
      if (effects_blur && state.effects_blur[0].srv && state.effects_blur[1].uav)
      {
         const UINT gx = (state.effects_blur_width + 7) / 8, gy = (state.effects_blur_height + 7) / 8;
         ID3D11ShaderResourceView* const blur_in[2] = { state.effects_blur[0].srv.get(), state.levels[1].layers[2].srv.get() };
         ID3D11UnorderedAccessView* const blur_out[1] = { state.effects_blur[1].uav.get() };
         context->CSSetShaderResources(0, 2, blur_in);
         context->CSSetUnorderedAccessViews(0, 1, blur_out, nullptr);
         context->CSSetShader(effects_blur.get(), nullptr, 0);
         context->Dispatch(gx, gy, 1);
         context->CSSetUnorderedAccessViews(0, 1, no_uavs, nullptr);
      }
      compute_state.Restore(context);
      draws++;
      return true;
   }

   inline bool ShadersReady(const DeviceData& device_data)
   {
      const std::shared_lock lock(s_mutex_shader_objects);
      const auto& cs = device_data.native_compute_shaders;
      const auto has_cs = [&](uint32_t h) { const auto it = cs.find(h); return it != cs.end() && it->second != nullptr; };
      return has_cs(CompileTimeStringHash("BR DOF Prefilter FineWide"))
          && has_cs(CompileTimeStringHash("BR DOF Prefilter BroadFx"))
          && has_cs(CompileTimeStringHash("BR DOF Gather Fine"))
          && has_cs(CompileTimeStringHash("BR DOF Gather Wide"))
          && has_cs(CompileTimeStringHash("BR DOF Gather Broad"))
          && has_cs(CompileTimeStringHash("BR DOF Effects Slope"));
   }

   // Reads fKIDSDOFType (offset 76), fStarWeight (offset 84), and fLensFlareWeight (offset 88) from FinalComposite cb0
   inline void CaptureCompositeConstants(ID3D11DeviceContext* context, DeviceState& state)
   {
      state.captured_this_frame = true;
      com_ptr<ID3D11RenderTargetView> rtv;
      context->OMGetRenderTargets(1, &rtv, nullptr);
      if (rtv)
      {
         com_ptr<ID3D11Resource> res;
         rtv->GetResource(&res);
         com_ptr<ID3D11Texture2D> tex;
         if (res && SUCCEEDED(res->QueryInterface(&tex)))
         {
            D3D11_TEXTURE2D_DESC desc = {};
            tex->GetDesc(&desc);
            state.composite_width = desc.Width;
            state.composite_height = desc.Height;
         }
      }
      com_ptr<ID3D11Buffer> cb0;
      context->PSGetConstantBuffers(0, 1, &cb0);
      if (!cb0) return;
      float cb[24] = {}; // c0..c5 (96 bytes): cb[19]=fKIDSDOFType (off 76), cb[21]=fStarWeight (off 84), cb[22]=fLensFlareWeight (off 88)
      if (!ConstantWatch::Get(cb0.get(), sizeof(cb), cb))
      {
         state.seen_composite = false;
         state.star_active_prev_frame = true;
         state.star_targets_need_clear = true;
         return;
      }
      const bool was_star_active = state.star_active_prev_frame;
      const bool now_star_active = (cb[21] != 0.f || cb[22] != 0.f);
      state.last_dof_type = cb[19];
      state.star_active_prev_frame = now_star_active;
      if (now_star_active)
      {
         state.star_targets_need_clear = true;
      }
      else if (!was_star_active && state.seen_composite)
      {
         // We just completed a frame with star skips where any needed black clears ran
         state.star_targets_need_clear = false;
      }
      state.seen_composite = true;
   }

   // Returns true if this draw is a dead native Star Glare/Flare (14x) or native DoF Blur (7x) pass that can be skipped
   inline bool ShouldSkipDeadPost(ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash)
   {
      const bool try_skip_flare_copy = state.skip_next_flare_copy;
      const UINT expected_flare_w = state.star_merge_width;
      const UINT expected_flare_h = state.star_merge_height;
      state.skip_next_flare_copy = false; // Strict 1-draw window: always clear immediately
      state.star_merge_width = state.star_merge_height = 0;

      if (!skip_dead_post || !state.seen_composite) return false;

      if (try_skip_flare_copy && shader_hash == flare_copy_hash && !state.star_active_prev_frame && expected_flare_w > 0 && expected_flare_h > 0)
      {
         com_array<ID3D11RenderTargetView, 2> rtvs;
         context->OMGetRenderTargets(2, &rtvs[0], nullptr);
         if (rtvs[0] && !rtvs[1])
         {
            com_ptr<ID3D11Resource> res;
            rtvs[0]->GetResource(&res);
            com_ptr<ID3D11Texture2D> tex;
            if (res && SUCCEEDED(res->QueryInterface(&tex)))
            {
               D3D11_TEXTURE2D_DESC desc = {};
               tex->GetDesc(&desc);
               const bool sub_res = (state.composite_width > 0 && state.composite_height > 0)
                  ? (desc.Width < state.composite_width && desc.Height < state.composite_height)
                  : (desc.Width <= 1920 && desc.Height <= 1080);
               const bool match_dim = (desc.Width + 4u >= expected_flare_w && expected_flare_w + 4u >= desc.Width)
                  && (desc.Height + 4u >= expected_flare_h && expected_flare_h + 4u >= desc.Height);
               if (sub_res && match_dim && desc.SampleDesc.Count == 1)
               {
                  if (state.star_targets_need_clear)
                  {
                     constexpr FLOAT black[4] = {};
                     context->ClearRenderTargetView(rtvs[0].get(), black);
                  }
                  skipped_star_passes++;
                  return true;
               }
            }
         }
         return false;
      }

      if (!state.star_active_prev_frame)
      {
         if (shader_hash == star_glare_hash)
         {
            if (state.star_targets_need_clear)
            {
               com_ptr<ID3D11RenderTargetView> rtv;
               context->OMGetRenderTargets(1, &rtv, nullptr);
               if (rtv)
               {
                  constexpr FLOAT black[4] = {};
                  context->ClearRenderTargetView(rtv.get(), black);
               }
            }
            skipped_star_passes++;
            return true;
         }
         if (shader_hash == star_merge_hash)
         {
            com_ptr<ID3D11RenderTargetView> rtv;
            context->OMGetRenderTargets(1, &rtv, nullptr);
            if (rtv)
            {
               if (state.star_targets_need_clear)
               {
                  constexpr FLOAT black[4] = {};
                  context->ClearRenderTargetView(rtv.get(), black);
               }
               com_ptr<ID3D11Resource> res;
               rtv->GetResource(&res);
               com_ptr<ID3D11Texture2D> tex;
               if (res && SUCCEEDED(res->QueryInterface(&tex)))
               {
                  D3D11_TEXTURE2D_DESC desc = {};
                  tex->GetDesc(&desc);
                  state.star_merge_width = desc.Width;
                  state.star_merge_height = desc.Height;
               }
            }
            state.skip_next_flare_copy = (state.star_merge_width > 0 && state.star_merge_height > 0);
            skipped_star_passes++;
            return true;
         }
      }

      if (shader_hash == dof_blur_front_hash || shader_hash == dof_blur_back_hash)
      {
         if (enabled && OpaqueAlpha::enabled && state.has_amount && state.last_blur_ok && state.last_dof_type == 0.f && ShadersReady(device_data))
         {
            state.skipped_native_dof_this_frame = true;
            skipped_dof_passes++;
            return true;
         }
      }

      return false;
   }

   inline ID3D11ShaderResourceView* GetNeutralDofSRV(ID3D11Device* device, DeviceState& state)
   {
      if (!state.neutral_dof_srv && device)
      {
         static constexpr float neutral_in_focus[4] = { 0.f, 0.f, 0.f, 0.5f }; // CoC = 0.5 -> DOFWeight == 0
         const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE);
         const D3D11_SUBRESOURCE_DATA init = { neutral_in_focus, sizeof(neutral_in_focus), 0 };
         if (SUCCEEDED(device->CreateTexture2D(&desc, &init, &state.neutral_dof_tex)) && state.neutral_dof_tex)
            device->CreateShaderResourceView(state.neutral_dof_tex.get(), nullptr, &state.neutral_dof_srv);
      }
      return state.neutral_dof_srv.get();
   }

   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      if (!state.captured_this_frame)
      {
         state.seen_composite = false;
         state.star_active_prev_frame = true;
         state.star_targets_need_clear = true;
         state.last_blur_ok = false;
         state.has_smoothed_pitch = false;
         state.has_common_blend = false;
      }
      state.captured_this_frame = false;
      state.skip_next_flare_copy = false;
      state.skipped_native_dof_this_frame = false;
      state.star_merge_width = state.star_merge_height = 0;
      state.has_amount = false;
      state.last_translucent_near_z = -1.f;
      state.translucent_depth_src = nullptr;
      state.translucent_depth_synced = false;
   }

   inline void OnPresent(DeviceState& state)
   {
      ResetFrameOnRecordThread(state);
   }

   // Around our version of the composite. It looks at the slots of the layers in any case, so they must not hold whatever the game left there
   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, DeviceData& device_data, DeviceState& state, bool is_our_composite)
      {
         if (!is_our_composite) return;
         CaptureCompositeConstants(new_context, state);
         const bool native_dof_skipped = state.skipped_native_dof_this_frame;
         state.skipped_native_dof_this_frame = false;
         const bool blurred = Blur(device, new_context, device_data, state);
         state.last_blur_ok = blurred;
         state.has_amount = false;
         new_context->PSGetShaderResources(layers_slot, layers_count, &originals[0]);
         new_context->PSGetShaderResources(effects_blur_slot, 1, &original_effects_blur);
         ID3D11ShaderResourceView* layers[layers_count] = {};
         ID3D11ShaderResourceView* fx_blur = nullptr;
         if (blurred)
         {
            for (UINT i = 0; i < std::size(state.levels); i++)
            {
               const Level& level = state.levels[i];
               layers[i * 2] = level.layers[4].srv.get(); // Near
               layers[i * 2 + 1] = level.layers[5].srv.get(); // Behind
               layers[6 + i] = level.layers[6].srv.get(); // Guide
            }
            layers[9] = state.effects[2].srv.get();
            fx_blur = state.effects_blur[1].srv.get();
         }
         else if (native_dof_skipped)
         {
            // Native DoF blur passes were skipped on this frame; bind a neutral in-focus fallback (alpha=0.5 -> weight=0)
            // so FinalComposite's fallback BlendDOF never samples stale previous-frame blur layers.
            if (ID3D11ShaderResourceView* const neutral = GetNeutralDofSRV(device, state))
            {
               new_context->PSGetShaderResources(blur_front_slot, 1, &orig_blur_front);
               new_context->PSGetShaderResources(merge_slot, 1, &orig_merge);
               new_context->PSGetShaderResources(blur_back_slot, 1, &orig_blur_back);
               ID3D11ShaderResourceView* n = neutral;
               new_context->PSSetShaderResources(blur_front_slot, 1, &n);
               new_context->PSSetShaderResources(merge_slot, 1, &n);
               new_context->PSSetShaderResources(blur_back_slot, 1, &n);
               replaced_native_fallback = true;
            }
         }
         new_context->PSSetShaderResources(layers_slot, layers_count, layers);
         new_context->PSSetShaderResources(effects_blur_slot, 1, &fx_blur);
         context = new_context;
      }
      ~Scope()
      {
         if (!context) return;
         ID3D11ShaderResourceView* layers[layers_count];
         for (UINT i = 0; i < layers_count; i++) layers[i] = originals[i].get();
         context->PSSetShaderResources(layers_slot, layers_count, layers);
         ID3D11ShaderResourceView* fx_blur = original_effects_blur.get();
         context->PSSetShaderResources(effects_blur_slot, 1, &fx_blur);
         if (replaced_native_fallback)
         {
            ID3D11ShaderResourceView* f = orig_blur_front.get();
            ID3D11ShaderResourceView* m = orig_merge.get();
            ID3D11ShaderResourceView* b = orig_blur_back.get();
            context->PSSetShaderResources(blur_front_slot, 1, &f);
            context->PSSetShaderResources(merge_slot, 1, &m);
            context->PSSetShaderResources(blur_back_slot, 1, &b);
         }
      }
      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change
      com_array<ID3D11ShaderResourceView, layers_count> originals;
      com_ptr<ID3D11ShaderResourceView> original_effects_blur;
      com_ptr<ID3D11ShaderResourceView> orig_blur_front, orig_merge, orig_blur_back;
      bool replaced_native_fallback = false;
   };
}
