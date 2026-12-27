#pragma once

#include <dxgi1_4.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "FidelityFX/host/backends/dx11/ffx_dx11.h"
#include "FidelityFX/host/ffx_frameinterpolation.h"
#include "FidelityFX/host/ffx_opticalflow.h"

#include "fg_camera.h"
#include "fg_dlssg.h"
#include "fg_fsr_dx12.h"
#include "fg_xess.h"

// Frame generation: shows two pictures for every frame of the game, a generated one and then the real one. See "notes/PLAN-framegen.md".
//  - Timing: both are presented right after each other with vsync, so the display itself spaces them evenly. For that the game has to make at least half as many frames as the display shows,
//    and it never makes more: every frame takes two refreshes. No thread or timer of ours is involved.
//  - Backends: NVIDIA DLSS-G (direct NGX D3D12), AMD FidelityFX DX12 (FSR 4.0.2 ML on RDNA 4 / FSR 3.1.6 on other DX12 GPUs, with native DX11 FSR 3 fallback), and Intel XeSS-FG 1.3 (via virtual DX12 swapchain bridge).
//    Only one backend context is ever allocated at a time; switching backends releases the previous one completely first.
//  - Interface: it would be torn apart, so interpolation runs on the picture without it ("clean"). That one goes to the screen the same way as the real one: "DrawClean" for the copy of the game,
//    "OnDisplayComposed" for the pass of Luma. Where both differ is interface, and it goes back onto the generated picture, see "Luma_BR_FrameGenerationInterface.hlsl". The same goes for everything that ReShade draws.
namespace FrameGeneration
{
   enum class Mode : int
   {
      Off = 0,
      On = 1,
      Repeat = 2, // Shows every frame twice, only to test the timing
   };

   // Stored in ReShade.ini under "FrameGeneration" (0 = Off and 1 = Auto stay backward compatible with the old bool setting)
   enum class UserBackend : int
   {
      Off = 0,
      Auto = 1,
      DLSS = 2,
      FSR = 3,
      XeSS = 4,
      Count = 5,
   };
   inline constexpr const char* user_backend_names[int(UserBackend::Count)] = { "Off", "Auto", "DLSS", "FSR", "XeSS" };

   enum class Backend : int
   {
      None = 0,
      DLSSG = 1,
      FSR_DX12 = 2,
      FSR_DX11 = 3,
      XeSS = 4,
   };

   inline constexpr const char* GetBackendShortName(Backend b)
   {
      switch (b)
      {
      case Backend::DLSSG: return "DLSS";
      case Backend::FSR_DX12: return "FSR";
      case Backend::FSR_DX11: return "FSR 3 (DX11)";
      case Backend::XeSS: return "XeSS";
      default: return "Off";
      }
   }

   inline int chosen = int(UserBackend::Off); // The setting (UserBackend)
   inline std::atomic<Mode> mode = Mode::Off; // For this frame, see "Update()"
   inline std::atomic<Backend> active_backend = Backend::None;
   inline int queue_length = 2; // Pictures that may wait for the display

   constexpr int minimum_refresh_rate = 100; // Below, the game would run at less than 50 fps for it
   inline std::atomic<int> refresh_rate = 0; // Of the display that shows the game. 0 = not known yet
   inline std::atomic<float> late_share = 0.f; // Of the last frames: how many took longer than their two pictures. The display then shows the second one for too long
   inline std::atomic<HWND> target_window = nullptr;

   // Hardware / DLL availability probed once on device creation (zero VRAM)
   inline std::atomic<bool> probed = false;
   inline std::atomic<UINT> gpu_vendor = 0;
   inline std::atomic<bool> dlssg_supported = false;
   inline std::atomic<bool> fsr_dx12_supported = false;
   inline std::atomic<bool> xess_supported = false;
   inline std::string dlssg_unavailable_reason = "Requires an NVIDIA RTX 40/50 GPU and Windows HAGS.";
   inline std::string xess_unavailable_reason = "Requires libxess_fg.dll and libxell.dll.";

   // Per-backend runtime failure latches (cleared if user picks another backend or resets)
   inline std::atomic<bool> dlssg_failed = false;
   inline std::atomic<bool> fsr_dx12_failed = false;
   inline std::atomic<bool> fsr_dx11_failed = false;
   inline std::atomic<bool> xess_failed = false;

   // Refreshes for each picture. Fast displays get more than one: at 180/240 Hz the game would have to make 90/120 fps otherwise
   inline int GetInterval() { return std::clamp((refresh_rate + 60) / 120, 1, 4); }
   inline int GetNeededFps() { return int(std::lround(float(refresh_rate) / float(2 * GetInterval()))); }

   inline std::atomic<uint32_t> frames = 0, generated = 0, resets = 0, failures = 0, clean_copies = 0, whole_copies = 0; // Since the start
   inline std::atomic<int> applied_latency = 0;
   inline std::atomic<float> cost_ms = 0.f; // Of the graphics card
#if DEVELOPMENT
   inline bool repeat = false, debug_view = false, use_clean = true;
   inline bool dev_force_fsr_dx11 = false;
   inline bool dev_ignore_refresh_rate = false;
   // DLSS-G silhouette/dilation live tuning knobs:
   // dilate_mode: 0=off(flag=0), 1=1px color-aware depth+mv(flag=0), 2=1px color-aware depth+mv(flag=1),
   //              3=1px uncond depth+mv(flag=0), 4=1px uncond mv-only(flag=1), 5=hybrid 1px+color-aware 2px(flag=0),
   //              6=1px uncond depth+mv(flag=1)
   inline int dev_dlssg_dilate_mode = 5;
   inline float dev_dlssg_color_thresh = 0.10f;
   inline float dev_dlssg_depth_scale = 0.f;
   inline float dev_dlssg_min_sep = 18.f;
   inline float dev_dlssg_near_far = 0.f;
   inline float dev_dlssg_jitter_scale = 1.f;
   inline std::atomic<int> dump_step = 0;
   inline std::filesystem::path dump_folder;
#endif

   inline bool IsBackendAvailable(UserBackend ub)
   {
      switch (ub)
      {
      case UserBackend::Off: return true;
      case UserBackend::Auto:
         return (dlssg_supported && !dlssg_failed) || (fsr_dx12_supported && !fsr_dx12_failed) || !fsr_dx11_failed || (xess_supported && !xess_failed);
      case UserBackend::DLSS: return dlssg_supported && !dlssg_failed;
      case UserBackend::FSR: return (fsr_dx12_supported && !fsr_dx12_failed) || !fsr_dx11_failed;
      case UserBackend::XeSS: return xess_supported && !xess_failed;
      default: return false;
      }
   }

