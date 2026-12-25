#pragma once

#include <dxgi1_4.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "FidelityFX/host/backends/dx11/ffx_dx11.h"
#include "FidelityFX/host/ffx_frameinterpolation.h"
#include "FidelityFX/host/ffx_opticalflow.h"

// Frame generation: shows two pictures for every frame of the game, a generated one and then the real one. See "notes/PLAN-framegen.md".
//  - Timing: both are presented right after each other with vsync, so the display itself spaces them evenly. For that the game has to make at least half as many frames as the display shows,
//    and it never makes more: every frame takes two refreshes. No thread or timer of ours is involved.
//  - Picture: the interpolation of FSR 3, on D3D11, from the motion vectors and the depth that Super Resolution gets.
//  - Interface: it would be torn apart, so the interpolation works on the picture without it ("clean"). That one goes to the screen the same way as the real one: "DrawClean" for the copy of the game,
//    "OnDisplayComposed" for the pass of Luma. Where both differ is interface, and it goes back onto the generated picture, see "Luma_BR_FrameGenerationInterface.hlsl". The same goes for everything that ReShade draws.
namespace FrameGeneration
{
   enum class Mode : int
   {
      Off = 0,
      On = 1,
      Repeat = 2, // Shows every frame twice, only to test the timing
   };
   inline bool chosen = false; // The setting
   inline std::atomic<Mode> mode = Mode::Off; // For this frame, see "Update()"
   inline int queue_length = 2; // Pictures that may wait for the display

   constexpr int minimum_refresh_rate = 100; // Below, the game would run at less than 50 fps for it
   inline std::atomic<int> refresh_rate = 0; // Of the display that shows the game. 0 = not known yet
   inline std::atomic<float> late_share = 0.f; // Of the last frames: how many took longer than their two pictures. The display then shows the second one for too long
   inline std::atomic<bool> failed = false; // Until the next start
   // Refreshes for each picture. Fast displays get more than one: at 240 Hz the game would have to make 120 fps otherwise
   inline int GetInterval() { return std::clamp((refresh_rate + 5) / 120, 1, 4); }
   inline int GetNeededFps() { return int(std::lround(float(refresh_rate) / float(2 * GetInterval()))); }

