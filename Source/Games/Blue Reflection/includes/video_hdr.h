#pragma once

// HDR for the pre-rendered videos (see "VideoHDR.hlsl" for what they look like).
// The game plays them with DirectShow and its own presenter ("CDX11KTGLVMRAllocator", Direct3D 9), but draws the picture itself, as a 2D image onto the finished image, in every one of its own frames.
// So there is no second window and no second swap chain to deal with, and nothing here touches the player, its threads or its timing: the draw stays as it is,
// and the same geometry is drawn once more into the "highlights" of the HDR output (see "hdr_output.h"), with what HDR adds. Interface and fades on top cover both.
// If anything doesn't fit, the video simply stays SDR.
namespace VideoHDR
{
   constexpr uint32_t draw_hash = 0x5D15CFEE, draw_alpha_hash = 0x987DC89C, draw_logo_hash = 0x639234B9; // The game's 2D shaders. It uses the first one (inferred from the logs of three sessions)
   constexpr UINT thumb_width = 64, thumb_height = 36; // Same in the shader
   constexpr float small_gain = 3.5f, large_gain = 1.1f; // "VideoGain()"

   inline bool enabled = true;
   inline float strength = 1.f;
   inline std::atomic<uint32_t> draws = 0, players = 0; // "players": Direct3D 9 devices that exist right now