   inline Backend ResolveBackend(int user_choice)
   {
      const UserBackend ub = UserBackend(std::clamp(user_choice, 0, int(UserBackend::Count) - 1));
      const auto pick_fsr = []() -> Backend
      {
#if DEVELOPMENT
         if (dev_force_fsr_dx11) return fsr_dx11_failed ? Backend::None : Backend::FSR_DX11;
#endif
         if (fsr_dx12_supported && !fsr_dx12_failed) return Backend::FSR_DX12;
         return fsr_dx11_failed ? Backend::None : Backend::FSR_DX11;
      };
      switch (ub)
      {
      case UserBackend::Off: return Backend::None;
      case UserBackend::DLSS: return (dlssg_supported && !dlssg_failed) ? Backend::DLSSG : Backend::None;
      case UserBackend::FSR: return pick_fsr();
      case UserBackend::XeSS: return (xess_supported && !xess_failed) ? Backend::XeSS : Backend::None;
      case UserBackend::Auto:
      {
         const UINT vendor = gpu_vendor.load(std::memory_order_relaxed);
         if (vendor == 0x10DE && dlssg_supported && !dlssg_failed) return Backend::DLSSG;
         if (vendor == 0x8086 && xess_supported && !xess_failed) return Backend::XeSS;
         if (const Backend fsr = pick_fsr(); fsr != Backend::None) return fsr;
         if (dlssg_supported && !dlssg_failed) return Backend::DLSSG;
         if (xess_supported && !xess_failed) return Backend::XeSS;
         return Backend::None;
      }
      default: return Backend::None;
      }
   }

   inline void OnCreateDevice(ID3D11Device* device)
   {
      if (!device || probed.exchange(true)) return;
      com_ptr<IDXGIDevice> dxgi_dev;
      com_ptr<IDXGIAdapter> adapter;
      if (SUCCEEDED(device->QueryInterface(&dxgi_dev)) && SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter)
      {
         DXGI_ADAPTER_DESC desc = {};
         if (SUCCEEDED(adapter->GetDesc(&desc))) gpu_vendor = desc.VendorId;
      }
#if ENABLE_NGX && ENABLE_D3D12_INTEROP
      dlssg_supported = DlssGBackend::Probe(adapter.get(), &dlssg_unavailable_reason);
#else
      dlssg_supported = false;
#endif
#if ENABLE_FSR4 && ENABLE_D3D12_INTEROP
      fsr_dx12_supported = FsrDx12Backend::Probe();
#else
      fsr_dx12_supported = false;
#endif
#if ENABLE_XESS && ENABLE_D3D12_INTEROP
      {
         const std::filesystem::path dir = XeSSFgBackend::GetAddonDir();
         std::error_code ec;
         xess_supported = std::filesystem::exists(dir / XeSSFgBackend::kXellDll, ec)
            && std::filesystem::exists(dir / XeSSFgBackend::kXefgDll, ec);
         if (!xess_supported) xess_unavailable_reason = "libxess_fg.dll or libxell.dll not found next to the addon.";
      }
#else
      xess_supported = false;
#endif
      reshade::log::message(reshade::log::level::info, std::format("Blue Reflection: Frame Generation backends available — DLSS-G: {}, FSR DX12: {}, FSR DX11: yes, XeSS-FG: {} (Auto -> {})",
         dlssg_supported.load() ? "yes" : "no", fsr_dx12_supported.load() ? "yes" : "no", xess_supported.load() ? "yes" : "no",
         GetBackendShortName(ResolveBackend(int(UserBackend::Auto)))).c_str());
   }

   struct Texture
   {
      com_ptr<ID3D11Texture2D> texture;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11ShaderResourceView> srv;
      com_ptr<ID3D11UnorderedAccessView> uav;
   };

   // What Super Resolution got for this frame
   struct Scene
   {
      com_ptr<ID3D11Resource> motion_vectors, depth;
      com_ptr<ID3D11ShaderResourceView> motion_vectors_srv, depth_srv;
      uint32_t render_width = 0, render_height = 0;
      float jitter_x = 0.f, jitter_y = 0.f, fov = 0.f, near_plane = 0.f, far_plane = 0.f;
      uint64_t frame = 0;
      bool cut = false;
      CameraFrame camera;
      com_ptr<ID3D11ComputeShader> interface_shader; // Null while it is still compiling
      com_ptr<ID3D11ComputeShader> encode_pq_shader;
      com_ptr<ID3D11ComputeShader> decode_pq_shader;
      com_ptr<ID3D11ComputeShader> dilate_shader;
   };

   // Of the thread that presents, except for "clean"
   struct State
   {
      com_ptr<ID3D11Device> device;
      com_ptr<ID3D11DeviceContext> context;
      com_ptr<IDXGIAdapter> adapter;
      D3D11_TEXTURE2D_DESC desc = {}; // Of the back buffer
      Texture real, between, output, composed;
      Texture pq_in, pq_out; // For HDR PQ conversion (DLSS-G FP16 PQ or XeSS-FG R10G10B10A2 PQ)
      DXGI_FORMAT pq_format = DXGI_FORMAT_UNKNOWN;
      Texture fg_dilated_depth, fg_dilated_mv; // Closest-depth dilated depth/MVs for DLSS-G silhouette AA fringes
      com_ptr<ID3D11Buffer> fg_dilate_cb;
      uint32_t fg_dilate_w = 0, fg_dilate_h = 0;
      Scene scene;
      std::atomic<bool> has_scene = false;
      bool is_composed = false;
      uint64_t last_frame = UINT64_MAX;
      uint64_t frame_id = 0;
      std::chrono::steady_clock::time_point last_time = {};
      Backend running_backend = Backend::None;

      // Native DX11 FSR 3.1.0 fallback state
      void* scratch = nullptr;
      FfxInterface backend = {};
      FfxFrameInterpolationContext interpolation = {};
      FfxOpticalflowContext flow = {};
      bool has_interpolation = false, has_flow = false;
      uint32_t render_width = 0, render_height = 0;
      FfxDimensions2D flow_size = {};
      com_ptr<ID3D11Texture2D> previous_depth, dilated_depth, dilated_motion, flow_vectors, flow_cuts;

      // DX12 interop backends (at most one initialized at a time)
#if ENABLE_NGX && ENABLE_D3D12_INTEROP
      DlssGBackend dlssg;
#endif
#if ENABLE_FSR4 && ENABLE_D3D12_INTEROP
      FsrDx12Backend fsr_dx12;
#endif
#if ENABLE_XESS && ENABLE_D3D12_INTEROP
      XeSSFgBackend xess;
#endif

      int errors = 0;
      std::atomic<int> without_scene = 0; // Frames in a row
      com_ptr<ID3D11Buffer> interface_constants;
      float interface_white = 0.f; // In there

      struct Timer
      {
         com_ptr<ID3D11Query> disjoint, start, end;
         bool running = false;
      } timers[4];
      uint32_t timer = 0;

      std::mutex clean_mutex;
      Texture clean; // Filled by the thread that records the frame, on its context
      std::atomic<uint32_t> cleaned = 0; // Since it was created
   };
   inline State& Get()
   {
      static State* const state = new State(); // Never released on exit, the driver can be gone by then
      return *state;
   }

   inline const char* GetActiveProviderName()
   {
      const Backend b = active_backend.load(std::memory_order_relaxed);
      const State& state = Get();
      switch (b)
      {
#if ENABLE_NGX && ENABLE_D3D12_INTEROP
      case Backend::DLSSG: return state.dlssg.ProviderName();
#endif
#if ENABLE_FSR4 && ENABLE_D3D12_INTEROP
      case Backend::FSR_DX12: return state.fsr_dx12.ProviderName();
#endif
      case Backend::FSR_DX11: return "FSR 3 (DX11)";
#if ENABLE_XESS && ENABLE_D3D12_INTEROP
      case Backend::XeSS: return state.xess.ProviderName();
#endif
      default: return "Off";
      }
   }