   inline std::atomic<uint32_t> frames = 0, generated = 0, resets = 0, failures = 0, clean_copies = 0, whole_copies = 0; // Since the start
   inline std::atomic<int> applied_latency = 0;
   inline std::atomic<float> cost_ms = 0.f; // Of the graphics card
#if DEVELOPMENT
   inline bool repeat = false, debug_view = false, use_clean = true;
   inline std::atomic<int> dump_step = 0;
   inline std::filesystem::path dump_folder;
#endif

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
      uint32_t render_width = 0, render_height = 0;
      float jitter_x = 0.f, jitter_y = 0.f, fov = 0.f, near_plane = 0.f, far_plane = 0.f;
      uint64_t frame = 0;
      bool cut = false;
      com_ptr<ID3D11ComputeShader> interface_shader; // Null while it is still compiling
   };

   // Of the thread that presents, except for "clean"
   struct State
   {
      com_ptr<ID3D11Device> device;
      com_ptr<ID3D11DeviceContext> context;
      D3D11_TEXTURE2D_DESC desc = {}; // Of the back buffer
      Texture real, between, output, composed;
      Scene scene;
      bool has_scene = false, is_composed = false;
      uint64_t last_frame = UINT64_MAX;
      uint64_t frame_id = 0;
      std::chrono::steady_clock::time_point last_time = {};

      void* scratch = nullptr;
      FfxInterface backend = {};
      FfxFrameInterpolationContext interpolation = {};
      FfxOpticalflowContext flow = {};
      bool has_interpolation = false, has_flow = false;
      uint32_t render_width = 0, render_height = 0;
      FfxDimensions2D flow_size = {};
      com_ptr<ID3D11Texture2D> previous_depth, dilated_depth, dilated_motion, flow_vectors, flow_cuts;
      int errors = 0;
      int without_scene = 0; // Frames in a row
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

   inline bool IsActive() { return mode != Mode::Off; }
   inline bool IsGenerating() { return mode == Mode::On; }

   // Once per frame, before its present. While it can't work it has to be off: it would only hold the game at half the refresh rate
   inline void Update(HWND window, bool has_super_resolution)
   {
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
      Mode wanted = chosen && has_super_resolution && !failed && refresh_rate >= minimum_refresh_rate ? Mode::On : Mode::Off;
#if DEVELOPMENT
      if (repeat) wanted = Mode::Repeat;
#endif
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

   inline void ReleaseContexts(State& state)
   {
      if (state.has_interpolation) Call(ffxFrameInterpolationContextDestroy, &state.interpolation);
      if (state.has_flow) Call(ffxOpticalflowContextDestroy, &state.flow);
      state.has_interpolation = state.has_flow = false;
      std::free(state.scratch);
      state.scratch = nullptr;
      state.backend = {};
      state.previous_depth = state.dilated_depth = state.dilated_motion = state.flow_vectors = state.flow_cuts = nullptr;
      state.render_width = state.render_height = 0;
      state.last_frame = UINT64_MAX;
   }

   inline void Release()
   {
      State& state = Get();
      ReleaseContexts(state);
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

   inline bool CreateContexts(State& state, uint32_t render_width, uint32_t render_height)
   {
      if (state.has_interpolation && state.has_flow && state.render_width == render_width && state.render_height == render_height) return true;
      ReleaseContexts(state);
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

   inline void OnError(State& state)
   {
      failures++;
      if (++state.errors < 5) return;
      failed = true;
      reshade::log::message(reshade::log::level::warning, "Blue Reflection: frame generation doesn't work here, it stays off until the next start of the game");
   }

   // Makes the picture between the last frame and this one, into "output". False if there is none: no scene, a cut, or the first one. Changes the compute state
   inline bool Generate(State& state, float white, float interface_white)
   {
      const bool has_scene = std::exchange(state.has_scene, false), is_composed = std::exchange(state.is_composed, false);
      if (!has_scene || state.cleaned < 3 || !state.scene.motion_vectors || !state.scene.depth || !state.scene.interface_shader) return false;
      const Scene& scene = state.scene;
      if (!CreateContexts(state, scene.render_width, scene.render_height))
      {
         ReleaseContexts(state);
         OnError(state);
         return false;
      }
      const auto now = std::chrono::steady_clock::now();
      const float milliseconds = std::clamp(std::chrono::duration<float, std::milli>(now - state.last_time).count(), 1.f, 100.f);
      state.last_time = now;
      const bool reset = scene.cut || state.last_frame + 1 != scene.frame;
      state.last_frame = scene.frame;
      if (reset) state.frame_id += 2; // The library also starts again after a gap
      else
      {
         state.frame_id++;
         late_share = late_share * 0.98f + (milliseconds * float(refresh_rate) > 2500.f * float(GetInterval()) ? 0.02f : 0.f);
      }

      const Texture& clean_texture = is_composed ? state.composed : state.clean;
      ID3D11Resource* const clean = clean_texture.texture.get();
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
      dispatch.currentBackBuffer = GetResource(clean); // It could take the picture with the interface too, but it only decides pixel by pixel whether to show it. That leaves holes in letters, and see-through panels stand still
#if DEVELOPMENT
      if (debug_view) dispatch.flags |= FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW;
      if (!use_clean) flow.color = dispatch.currentBackBuffer = GetResource(state.real.texture.get());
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

      const bool success = Call(ffxFrameInterpolationPrepare, &state.interpolation, static_cast<const FfxFrameInterpolationPrepareDescription*>(&prepare)) && Call(ffxOpticalflowContextDispatch, &state.flow, static_cast<const FfxOpticalflowDispatchDescription*>(&flow))
         && Call(ffxFrameInterpolationDispatch, &state.interpolation, static_cast<const FfxFrameInterpolationDispatchDescription*>(&dispatch));
      if (!success)
      {
         OnError(state);
         state.last_frame = UINT64_MAX;
         return false;
      }
      state.errors = 0;
      if (reset)
      {
         resets++;
         return false;
      }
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
      ID3D11UnorderedAccessView* const no_uavs[8] = {}; // The library leaves its own bound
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
      if (applied_latency <= 1) return;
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
         OnError(state);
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
      state.without_scene = mode == Mode::On && !state.has_scene ? state.without_scene + 1 : 0;
      if (state.without_scene > 6)
      {
         state.without_scene = 7;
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