   struct Map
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

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      com_ptr<ID3D11Texture2D> copy; // Of the picture, as the player can replace it at any time
      com_ptr<ID3D11ShaderResourceView> copy_srv;
      Map thumbs[2], states[2], gains[2], smooth[2];
      UINT width = 0, height = 0;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, view_format = DXGI_FORMAT_UNKNOWN;
      UINT current = 0; // Of the thumbs and states
      com_ptr<ID3D11Buffer> settings;
      com_ptr<ID3D11BlendState> add;
      LARGE_INTEGER last_time = {};
      uint32_t unused_frames = 0;
      std::vector<uint32_t> reported; // The shaders that there was a message about
   };

   inline void RegisterShaders()
   {
      constexpr auto compute = reshade::api::pipeline_subobject_type::compute_shader;
      constexpr auto pixel = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video Thumb"), ShaderDefinition{ "Luma_BR_VideoAnalysis", compute, nullptr, "main", { { "PASS", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video State"), ShaderDefinition{ "Luma_BR_VideoAnalysis", compute, nullptr, "main", { { "PASS", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video Moments"), ShaderDefinition{ "Luma_BR_VideoAnalysis", compute, nullptr, "main", { { "PASS", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video Blur X"), ShaderDefinition{ "Luma_BR_VideoAnalysis", compute, nullptr, "main", { { "PASS", "3" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video Solve"), ShaderDefinition{ "Luma_BR_VideoAnalysis", compute, nullptr, "main", { { "PASS", "4" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video Blur Y"), ShaderDefinition{ "Luma_BR_VideoAnalysis", compute, nullptr, "main", { { "PASS", "5" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video Smooth X"), ShaderDefinition{ "Luma_BR_VideoAnalysis", compute, nullptr, "main", { { "PASS", "6" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video Smooth Y"), ShaderDefinition{ "Luma_BR_VideoAnalysis", compute, nullptr, "main", { { "PASS", "7" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video HDR"), ShaderDefinition{ "Luma_BR_VideoHDR", pixel, nullptr, "main", { { "INTERFACE", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video HDR Alpha"), ShaderDefinition{ "Luma_BR_VideoHDR", pixel, nullptr, "main", { { "INTERFACE", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Video HDR Logo"), ShaderDefinition{ "Luma_BR_VideoHDR", pixel, nullptr, "main", { { "INTERFACE", "1" } } });
   }

   inline bool IsActive()
   {
      if (!HDROutput::enabled || cb_luma_global_settings.DisplayMode != DisplayModeType::HDR) return false;
      const bool needs_ui_scale = std::fabs(cb_luma_global_settings.ScenePaperWhite - cb_luma_global_settings.UIPaperWhite) > 0.5f;
      return (enabled && strength > 0.f) || needs_ui_scale;
   }

   // The picture of a video: 8 bits, without mips, large, and filled from outside of the engine. All of the game's videos are 1920x1080
   inline bool IsVideo(ID3D11ShaderResourceView* srv, com_ptr<ID3D11Texture2D>& texture, D3D11_TEXTURE2D_DESC& desc, D3D11_SHADER_RESOURCE_VIEW_DESC& view)
   {
      com_ptr<ID3D11Resource> resource;
      srv->GetResource(&resource);
      if (!resource || FAILED(resource->QueryInterface(&texture))) return false;
      texture->GetDesc(&desc);
      srv->GetDesc(&view);
      const bool format = view.Format == DXGI_FORMAT_B8G8R8A8_UNORM || view.Format == DXGI_FORMAT_B8G8R8X8_UNORM || view.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
      if (!format || view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || desc.Width < 1280 || desc.Height < 720 || desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1) return false;
      if ((desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) != 0) return true; // With Direct3D 9, nothing else in the game does that
      if (desc.Width != 1920 || desc.Height != 1080) return false; // Could be a font or the pictures of the interface
      return desc.Usage == D3D11_USAGE_DYNAMIC || (players != 0 && desc.Usage == D3D11_USAGE_DEFAULT && (desc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0);
   }

   inline void Report(DeviceState& state, uint32_t shader_hash, const D3D11_TEXTURE2D_DESC& desc, const char* result)
   {
      if (state.reported.size() >= 8 || std::find(state.reported.begin(), state.reported.end(), shader_hash) != state.reported.end()) return;
      state.reported.push_back(shader_hash);
      char message[200];
      snprintf(message, sizeof(message), "Blue Reflection: video %ux%u, format %u, %s, drawn by 0x%08X: %s", desc.Width, desc.Height, uint32_t(desc.Format), (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED) != 0 ? "shared" : desc.Usage == D3D11_USAGE_DYNAMIC ? "dynamic" : "default", shader_hash, result);
      reshade::log::message(reshade::log::level::info, message);
   }

   inline bool Create(ID3D11Device* device, DeviceState& state, const D3D11_TEXTURE2D_DESC& desc, DXGI_FORMAT view_format)
   {
      if (state.width == desc.Width && state.height == desc.Height && state.format == desc.Format && state.view_format == view_format) return true;
      state.width = 0;
      state.copy = nullptr;
      state.copy_srv = nullptr;
      const CD3D11_TEXTURE2D_DESC copy_desc(desc.Format, desc.Width, desc.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE);
      const CD3D11_SHADER_RESOURCE_VIEW_DESC copy_view(D3D11_SRV_DIMENSION_TEXTURE2D, view_format, 0, 1);
      if (FAILED(device->CreateTexture2D(&copy_desc, nullptr, &state.copy)) || FAILED(device->CreateShaderResourceView(state.copy.get(), &copy_view, &state.copy_srv))) return false;
      for (UINT i = 0; i < 2; i++)
      {
         if (!state.thumbs[i].Create(device, DXGI_FORMAT_R16G16B16A16_FLOAT, thumb_width, thumb_height) || !state.gains[i].Create(device, DXGI_FORMAT_R16G16B16A16_FLOAT, (desc.Width + 3) / 4, (desc.Height + 3) / 4)) return false;
         if (!state.states[i].Create(device, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1) || !state.smooth[i].Create(device, DXGI_FORMAT_R16G16B16A16_FLOAT, desc.Width, desc.Height)) return false;
      }
      if (!state.settings)
      {
         const CD3D11_BUFFER_DESC settings_desc(32, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&settings_desc, nullptr, &state.settings))) return false;
      }
      if (!state.add)
      {
         CD3D11_BLEND_DESC blend{ CD3D11_DEFAULT() };
         blend.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE };
         if (FAILED(device->CreateBlendState(&blend, &state.add))) return false;
      }
      state.last_time = {};
      state.width = desc.Width;
      state.height = desc.Height;
      state.format = desc.Format;
      state.view_format = view_format;
      return true;
   }

   // Around the draw of a video. Gives it a copy of the picture, so that both draws see the same one, and adds the light of HDR after it
   struct Scope
   {
      using Passes = com_ptr<ID3D11ComputeShader>[8]; // "PASS" of the shader

      Scope(ID3D11Device* new_device, ID3D11DeviceContext* new_context, DeviceData& device_data, DeviceState& new_state, HDROutput::DeviceState& new_hdr_state, uint32_t shader_hash, std::function<void()>* new_original_draw) :
         device(new_device), state(new_state), hdr_state(new_hdr_state), sampler(device_data.sampler_state_linear.get()), original_draw(new_original_draw)
      {
         const bool known = shader_hash == draw_hash || shader_hash == draw_alpha_hash || shader_hash == draw_logo_hash;
         if (!known && players == 0) return;
         new_context->PSGetShaderResources(0, 1, &original_srv);
         if (!original_srv) return;
         com_ptr<ID3D11Texture2D> texture;
         D3D11_TEXTURE2D_DESC desc;
         D3D11_SHADER_RESOURCE_VIEW_DESC view;
         if (!IsVideo(original_srv.get(), texture, desc, view)) return;
         if (!known)
         {
            Report(state, shader_hash, desc, "unknown shader, stays SDR");
            return;
         }
         if (!IsActive()) return;

         com_ptr<ID3D11DepthStencilView> dsv;
         target = HDROutput::GetTarget(new_context, rtv, dsv);
         com_ptr<ID3D11Texture2D> target_texture;
         if (!target || FAILED(target->QueryInterface(&target_texture))) return;
         D3D11_TEXTURE2D_DESC target_desc;
         target_texture->GetDesc(&target_desc);
         {
            const std::shared_lock lock(device_data.mutex);
            to_screen = device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(target.get()));
         }
         if (target_desc.SampleDesc.Count != 1 || (to_screen && target_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT))
         {
            Report(state, shader_hash, desc, "unknown target, stays SDR");
            return;
         }

         const Passes passes = { FindComputeShader(device_data, CompileTimeStringHash("BR Video Thumb")), FindComputeShader(device_data, CompileTimeStringHash("BR Video State")), FindComputeShader(device_data, CompileTimeStringHash("BR Video Moments")), FindComputeShader(device_data, CompileTimeStringHash("BR Video Blur X")),
            FindComputeShader(device_data, CompileTimeStringHash("BR Video Solve")), FindComputeShader(device_data, CompileTimeStringHash("BR Video Blur Y")), FindComputeShader(device_data, CompileTimeStringHash("BR Video Smooth X")), FindComputeShader(device_data, CompileTimeStringHash("BR Video Smooth Y")) };
         shader = FindPixelShader(device_data, shader_hash == draw_logo_hash ? CompileTimeStringHash("BR Video HDR Logo") : shader_hash == draw_alpha_hash ? CompileTimeStringHash("BR Video HDR Alpha") : CompileTimeStringHash("BR Video HDR"));
         for (const auto& pass : passes) if (!pass) return; // Still compiling
         if (!shader || !Create(device, state, desc, view.Format)) return;
         if (!to_screen)
         {
            sidecar_rtv = HDROutput::AcquireVideoSidecar(device, new_context, hdr_state, target.get(), target_desc.Width, target_desc.Height);
            if (!sidecar_rtv) return;
         }

         new_context->CopySubresourceRegion(state.copy.get(), 0, 0, 0, 0, texture.get(), 0, nullptr);
         Analyze(new_context, device_data, passes);
         ID3D11ShaderResourceView* const copy = state.copy_srv.get();
         new_context->PSSetShaderResources(0, 1, &copy);
         context = new_context;
         state.unused_frames = 0;
         Report(state, shader_hash, desc, to_screen ? "HDR, on the screen" : "HDR");
      }

      // After the game's draw, and after it covered the highlights of the picture behind it
      ~Scope()
      {
         if (!context) return;
         ID3D11ShaderResourceView* const inputs[4] = { state.copy_srv.get(), state.smooth[1].srv.get(), state.states[state.current].srv.get(), state.gains[0].srv.get() };
         com_ptr<ID3D11ShaderResourceView> previous[4];
         com_ptr<ID3D11RenderTargetView> previous_rtv;
         com_ptr<ID3D11DepthStencilView> previous_dsv;
         com_ptr<ID3D11PixelShader> previous_shader;
         com_ptr<ID3D11Buffer> previous_settings;
         com_ptr<ID3D11SamplerState> previous_sampler;
         com_ptr<ID3D11BlendState> blend;
         com_ptr<ID3D11DepthStencilState> depth;
         FLOAT factor[4];
         UINT sample_mask, stencil_ref;
         context->PSGetShaderResources(0, 4, &previous[0]);
         context->OMGetRenderTargets(1, &previous_rtv, &previous_dsv);
         context->PSGetShader(&previous_shader, nullptr, nullptr);
         context->PSGetConstantBuffers(1, 1, &previous_settings);
         context->PSGetSamplers(1, 1, &previous_sampler);
         context->OMGetBlendState(&blend, factor, &sample_mask);
         context->OMGetDepthStencilState(&depth, &stencil_ref);

         ID3D11RenderTargetView* const output = to_screen ? rtv.get() : sidecar_rtv.get();
         ID3D11Buffer* const settings = state.settings.get();
         context->OMSetRenderTargets(1, &output, nullptr); // It covers the whole picture, nothing is in front of it
         context->OMSetBlendState(state.add.get(), nullptr, sample_mask);
         context->PSSetShaderResources(0, 4, inputs);
         context->PSSetConstantBuffers(1, 1, &settings);
         context->PSSetSamplers(1, 1, &sampler);
         context->PSSetShader(shader.get(), nullptr, 0);
         (*original_draw)();

         ID3D11ShaderResourceView* srvs[4] = { original_srv.get(), previous[1].get(), previous[2].get(), previous[3].get() };
         ID3D11Buffer* const buffer = previous_settings.get();
         ID3D11SamplerState* const old_sampler = previous_sampler.get();
         ID3D11RenderTargetView* const previous_output = previous_rtv.get();
         context->PSSetShader(previous_shader.get(), nullptr, 0);
         context->PSSetConstantBuffers(1, 1, &buffer);
         context->PSSetSamplers(1, 1, &old_sampler);
         context->PSSetShaderResources(0, 4, srvs);
         context->OMSetBlendState(blend.get(), factor, sample_mask);
         context->OMSetDepthStencilState(depth.get(), stencil_ref);
         context->OMSetRenderTargets(1, &previous_output, previous_dsv.get());
         draws++;
      }
      Scope(const Scope&) = delete;

      void Analyze(ID3D11DeviceContext* new_context, DeviceData& device_data, const Passes& passes)
      {
         LARGE_INTEGER now, frequency;
         QueryPerformanceCounter(&now);
         QueryPerformanceFrequency(&frequency);
         const float seconds = state.last_time.QuadPart ? float(double(now.QuadPart - state.last_time.QuadPart) / frequency.QuadPart) : 1000.f; // Starts anew after a pause or with another video
         state.last_time = now;
         const float scene_white = (std::max)(cb_luma_global_settings.ScenePaperWhite, 1.f);
         const float ui_white = (std::max)(cb_luma_global_settings.UIPaperWhite, 1.f);
         const float peak = (std::max)(cb_luma_global_settings.ScenePeakWhite / scene_white * 0.9f, 1.f);
         const float itm_strength = enabled ? (std::max)(strength, 0.f) : 0.f;
         const auto gain = [&](float value) { return (std::min)(1.f + (value - 1.f) * itm_strength, peak); };
         const float scene_to_ui = scene_white / ui_white;
         const float peak_scale = (std::max)(cb_luma_global_settings.ScenePeakWhite / ui_white * 0.9f, scene_to_ui);
         const float values[8] = { seconds, gain(small_gain), gain(large_gain), HDROutput::IsBlending(new_context) ? 0.f : 1.f, scene_to_ui, peak_scale, 0.f, 0.f };
         new_context->UpdateSubresource(state.settings.get(), 0, nullptr, values, 0, 0);

         DrawStateStack<DrawStateStackType::Compute> compute_state;
         compute_state.Cache(new_context, device_data.uav_max_count);
         ID3D11Buffer* const settings = state.settings.get();
         ID3D11SamplerState* const sampler = device_data.sampler_state_linear.get();
         new_context->CSSetConstantBuffers(1, 1, &settings);
         new_context->CSSetSamplers(0, 1, &sampler);
         const auto run = [&](UINT pass, const Map& output, UINT width, UINT height, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b = nullptr, ID3D11ShaderResourceView* c = nullptr)
         {
            ID3D11ShaderResourceView* const none[3] = {};
            ID3D11ShaderResourceView* const inputs[3] = { a, b, c };
            ID3D11UnorderedAccessView* uav = output.uav.get();
            new_context->CSSetShaderResources(0, 3, none); // Can be the output of now
            new_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            new_context->CSSetShaderResources(0, 3, inputs);
            new_context->CSSetShader(passes[pass].get(), nullptr, 0);
            new_context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
            uav = nullptr;
            new_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
         };
         const UINT last = state.current, next = state.current = 1 - state.current;
         run(0, state.thumbs[next], thumb_width, thumb_height, state.copy_srv.get());
         run(1, state.states[next], 1, 1, state.thumbs[next].srv.get(), state.thumbs[last].srv.get(), state.states[last].srv.get());
         const UINT width = (state.width + 3) / 4, height = (state.height + 3) / 4;
         const auto& [gain_a, gain_b] = state.gains;
         run(2, gain_a, width, height, state.copy_srv.get());
         run(3, gain_b, width, height, gain_a.srv.get());
         run(4, gain_a, width, height, gain_b.srv.get());
         run(3, gain_b, width, height, gain_a.srv.get());
         run(5, gain_a, width, height, gain_b.srv.get());
         run(6, state.smooth[0], state.width, state.height, state.copy_srv.get());
         run(7, state.smooth[1], state.width, state.height, state.smooth[0].srv.get());
         compute_state.Restore(new_context);
      }

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change
      ID3D11Device* device;
      DeviceState& state;
      HDROutput::DeviceState& hdr_state;
      ID3D11SamplerState* sampler;
      std::function<void()>* original_draw;
      com_ptr<ID3D11ShaderResourceView> original_srv;
      com_ptr<ID3D11RenderTargetView> rtv, sidecar_rtv;
      com_ptr<ID3D11Resource> target;
      com_ptr<ID3D11PixelShader> shader;
      bool to_screen = false;
   };

   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      if (!state.width || ++state.unused_frames < 300) return;
      state = {}; // The next video can take a while, this is 45 MB
   }

   inline void OnPresent(DeviceState& state)
   {
      ResetFrameOnRecordThread(state);
   }

   inline void OnInitDevice(reshade::api::device* device)
   {
      if (device->get_api() == reshade::api::device_api::d3d9) players++;
   }

   inline void OnDestroyDevice(reshade::api::device* device)
   {
      if (device->get_api() == reshade::api::device_api::d3d9 && players > 0) players--;
   }

   inline void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::init_device>(OnInitDevice);
      reshade::register_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
   }

   inline void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::init_device>(OnInitDevice);
      reshade::unregister_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
   }
}