   inline bool IsActive() { return mode != Mode::Off; }
   inline bool IsGenerating() { return mode == Mode::On; }

   // Once per frame, before its present. While it can't work it has to be off: it would only hold the game at half the refresh rate
   inline void Update(HWND window, bool has_super_resolution)
   {
      if (window) target_window.store(window, std::memory_order_relaxed);
      static uint32_t count = 0;
      if (count++ % 64 == 0) // The window can be moved to another display
      {
         MONITORINFOEXW info = {};
         info.cbSize = sizeof(info);
         DEVMODEW display = {};
         display.dmSize = sizeof(display);
         const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
         if (monitor && GetMonitorInfoW(monitor, &info) && EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &display)) refresh_rate = int(display.dmDisplayFrequency);
      }
      const Backend resolved = ResolveBackend(chosen);
      bool hz_ok = refresh_rate >= minimum_refresh_rate;
#if DEVELOPMENT
      if (dev_ignore_refresh_rate) hz_ok = true;
#endif
      Mode wanted = chosen != int(UserBackend::Off) && resolved != Backend::None && has_super_resolution && hz_ok ? Mode::On : Mode::Off;
#if DEVELOPMENT
      if (repeat) wanted = Mode::Repeat;
#endif
      active_backend.store(wanted == Mode::On ? resolved : Backend::None, std::memory_order_relaxed);
      if (mode.exchange(wanted) != wanted) late_share = 0.f;
   }

   // The D3D11 part of the library reports errors with exceptions, which its own functions don't catch. The pointer is volatile because the compiler takes C functions for ones that never throw
   template <typename Function, typename... Arguments>
   bool Call(Function* function, Arguments... arguments)
   {
      Function* volatile pointer = function;
      try
      {
         return pointer(arguments...) == FFX_OK;
      }
      catch (...)
      {
         return false;
      }
   }

   inline void ReleaseFsrDx11Contexts(State& state)
   {
      if (state.has_interpolation) Call(ffxFrameInterpolationContextDestroy, &state.interpolation);
      if (state.has_flow) Call(ffxOpticalflowContextDestroy, &state.flow);
      state.has_interpolation = state.has_flow = false;
      std::free(state.scratch);
      state.scratch = nullptr;
      state.backend = {};
      state.previous_depth = state.dilated_depth = state.dilated_motion = state.flow_vectors = state.flow_cuts = nullptr;
      state.render_width = state.render_height = 0;
   }

   inline void ReleaseActiveBackend(State& state)
   {
      ReleaseFsrDx11Contexts(state);
#if ENABLE_NGX && ENABLE_D3D12_INTEROP
      state.dlssg.Release();
#endif
#if ENABLE_FSR4 && ENABLE_D3D12_INTEROP
      state.fsr_dx12.Release();
#endif
#if ENABLE_XESS && ENABLE_D3D12_INTEROP
      state.xess.Release();
#endif
      state.pq_in = state.pq_out = {};
      state.pq_format = DXGI_FORMAT_UNKNOWN;
      state.fg_dilated_depth = state.fg_dilated_mv = {};
      state.fg_dilate_cb = nullptr;
      state.fg_dilate_w = state.fg_dilate_h = 0;
      state.running_backend = Backend::None;
      state.last_frame = UINT64_MAX;
      state.errors = 0;
   }

   inline void Release()
   {
      State& state = Get();
      ReleaseActiveBackend(state);
      state.real = state.between = state.output = state.composed = {};
      state.scene = {};
      state.has_scene = false;
      for (auto& timer : state.timers) timer = {};
      state.interface_constants = nullptr;
      {
         const std::lock_guard lock(state.clean_mutex);
         state.clean = {};
         state.cleaned = 0;
      }
      state.desc = {};
      state.adapter = nullptr;
      state.context = nullptr;
      state.device = nullptr;
   }

   inline void OnDestroyDevice(ID3D11Device* device)
   {
      if (Get().device.get() == device) Release();
   }

   inline bool CreateTexture(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& like, UINT bind, Texture& result)
   {
      const CD3D11_TEXTURE2D_DESC desc(like.Format, like.Width, like.Height, 1, 1, bind);
      result = {};
      return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &result.texture))
         && ((bind & D3D11_BIND_RENDER_TARGET) == 0 || SUCCEEDED(device->CreateRenderTargetView(result.texture.get(), nullptr, &result.rtv)))
         && ((bind & D3D11_BIND_SHADER_RESOURCE) == 0 || SUCCEEDED(device->CreateShaderResourceView(result.texture.get(), nullptr, &result.srv)))
         && ((bind & D3D11_BIND_UNORDERED_ACCESS) == 0 || SUCCEEDED(device->CreateUnorderedAccessView(result.texture.get(), nullptr, &result.uav)));
   }

   inline void RegisterShaders()
   {
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Frame Generation Interface"), ShaderDefinition{ "Luma_BR_FrameGenerationInterface", reshade::api::pipeline_subobject_type::compute_shader });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Frame Generation Encode PQ"), ShaderDefinition{ "Luma_BR_FrameGenerationColor", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "encode_pq_cs" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Frame Generation Decode PQ"), ShaderDefinition{ "Luma_BR_FrameGenerationColor", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "decode_pq_cs" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Frame Generation Dilate"), ShaderDefinition{ "Luma_BR_FrameGenerationColor", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "dilate_fg_cs", { { "DILATE_FG", "1" } } });
   }

   // After Super Resolution, on the immediate context. The textures stay as they are until the present
   inline void SetScene(Scene&& scene)
   {
      if (!IsGenerating()) return;
      Get().scene = std::move(scene);
      Get().has_scene = true;
   }

   // Right after the game's copy to the screen, with all of its state still set, on the context that records it: the same copy, but from the picture before the interface, into a texture of ours.
   // "source" is that picture and "highlights" its HDR part with the shader for both. Without them the finished picture is taken once more
   inline void DrawClean(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11ShaderResourceView* highlights, ID3D11PixelShader* with_highlights, const std::function<void()>& original_draw)
   {
      if (!IsGenerating()) return;
      State& state = Get();
      if (state.without_scene.load(std::memory_order_relaxed) > 6 && !state.has_scene.load(std::memory_order_relaxed)) return;
      com_ptr<ID3D11RenderTargetView> target;
      {
         const std::lock_guard lock(state.clean_mutex);
         target = state.clean.rtv;
      }
      if (!target) return;
      com_array<ID3D11RenderTargetView, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs;
      com_ptr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
      com_ptr<ID3D11ShaderResourceView> srvs[2];
      context->PSGetShaderResources(0, 2, &srvs[0]);
      com_ptr<ID3D11PixelShader> shader;
      context->PSGetShader(&shader, nullptr, nullptr);

      ID3D11RenderTargetView* const rtv = target.get();
      context->OMSetRenderTargets(1, &rtv, dsv.get());
      ID3D11ShaderResourceView* const ours[2] = { source ? source : srvs[0].get(), highlights };
      context->PSSetShaderResources(0, highlights ? 2 : 1, ours);
      if (highlights) context->PSSetShader(with_highlights, nullptr, 0);
      original_draw();
      if (highlights) context->PSSetShader(shader.get(), nullptr, 0);
      ID3D11ShaderResourceView* const theirs[2] = { srvs[0].get(), srvs[1].get() };
      context->PSSetShaderResources(0, highlights ? 2 : 1, theirs);
      ID3D11RenderTargetView* original[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) original[i] = rtvs[i].get();
      context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, original, dsv.get());
      state.cleaned++;
      (source ? clean_copies : whole_copies)++;
   }

   // Luma's last pass, that turns the picture of the game into the one for the display, once more for ours
   inline void OnDisplayComposed(ID3D11DeviceContext* context, const std::function<void(ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target)>& compose)
   {
      State& state = Get();
      if (!IsGenerating() || !state.has_scene || !state.composed.rtv || state.cleaned == 0) return;
      compose(state.clean.srv.get(), state.composed.rtv.get());
      state.is_composed = true;
   }

   inline DXGI_FORMAT GetFormat(FfxSurfaceFormat format)
   {
      switch (format)
      {
      case FFX_SURFACE_FORMAT_R32_UINT: return DXGI_FORMAT_R32_UINT;
      case FFX_SURFACE_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
      case FFX_SURFACE_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
      case FFX_SURFACE_FORMAT_R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
      case FFX_SURFACE_FORMAT_R16G16_SINT: return DXGI_FORMAT_R16G16_SINT;
      default: return DXGI_FORMAT_UNKNOWN;
      }
   }

   inline bool CreateShared(ID3D11Device* device, const FfxCreateResourceDescription& shared, com_ptr<ID3D11Texture2D>& result)
   {
      const CD3D11_TEXTURE2D_DESC desc(GetFormat(shared.resourceDescription.format), shared.resourceDescription.width, shared.resourceDescription.height, 1, (std::max)(1u, shared.resourceDescription.mipCount), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
      result = nullptr;
      return desc.Format != DXGI_FORMAT_UNKNOWN && SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &result));
   }

   inline FfxResource GetResource(ID3D11Resource* resource, FfxResourceStates resource_state = FFX_RESOURCE_STATE_COMPUTE_READ)
   {
      FfxResource result = {}; // The library's own function for this doesn't link, see "FSR.cpp"
      if (!resource) return result;
      result.resource = resource;
      result.state = resource_state;
      result.description = GetFfxResourceDescriptionDX11(resource);
      return result;
   }

   // The interpolation has one buffer (all the rest are textures), and the D3D11 part of the library can't create it: it leaves out that it's a structured one, so the view fails.
   // This lets it create a similar one that works, and puts the right one in its place. The library is a static one from this repository, so its memory always looks like this
   inline FfxCreateResourceFunc original_create_resource = nullptr;
   inline FfxErrorCode CreateResource(FfxInterface* backend, const FfxCreateResourceDescription* description, FfxUInt32 effect, FfxResourceInternal* result)
   {
      const FfxResourceDescription& wanted = description->resourceDescription;
      if (wanted.type != FFX_RESOURCE_TYPE_BUFFER || wanted.format != FFX_SURFACE_FORMAT_UNKNOWN || (wanted.usage & FFX_RESOURCE_USAGE_UAV) == 0) return original_create_resource(backend, description, effect, result);
      FfxCreateResourceDescription similar = *description;
      similar.resourceDescription.format = FFX_SURFACE_FORMAT_R32_UINT;
      const FfxErrorCode error = original_create_resource(backend, &similar, effect, result);
      if (error != FFX_OK) return error;
      struct Entry
      {
         ID3D11Resource* resource;
         FfxResourceDescription description;
         ID3D11ShaderResourceView* srv;
         ID3D11UnorderedAccessView* uavs[16];
      };
      static_assert(sizeof(Entry) == 0xB0);
      Entry& entry = (*reinterpret_cast<Entry**>(static_cast<uint8_t*>(backend->scratchBuffer) + 0xC8))[result->internalIndex];
      ID3D11Device* const device = static_cast<ID3D11Device*>(backend->device);
      const CD3D11_BUFFER_DESC desc(wanted.size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, wanted.stride);
      const std::vector<uint8_t> zeros(wanted.size);
      const D3D11_SUBRESOURCE_DATA data = { zeros.data() };
      com_ptr<ID3D11Buffer> buffer;
      com_ptr<ID3D11ShaderResourceView> srv;
      com_ptr<ID3D11UnorderedAccessView> uav;
      if (FAILED(device->CreateBuffer(&desc, &data, &buffer)) || FAILED(device->CreateShaderResourceView(buffer.get(), nullptr, &srv)) || FAILED(device->CreateUnorderedAccessView(buffer.get(), nullptr, &uav))) return FFX_ERROR_BACKEND_API_ERROR;
      const auto replace = [](auto*& slot, auto& ours)
      {
         ours.get()->AddRef();
         if (slot) slot->Release();
         slot = ours.get();
      };
      ID3D11Buffer* resource = static_cast<ID3D11Buffer*>(entry.resource);
      replace(resource, buffer);
      entry.resource = resource;
      replace(entry.srv, srv);
      replace(entry.uavs[0], uav);
      entry.description.format = FFX_SURFACE_FORMAT_UNKNOWN;
      return FFX_OK;
   }

   inline bool CreateFsrDx11Contexts(State& state, uint32_t render_width, uint32_t render_height)
   {
      if (state.has_interpolation && state.has_flow && state.render_width == render_width && state.render_height == render_height) return true;
      ReleaseFsrDx11Contexts(state);
      constexpr uint32_t effects = 2;
      const size_t size = ffxGetScratchMemorySizeDX11(effects);
      state.scratch = std::calloc(size, 1);
      if (!state.scratch || !Call(ffxGetInterfaceDX11, &state.backend, ffxGetDeviceDX11(state.device.get()), state.scratch, size, effects)) return false;
      original_create_resource = state.backend.fpCreateResource;
      state.backend.fpCreateResource = CreateResource;
      FfxOpticalflowContextDescription flow = {};
      flow.backendInterface = state.backend;
      flow.resolution = { state.desc.Width, state.desc.Height };
      state.has_flow = Call(ffxOpticalflowContextCreate, &state.flow, &flow);
      FfxFrameInterpolationContextDescription interpolation = {};
      interpolation.backendInterface = state.backend;
      interpolation.flags = state.desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? FFX_FRAMEINTERPOLATION_ENABLE_HDR_COLOR_INPUT : 0;
      interpolation.maxRenderSize = { render_width, render_height };
      interpolation.displaySize = { state.desc.Width, state.desc.Height };
      interpolation.backBufferFormat = ffxGetSurfaceFormatDX11(state.desc.Format);
      state.has_interpolation = state.has_flow && Call(ffxFrameInterpolationContextCreate, &state.interpolation, &interpolation);
      if (!state.has_interpolation) return false;
      FfxOpticalflowSharedResourceDescriptions flow_shared = {};
      FfxFrameInterpolationSharedResourceDescriptions shared = {};
      if (!Call(ffxOpticalflowGetSharedResourceDescriptions, &state.flow, &flow_shared) || !Call(ffxFrameInterpolationGetSharedResourceDescriptions, &state.interpolation, &shared)) return false;
      ID3D11Device* const device = state.device.get();
      if (!CreateShared(device, flow_shared.opticalFlowVector, state.flow_vectors) || !CreateShared(device, flow_shared.opticalFlowSCD, state.flow_cuts) || !CreateShared(device, shared.reconstructedPrevNearestDepth, state.previous_depth)
         || !CreateShared(device, shared.dilatedDepth, state.dilated_depth) || !CreateShared(device, shared.dilatedMotionVectors, state.dilated_motion)) return false;
      state.flow_size = { flow_shared.opticalFlowVector.resourceDescription.width, flow_shared.opticalFlowVector.resourceDescription.height };
      state.render_width = render_width;
      state.render_height = render_height;
      return true;
   }

   inline bool EnsurePqTextures(State& state, DXGI_FORMAT format)
   {
      if (state.pq_in.texture && state.pq_out.texture && state.pq_format == format) return true;
      state.pq_in = state.pq_out = {};
      D3D11_TEXTURE2D_DESC like = state.desc;
      like.Format = format;
      if (!CreateTexture(state.device.get(), like, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, state.pq_in)
         || !CreateTexture(state.device.get(), like, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, state.pq_out))
      {
         state.pq_in = state.pq_out = {};
         state.pq_format = DXGI_FORMAT_UNKNOWN;
         return false;
      }
      state.pq_format = format;
      return true;
   }

   inline bool EnsureDilatedTextures(State& state, uint32_t w, uint32_t h)
   {
      if (state.fg_dilated_depth.uav && state.fg_dilated_mv.uav && state.fg_dilate_w == w && state.fg_dilate_h == h) return true;
      state.fg_dilated_depth = state.fg_dilated_mv = {};
      state.fg_dilate_cb = nullptr;
      state.fg_dilate_w = state.fg_dilate_h = 0;
      D3D11_TEXTURE2D_DESC d = {};
      d.Width = w;
      d.Height = h;
      d.Format = DXGI_FORMAT_R32_FLOAT;
      if (!CreateTexture(state.device.get(), d, D3D11_BIND_UNORDERED_ACCESS, state.fg_dilated_depth)) return false;
      d.Format = DXGI_FORMAT_R16G16_FLOAT;
      if (!CreateTexture(state.device.get(), d, D3D11_BIND_UNORDERED_ACCESS, state.fg_dilated_mv))
      {
         state.fg_dilated_depth = {};
         return false;
      }
      state.fg_dilate_w = w;
      state.fg_dilate_h = h;
      return true;
   }

   inline bool RunDilatePass(State& state, ID3D11ShaderResourceView* color_srv, float radius, float color_thresh, float dilate_depth)
   {
      const Scene& scene = state.scene;
      if (!scene.dilate_shader || !scene.depth_srv || !scene.motion_vectors_srv || !color_srv) return false;
      if (!EnsureDilatedTextures(state, scene.render_width, scene.render_height)) return false;
      const float params[4] = { radius, color_thresh, dilate_depth, 0.f };
      if (!state.fg_dilate_cb)
      {
         const CD3D11_BUFFER_DESC desc(sizeof(params), D3D11_BIND_CONSTANT_BUFFER);
         const D3D11_SUBRESOURCE_DATA data = { params };
         if (FAILED(state.device->CreateBuffer(&desc, &data, &state.fg_dilate_cb))) return false;
      }
      else
      {
         state.context->UpdateSubresource(state.fg_dilate_cb.get(), 0, nullptr, params, 0, 0);
      }
      ID3D11DeviceContext* const context = state.context.get();
      ID3D11Buffer* const cb = state.fg_dilate_cb.get();
      ID3D11ShaderResourceView* const srvs[3] = { scene.depth_srv.get(), scene.motion_vectors_srv.get(), color_srv };
      ID3D11UnorderedAccessView* const uavs[2] = { state.fg_dilated_depth.uav.get(), state.fg_dilated_mv.uav.get() };
      ID3D11ShaderResourceView* const no_srvs[3] = {};
      ID3D11UnorderedAccessView* const no_uavs[2] = {};
      context->CSSetShader(scene.dilate_shader.get(), nullptr, 0);
      context->CSSetConstantBuffers(0, 1, &cb);
      context->CSSetShaderResources(0, 3, srvs);
      context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
      context->Dispatch((scene.render_width + 7) / 8, (scene.render_height + 7) / 8, 1);
      context->CSSetUnorderedAccessViews(0, 2, no_uavs, nullptr);
      context->CSSetShaderResources(0, 3, no_srvs);
      return true;
   }

   inline void RunColorPass(ID3D11DeviceContext* context, ID3D11ComputeShader* shader, ID3D11ShaderResourceView* src, ID3D11UnorderedAccessView* dst, UINT w, UINT h)
   {
      ID3D11ShaderResourceView* const no_srv = nullptr;
      ID3D11UnorderedAccessView* const no_uav = nullptr;
      context->CSSetShader(shader, nullptr, 0);
      context->CSSetShaderResources(0, 1, &src);
      context->CSSetUnorderedAccessViews(0, 1, &dst, nullptr);
      context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
      context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
      context->CSSetShaderResources(0, 1, &no_srv);
   }

#if DEVELOPMENT
   inline void Dump(State& state, ID3D11Resource* resource, const char* name)
   {
      com_ptr<ID3D11Texture2D> texture, staging;
      if (!resource || FAILED(resource->QueryInterface(&texture))) return;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      const CD3D11_TEXTURE2D_DESC staging_desc(desc.Format, desc.Width, desc.Height, 1, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
      if (FAILED(state.device->CreateTexture2D(&staging_desc, nullptr, &staging))) return;
      state.context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, texture.get(), 0, nullptr);
      D3D11_MAPPED_SUBRESOURCE mapped;
      if (FAILED(state.context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
      const size_t row = desc.Width * (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4);
      if (FILE* file = _wfopen((dump_folder / (std::string("fg_") + name + "_" + std::to_string(desc.Width) + "x" + std::to_string(desc.Height) + "_f" + std::to_string(desc.Format) + ".raw")).c_str(), L"wb"))
      {
         for (UINT y = 0; y < desc.Height; y++) std::fwrite(static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, 1, row, file);
         std::fclose(file);
      }
      state.context->Unmap(staging.get(), 0);
   }
#endif

   inline void OnBackendError(State& state, Backend b)
   {
      failures++;
      if (++state.errors < 5) return;
      ReleaseActiveBackend(state);
      switch (b)
      {
      case Backend::DLSSG: dlssg_failed = true; break;
      case Backend::FSR_DX12: fsr_dx12_failed = true; break;
      case Backend::FSR_DX11: fsr_dx11_failed = true; break;
      case Backend::XeSS: xess_failed = true; break;
      default: break;
      }
      reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: {} frame generation failed repeatedly and was disabled", GetBackendShortName(b)).c_str());
   }

   inline GenStatus GenerateFsrDx11(State& state, ID3D11Resource* clean, float white, float milliseconds, bool reset)
   {
      const Scene& scene = state.scene;
      if (!CreateFsrDx11Contexts(state, scene.render_width, scene.render_height))
      {
         ReleaseFsrDx11Contexts(state);
         return GenStatus::Failed;
      }
      const FfxCommandList commands = ffxGetCommandListDX11(state.context.get());
      const FfxBackbufferTransferFunction transfer = state.desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? FFX_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;

      FfxFrameInterpolationPrepareDescription prepare = {};
      prepare.commandList = commands;
      prepare.renderSize = { scene.render_width, scene.render_height };
      prepare.jitterOffset = { scene.jitter_x, scene.jitter_y };
      prepare.motionVectorScale = { 1.f, 1.f };
      prepare.frameTimeDelta = milliseconds;
      prepare.cameraNear = scene.near_plane;
      prepare.cameraFar = scene.far_plane;
      prepare.viewSpaceToMetersFactor = 0.01f;
      prepare.cameraFovAngleVertical = scene.fov;
      prepare.depth = GetResource(scene.depth.get());
      prepare.motionVectors = GetResource(scene.motion_vectors.get());
      prepare.frameID = state.frame_id;
      prepare.dilatedDepth = GetResource(state.dilated_depth.get(), FFX_RESOURCE_STATE_UNORDERED_ACCESS);
      prepare.dilatedMotionVectors = GetResource(state.dilated_motion.get(), FFX_RESOURCE_STATE_UNORDERED_ACCESS);
      prepare.reconstructedPrevDepth = GetResource(state.previous_depth.get(), FFX_RESOURCE_STATE_UNORDERED_ACCESS);

      FfxOpticalflowDispatchDescription flow = {};
      flow.commandList = commands;
      flow.color = GetResource(clean);
      flow.opticalFlowVector = GetResource(state.flow_vectors.get(), FFX_RESOURCE_STATE_UNORDERED_ACCESS);
      flow.opticalFlowSCD = GetResource(state.flow_cuts.get(), FFX_RESOURCE_STATE_UNORDERED_ACCESS);
      flow.reset = reset;
      flow.backbufferTransferFunction = transfer;
      flow.minMaxLuminance = { 0.f, white };

      FfxFrameInterpolationDispatchDescription dispatch = {};
      dispatch.commandList = commands;
      dispatch.displaySize = { state.desc.Width, state.desc.Height };
      dispatch.renderSize = prepare.renderSize;
      dispatch.currentBackBuffer = GetResource(clean);
#if DEVELOPMENT
      if (debug_view) dispatch.flags |= FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW;
#endif
      dispatch.output = GetResource(state.between.texture.get(), FFX_RESOURCE_STATE_UNORDERED_ACCESS);
      dispatch.interpolationRect = { 0, 0, int32_t(state.desc.Width), int32_t(state.desc.Height) };
      dispatch.opticalFlowVector = GetResource(state.flow_vectors.get());
      dispatch.opticalFlowSceneChangeDetection = GetResource(state.flow_cuts.get());
      dispatch.opticalFlowBufferSize = state.flow_size;
      dispatch.opticalFlowScale = { 1.f / float(state.desc.Width), 1.f / float(state.desc.Height) };
      dispatch.opticalFlowBlockSize = 8;
      dispatch.cameraNear = scene.near_plane;
      dispatch.cameraFar = scene.far_plane;
      dispatch.cameraFovAngleVertical = scene.fov;
      dispatch.viewSpaceToMetersFactor = 0.01f;
      dispatch.frameTimeDelta = milliseconds;
      dispatch.reset = reset;
      dispatch.backBufferTransferFunction = transfer;
      dispatch.minMaxLuminance[0] = 0.f;
      dispatch.minMaxLuminance[1] = white;
      dispatch.frameID = state.frame_id;
      dispatch.dilatedDepth = GetResource(state.dilated_depth.get());
      dispatch.dilatedMotionVectors = GetResource(state.dilated_motion.get());
      dispatch.reconstructedPrevDepth = GetResource(state.previous_depth.get());

      const bool ok = Call(ffxFrameInterpolationPrepare, &state.interpolation, static_cast<const FfxFrameInterpolationPrepareDescription*>(&prepare))
         && Call(ffxOpticalflowContextDispatch, &state.flow, static_cast<const FfxOpticalflowDispatchDescription*>(&flow))
         && Call(ffxFrameInterpolationDispatch, &state.interpolation, static_cast<const FfxFrameInterpolationDispatchDescription*>(&dispatch));
      if (!ok) return GenStatus::Failed;
      return reset ? GenStatus::Skipped : GenStatus::Generated;
   }

   // Makes the picture between the last frame and this one, into "output". False if there is none: no scene, a cut, or the first one. Changes the compute state
   inline bool Generate(State& state, float white, float interface_white)
   {
      const bool has_scene = state.has_scene.exchange(false, std::memory_order_acq_rel), is_composed = std::exchange(state.is_composed, false);
      if (!has_scene || state.cleaned < 3 || !state.scene.motion_vectors || !state.scene.depth || !state.scene.interface_shader) return false;
      const Scene& scene = state.scene;
      const Backend wanted = active_backend.load(std::memory_order_relaxed);
      if (wanted == Backend::None) return false;

      if (state.running_backend != wanted)
      {
         ReleaseActiveBackend(state);
         state.running_backend = wanted;
      }

      const auto now = std::chrono::steady_clock::now();
      const float milliseconds = std::clamp(std::chrono::duration<float, std::milli>(now - state.last_time).count(), 1.f, 100.f);
      state.last_time = now;
      const bool reset = scene.cut || state.last_frame + 1 != scene.frame;
      state.last_frame = scene.frame;
      if (reset) state.frame_id += 2; // FSR also starts again after a gap
      else
      {
         state.frame_id++;
         late_share = late_share * 0.98f + (milliseconds * float(refresh_rate) > 2500.f * float(GetInterval()) ? 0.02f : 0.f);
      }

      const Texture& clean_texture = is_composed ? state.composed : state.clean;
      ID3D11Texture2D* color_src = clean_texture.texture.get();
      ID3D11ShaderResourceView* color_src_srv = clean_texture.srv.get();
#if DEVELOPMENT
      if (!use_clean)
      {
         color_src = state.real.texture.get();
         color_src_srv = state.real.srv.get();
      }
#endif
      const bool is_hdr = state.desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
      const bool needs_pq = is_hdr && (wanted == Backend::DLSSG || wanted == Backend::XeSS);
      if (needs_pq)
      {
         if (!scene.encode_pq_shader || !scene.decode_pq_shader) return false; // Still compiling
         const DXGI_FORMAT pq_fmt = wanted == Backend::XeSS ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
         if (!EnsurePqTextures(state, pq_fmt))
         {
            OnBackendError(state, wanted);
            state.last_frame = UINT64_MAX;
            return false;
         }
         RunColorPass(state.context.get(), scene.encode_pq_shader.get(), color_src_srv, state.pq_in.uav.get(), state.desc.Width, state.desc.Height);
      }

      GenStatus status = GenStatus::Failed;
      switch (wanted)
      {
#if ENABLE_NGX && ENABLE_D3D12_INTEROP
      case Backend::DLSSG:
      {
#if DEVELOPMENT
         const int dmode = dev_dlssg_dilate_mode;
         const float cthresh = dev_dlssg_color_thresh;
         const float dscale = dev_dlssg_depth_scale;
         const float min_sep = dev_dlssg_min_sep;
         const float near_far = dev_dlssg_near_far;
         const float jscale = dev_dlssg_jitter_scale;
#else
         const int dmode = 5;
         const float cthresh = 0.10f;
         const float dscale = 0.f;
         const float min_sep = 18.f;
         const float near_far = 0.f;
         const float jscale = 1.f;
#endif
         bool run_dil = false, flag_dilated = false;
         float radius = 1.f, thresh = cthresh, dil_depth = 1.f;
         if (dmode == 1) { run_dil = true; flag_dilated = false; radius = 1.f; thresh = cthresh; dil_depth = 1.f; }
         else if (dmode == 2) { run_dil = true; flag_dilated = true; radius = 1.f; thresh = cthresh; dil_depth = 1.f; }
         else if (dmode == 3) { run_dil = true; flag_dilated = false; radius = 1.f; thresh = 0.f; dil_depth = 1.f; }
         else if (dmode == 4) { run_dil = true; flag_dilated = true; radius = 1.f; thresh = 0.f; dil_depth = 0.f; }
         else if (dmode == 5) { run_dil = true; flag_dilated = false; radius = 2.f; thresh = cthresh; dil_depth = 1.f; }
         else if (dmode == 6) { run_dil = true; flag_dilated = true; radius = 1.f; thresh = 0.f; dil_depth = 1.f; }
         const bool dilated = run_dil && RunDilatePass(state, color_src_srv, radius, thresh, dil_depth);
         status = state.dlssg.Generate(state.device.get(), state.context.get(), state.adapter.get(),
            needs_pq ? state.pq_in.texture.get() : color_src,
            (dilated && dil_depth > 0.5f) ? state.fg_dilated_depth.texture.get() : scene.depth.get(),
            dilated ? state.fg_dilated_mv.texture.get() : scene.motion_vectors.get(),
            needs_pq ? state.pq_out.texture.get() : state.between.texture.get(),
            state.desc.Width, state.desc.Height, scene.render_width, scene.render_height,
            needs_pq ? state.pq_format : state.desc.Format, is_hdr,
            scene.jitter_x * jscale, scene.jitter_y * jscale, scene.camera, reset, dilated && flag_dilated,
            dscale, min_sep, near_far);
         break;
      }
#endif
#if ENABLE_FSR4 && ENABLE_D3D12_INTEROP
      case Backend::FSR_DX12:
         status = state.fsr_dx12.Generate(state.device.get(), state.context.get(), state.adapter.get(),
            color_src, scene.depth.get(), scene.motion_vectors.get(), state.between.texture.get(),
            state.desc.Width, state.desc.Height, scene.render_width, scene.render_height,
            state.desc.Format, scene.jitter_x, scene.jitter_y, milliseconds, white, scene.camera, state.frame_id, reset);
         break;
#endif
      case Backend::FSR_DX11:
         status = GenerateFsrDx11(state, color_src, white, milliseconds, reset);
         break;
#if ENABLE_XESS && ENABLE_D3D12_INTEROP
      case Backend::XeSS:
         status = state.xess.Generate(state.device.get(), state.context.get(), state.adapter.get(), target_window.load(std::memory_order_relaxed),
            needs_pq ? state.pq_in.texture.get() : color_src, scene.depth.get(), scene.motion_vectors.get(),
            needs_pq ? state.pq_out.texture.get() : state.between.texture.get(),
            state.desc.Width, state.desc.Height, scene.render_width, scene.render_height,
            needs_pq ? state.pq_format : state.desc.Format, is_hdr,
            scene.jitter_x, scene.jitter_y, scene.camera, reset);
         break;
#endif
      default:
         break;
      }

      if (status == GenStatus::Failed)
      {
         OnBackendError(state, wanted);
         state.last_frame = UINT64_MAX;
         return false;
      }
      state.errors = 0;
      if (status == GenStatus::Skipped)
      {
         resets++;
         return false;
      }

      if (needs_pq)
         RunColorPass(state.context.get(), scene.decode_pq_shader.get(), state.pq_out.srv.get(), state.between.uav.get(), state.desc.Width, state.desc.Height);

      ID3D11DeviceContext* const context = state.context.get();
      const float constants[4] = { std::pow((std::max)(interface_white, 1.f) / srgb_white_level, 1.f / 2.2f) };
      if (!state.interface_constants)
      {
         const CD3D11_BUFFER_DESC desc(sizeof(constants), D3D11_BIND_CONSTANT_BUFFER);
         const D3D11_SUBRESOURCE_DATA data = { constants };
         if (FAILED(state.device->CreateBuffer(&desc, &data, &state.interface_constants))) return false;
      }
      else if (constants[0] != state.interface_white) context->UpdateSubresource(state.interface_constants.get(), 0, nullptr, constants, 0, 0);
      state.interface_white = constants[0];
      ID3D11Buffer* const buffer = state.interface_constants.get();
      context->CSSetConstantBuffers(0, 1, &buffer);
      ID3D11UnorderedAccessView* const no_uavs[8] = {}; // Backends may leave UAVs bound
      context->CSSetUnorderedAccessViews(0, 8, no_uavs, nullptr);
      ID3D11ShaderResourceView* const srvs[3] = { state.between.srv.get(), state.real.srv.get(), clean_texture.srv.get() };
      context->CSSetShaderResources(0, 3, srvs);
      ID3D11UnorderedAccessView* const uav = state.output.uav.get();
      context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
      context->CSSetShader(scene.interface_shader.get(), nullptr, 0);
      context->Dispatch((state.desc.Width + 7) / 8, (state.desc.Height + 7) / 8, 1);
      context->CSSetUnorderedAccessViews(0, 1, no_uavs, nullptr);
      return true;
   }

   // How long our work takes on the graphics card. Some frames late, without waiting
   struct TimerScope
   {
      explicit TimerScope(State& new_state) : state(new_state), timer(new_state.timers[new_state.timer++ % std::size(new_state.timers)])
      {
         if (!timer.disjoint)
         {
            const D3D11_QUERY_DESC disjoint = { D3D11_QUERY_TIMESTAMP_DISJOINT }, stamp = { D3D11_QUERY_TIMESTAMP };
            if (FAILED(state.device->CreateQuery(&disjoint, &timer.disjoint)) || FAILED(state.device->CreateQuery(&stamp, &timer.start)) || FAILED(state.device->CreateQuery(&stamp, &timer.end))) return;
         }
         else if (timer.running)
         {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data;
            UINT64 start, end;
            if (state.context->GetData(timer.disjoint.get(), &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && state.context->GetData(timer.start.get(), &start, sizeof(start), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK
               && state.context->GetData(timer.end.get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !data.Disjoint)
               cost_ms = cost_ms * 0.95f + float(double(end - start) * 1000.0 / double(data.Frequency)) * 0.05f;
         }
         timer.running = true;
         state.context->Begin(timer.disjoint.get());
         state.context->End(timer.start.get());
      }
      ~TimerScope()
      {
         if (!timer.running) return;
         state.context->End(timer.end.get());
         state.context->End(timer.disjoint.get());
      }
      State& state;
      State::Timer& timer;
   };

   // How many pictures may wait for the display. Luma asks for one, but here they come in pairs
   inline void ApplyLatency(ID3D11Device* device)
   {
      const int wanted = IsActive() ? queue_length : 1;
      if (applied_latency == wanted || (wanted == 1 && applied_latency == 0)) return;
      com_ptr<IDXGIDevice1> dxgi_device;
      if (SUCCEEDED(device->QueryInterface(&dxgi_device)) && SUCCEEDED(dxgi_device->SetMaximumFrameLatency(UINT(wanted)))) applied_latency = wanted;
   }

   // For each present while it's off: gives the display queue its normal length back
   inline void OnInactive(IDXGISwapChain* swapchain)
   {
      if (applied_latency <= 1 && Get().running_backend == Backend::None) return;
      Release();
      com_ptr<ID3D11Device> device;
      if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) ApplyLatency(device.get());
   }

   inline bool CreateTextures(State& state, ID3D11Texture2D* back_buffer, const D3D11_TEXTURE2D_DESC& desc)
   {
      if (state.real.texture && desc.Width == state.desc.Width && desc.Height == state.desc.Height && desc.Format == state.desc.Format && (mode != Mode::On || state.between.texture)) return true;
      Release();
      back_buffer->GetDevice(&state.device);
      state.device->GetImmediateContext(&state.context);
      com_ptr<IDXGIDevice> dxgi_dev;
      if (SUCCEEDED(state.device->QueryInterface(&dxgi_dev))) dxgi_dev->GetAdapter(&state.adapter);
      state.desc = desc;
      ID3D11Device* const device = state.device.get();
      Texture clean;
      bool success = CreateTexture(device, desc, D3D11_BIND_SHADER_RESOURCE, state.real);
      if (mode == Mode::On)
      {
         success = success && CreateTexture(device, desc, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, state.between) && CreateTexture(device, desc, D3D11_BIND_UNORDERED_ACCESS, state.output)
            && CreateTexture(device, desc, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, state.composed) && CreateTexture(device, desc, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, clean);
      }
      if (!success)
      {
         Release();
         OnBackendError(state, active_backend.load(std::memory_order_relaxed));
         return false;
      }
      const std::lock_guard lock(state.clean_mutex);
      state.clean = std::move(clean);
      state.cleaned = 0;
      return true;
   }

   // Instead of the game's own present, below ReShade. "present" is the original function, "white" the brightest that the display shows, and "interface_white" the white of the interface, both in nits
   template <typename Present>
   HRESULT PresentPair(IDXGISwapChain* swapchain, UINT flags, float white, float interface_white, Present&& present)
   {
      State& state = Get();
      flags &= ~(DXGI_PRESENT_ALLOW_TEARING | DXGI_PRESENT_DO_NOT_WAIT);
      com_ptr<ID3D11Texture2D> back_buffer;
      if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) return present(1, flags);
      D3D11_TEXTURE2D_DESC desc;
      back_buffer->GetDesc(&desc);
      if (!CreateTextures(state, back_buffer.get(), desc)) return present(1, flags);
      ApplyLatency(state.device.get());
      frames++;
      const UINT interval = UINT(GetInterval());
      // Menus, movies and loading screens run at the full rate, like without all this. A few frames later, so that a short gap doesn't change the pace
      const int miss = mode == Mode::On && !state.has_scene.load(std::memory_order_relaxed) ? state.without_scene.load(std::memory_order_relaxed) + 1 : 0;
      state.without_scene.store(miss > 6 ? 7 : miss, std::memory_order_relaxed);
      if (miss > 6)
      {
         return present(interval, flags);
      }
      bool success = false;
      {
         const TimerScope timer(state);
         state.context->CopyResource(state.real.texture.get(), back_buffer.get());
         if (IsGenerating())
         {
            DrawStateStack<DrawStateStackType::Compute> compute_state;
            compute_state.Cache(state.context.get(), state.device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT);
            success = Generate(state, white, interface_white);
            compute_state.Restore(state.context.get());
            if (success)
            {
               generated++;
               state.context->CopyResource(back_buffer.get(), state.output.texture.get());
            }
#if DEVELOPMENT
            if (dump_step > 2) dump_step--; // Counts down first
            else if (dump_step == 2 && success)
            {
               Dump(state, state.real.texture.get(), "0_previous");
               dump_step = 1;
            }
            else if (dump_step == 1 && success)
            {
               Dump(state, state.output.texture.get(), "1_generated");
               Dump(state, state.real.texture.get(), "2_real");
               Dump(state, state.composed.texture.get(), "3_clean");
               Dump(state, state.between.texture.get(), "5_between");
               Dump(state, state.scene.motion_vectors.get(), "4_motion");
               dump_step = 0;
            }
#endif
         }
      }
      back_buffer = nullptr;
      if (!success && mode != Mode::Repeat && interval <= 2) return present(interval * 2, flags); // Stays as long as two. 4 is the most that DXGI takes
      const HRESULT result = present(interval, flags);
      if (FAILED(result) || result == DXGI_STATUS_OCCLUDED) return result;
      if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) return result;
      state.context->CopyResource(back_buffer.get(), state.real.texture.get());
      back_buffer = nullptr;
      return present(interval, flags);
   }

#if DEVELOPMENT
   // When did each picture get onto the display? Writes "present count, refresh count, time in ms" for a while into "present_times.tsv"
   inline std::atomic<bool> recording = false;
   struct Started { UINT present; int64_t time; }; // The number of the present that shows a frame, and when the game began to work on it
   inline std::vector<Started> started;
   inline std::mutex started_mutex;
   inline void OnFramePresented(IDXGISwapChain* swapchain)
   {
      static int64_t begin = 0;
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      UINT count = 0;
      if (recording && begin != 0 && SUCCEEDED(swapchain->GetLastPresentCount(&count)))
      {
         const std::lock_guard lock(started_mutex);
         started.push_back({ count, begin });
      }
      begin = now.QuadPart;
   }
   inline void RecordPresentTimes(IDXGISwapChain* swapchain, float seconds, std::filesystem::path path)
   {
      if (!swapchain || recording.exchange(true)) return;
      com_ptr<IDXGISwapChain> held = swapchain;
      std::thread([held, seconds, path = std::move(path)]
      {
         struct Entry { UINT present, refresh, sync_refresh; int64_t time; };
         std::vector<Entry> entries;
         LARGE_INTEGER frequency, start, now;
         QueryPerformanceFrequency(&frequency);
         QueryPerformanceCounter(&start);
         {
            const std::lock_guard lock(started_mutex);
            started.clear();
         }
         do
         {
            DXGI_FRAME_STATISTICS stats = {};
            if (SUCCEEDED(held->GetFrameStatistics(&stats)) && stats.SyncQPCTime.QuadPart != 0 && (entries.empty() || entries.back().present != stats.PresentCount))
               entries.push_back({ stats.PresentCount, stats.PresentRefreshCount, stats.SyncRefreshCount, stats.SyncQPCTime.QuadPart });
            Sleep(1); // Every present stays readable for a whole refresh
            QueryPerformanceCounter(&now);
         } while (double(now.QuadPart - start.QuadPart) < double(seconds) * double(frequency.QuadPart));
         if (FILE* file = _wfopen(path.c_str(), L"w"))
         {
            for (const Entry& entry : entries) std::fprintf(file, "%u\t%u\t%u\t%.4f\n", entry.present, entry.refresh, entry.sync_refresh, double(entry.time - start.QuadPart) * 1000.0 / double(frequency.QuadPart));
            std::fclose(file);
         }
         recording = false;
         const std::lock_guard lock(started_mutex);
         if (FILE* file = _wfopen(std::filesystem::path(path).replace_filename(L"frame_starts.tsv").c_str(), L"w"))
         {
            for (const Started& entry : started) std::fprintf(file, "%u\t%.4f\n", entry.present, double(entry.time - start.QuadPart) * 1000.0 / double(frequency.QuadPart));
            std::fclose(file);
         }
      }).detach();
   }
#endif
}
