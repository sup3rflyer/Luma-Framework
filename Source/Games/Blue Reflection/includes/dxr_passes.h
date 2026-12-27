#pragma once

#include "dxr_scene.h"
#include "dlaa.h"
#include "shadows.h"
#include "ambient_occlusion.h"
#include "character_shading.h"
#include "depth_of_field.h"
#include "post_upgrades.h"

#include <array>
#include <chrono>
#include <iterator>
#include <thread>

// Live DXR 1.1 Raytracing Orchestrator for Blue Reflection:
//  - Passively captures static VB/IB bytes (at creation AND via 1-time GPU staging fallback for dynamic/UpdateSubresource buffers)
//  - Handles typeless GBuffer formats (R16G16B16A16_TYPELESS normals, B8G8R8A8_TYPELESS gbuf1) via format-family compatibility
//  - Splits deferred command lists cleanly at ds-cll (PreLight: BLAS/TLAS + RT Shadows + RTGI/RTAO) and rlr (RT Reflections)
//  - Thread-safe immutable SharedTextureSet (shared_ptr held by in-flight jobs) + device execution mutex + neutral fallbacks
namespace DXRPasses
{
   inline bool rt_reflections = true;
   inline bool rt_shadows = false;
   inline bool rt_gi = true;
   inline bool chara_env_blend = true; // Character-environment RTGI blending (skin/cloth split, bounce-rim, forward blouse/hair GI)
   inline bool split_screen_ab = false; // Left half = vanilla raster, Right half = DXR (toggle with F8 in development builds)
   inline float sun_softness = 1.f;
   inline float gi_strength = 1.f;
   inline float refl_strength = 1.f;

   inline bool AnyEnabled() { return rt_reflections || rt_shadows || rt_gi; }

   // DXR can't run on this device, and won't be tried again: no DXR 1.1, missing shaders, out of memory or a lost device. "Device::GetStatus()" says why
   inline std::atomic<bool> init_failed = false;

   // Whether copies of the game's geometry and textures are of any use (up to 512 + 384 MB)
   inline bool WantsCaptures() { return AnyEnabled() && !init_failed.load(std::memory_order_acquire); }

   inline DXR::Scene& GlobalScene()
   {
      static DXR::Scene* instance = new DXR::Scene();
      return *instance;
   }

   inline std::filesystem::path dxr_shader_dir;

   inline void InitShaderDir(const std::filesystem::path& addon_dir)
   {
      dxr_shader_dir = addon_dir / "DXR";
#if DEVELOPMENT
      const std::filesystem::path repo_dir = L"H:\\Projects\\BlueReflection-Luma\\Luma-Framework\\Shaders\\Blue Reflection\\DXR";
      std::error_code ec;
      if (std::filesystem::is_directory(repo_dir, ec)) dxr_shader_dir = repo_dir;
#endif
   }

   inline void RegisterShaders()
   {
      constexpr auto cs = reshade::api::pipeline_subobject_type::compute_shader;
      constexpr auto ps = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DXR Pack DepthStencil"), ShaderDefinition{ "Luma_BR_DXR_PackInputs", cs, nullptr, "main", { { "PACK_SKIN", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DXR Pack Skin"), ShaderDefinition{ "Luma_BR_DXR_PackInputs", cs, nullptr, "main", { { "PACK_SKIN", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DXR Downsample Scene"), ShaderDefinition{ "Luma_BR_DXR_PackInputs", cs, nullptr, "main", { { "PACK_SKIN", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DXR Room Key"), ShaderDefinition{ "Luma_BR_DXR_PackInputs", cs, nullptr, "main", { { "PACK_SKIN", "3" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DXR Apply PreLight"), ShaderDefinition{ "Luma_BR_DXR_Apply", ps, nullptr, "main", { { "APPLY_REFL", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DXR Apply Refl"), ShaderDefinition{ "Luma_BR_DXR_Apply", ps, nullptr, "main", { { "APPLY_REFL", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR CharaGI Seed"), ShaderDefinition{ "Luma_BR_CharaGI", ps, nullptr, "main", { { "CHARA_GI_PASS", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR CharaGI Dilate"), ShaderDefinition{ "Luma_BR_CharaGI", ps, nullptr, "main", { { "CHARA_GI_PASS", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR CharaGI Smooth"), ShaderDefinition{ "Luma_BR_CharaGI", ps, nullptr, "main", { { "CHARA_GI_PASS", "2" } } });
   }

   // ReShade resource/pipeline capture hooks (early-out when DXR is off so 512 MB RAM & destroyed queues stay zero-cost!)
   // ReShade also reports the objects of other devices: our own D3D12 one, and D3D9 for videos
   inline bool IsD3D11(reshade::api::device* device) { return device && device->get_api() == reshade::api::device_api::d3d11; }

   inline void OnInitResource(reshade::api::device* device, const reshade::api::resource_desc& desc, const reshade::api::subresource_data* initial_data, reshade::api::resource_usage, reshade::api::resource resource)
   {
      if (!WantsCaptures() || !IsD3D11(device)) return;
      if (desc.type == reshade::api::resource_type::buffer)
      {
         const bool is_vb = (desc.usage & reshade::api::resource_usage::vertex_buffer) != reshade::api::resource_usage::undefined;
         const bool is_ib = (desc.usage & reshade::api::resource_usage::index_buffer) != reshade::api::resource_usage::undefined;
         if (!is_vb && !is_ib) return;
         GlobalScene().OnBufferCreated(resource.handle, initial_data ? initial_data->data : nullptr, size_t(desc.buffer.size), is_vb, is_ib);
         return;
      }
      if (desc.type == reshade::api::resource_type::texture_2d && initial_data &&
          desc.texture.depth_or_layers == 1 && desc.texture.width >= 4 && desc.texture.height >= 4)
      {
         const uint32_t levels = (std::min)(uint32_t(desc.texture.levels > 0 ? desc.texture.levels : 1u), 16u);
         DXR::MipInitView views[16] = {};
         for (uint32_t m = 0; m < levels; m++)
         {
            views[m].data = initial_data[m].data;
            views[m].row_pitch = initial_data[m].row_pitch;
         }
         GlobalScene().OnTextureCreated(resource.handle, DXGI_FORMAT(desc.texture.format), desc.texture.width, desc.texture.height, levels, views);
      }
   }

   inline void OnDestroyResource(reshade::api::device* device, reshade::api::resource resource)
   {
      if (!IsD3D11(device)) return;
      GlobalScene().OnBufferDestroyed(resource.handle, WantsCaptures());
   }

   inline void OnInitPipeline(reshade::api::device* device, reshade::api::pipeline_layout, uint32_t subobject_count, const reshade::api::pipeline_subobject* subobjects, reshade::api::pipeline pipeline)
   {
      if (!IsD3D11(device)) return;
      for (uint32_t i = 0; i < subobject_count; i++)
      {
         if (subobjects[i].type != reshade::api::pipeline_subobject_type::input_layout || !subobjects[i].data || subobjects[i].count == 0) continue;
         std::vector<D3D11_INPUT_ELEMENT_DESC> elems;
         elems.reserve(subobjects[i].count);
         const auto* src = reinterpret_cast<const reshade::api::input_element*>(subobjects[i].data);
         for (uint32_t j = 0; j < subobjects[i].count; j++)
         {
            D3D11_INPUT_ELEMENT_DESC d = {};
            d.SemanticName = src[j].semantic ? src[j].semantic : "TEXCOORD";
            d.SemanticIndex = src[j].semantic ? src[j].semantic_index : src[j].location;
            d.Format = DXGI_FORMAT(src[j].format);
            d.InputSlot = src[j].buffer_binding;
            d.AlignedByteOffset = src[j].offset;
            d.InputSlotClass = src[j].instance_step_rate > 0 ? D3D11_INPUT_PER_INSTANCE_DATA : D3D11_INPUT_PER_VERTEX_DATA;
            d.InstanceDataStepRate = src[j].instance_step_rate;
            elems.push_back(d);
         }
         GlobalScene().OnInputLayoutCreated(pipeline.handle, elems.data(), UINT(elems.size()));
         return;
      }
   }

   inline void OnDestroyPipeline(reshade::api::device* device, reshade::api::pipeline pipeline)
   {
      if (!IsD3D11(device)) return;
      GlobalScene().OnInputLayoutDestroyed(pipeline.handle);
   }

   inline void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::init_resource>(OnInitResource);
      reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::register_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
      reshade::register_event<reshade::addon_event::destroy_pipeline>(OnDestroyPipeline);
   }

   inline void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::init_resource>(OnInitResource);
      reshade::unregister_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::unregister_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
      reshade::unregister_event<reshade::addon_event::destroy_pipeline>(OnDestroyPipeline);
   }

   // DXGI typeless family matching: D3D11 CopyResource is legal between typeless and typed formats in the same family
   inline DXGI_FORMAT FormatFamily(DXGI_FORMAT fmt)
   {
      switch (fmt)
      {
      case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      case DXGI_FORMAT_R16G16B16A16_FLOAT:
      case DXGI_FORMAT_R16G16B16A16_UNORM:
      case DXGI_FORMAT_R16G16B16A16_UINT:
      case DXGI_FORMAT_R16G16B16A16_SNORM:
      case DXGI_FORMAT_R16G16B16A16_SINT:
         return DXGI_FORMAT_R16G16B16A16_TYPELESS;
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
         return DXGI_FORMAT_B8G8R8A8_TYPELESS;
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_UINT:
      case DXGI_FORMAT_R8G8B8A8_SNORM:
      case DXGI_FORMAT_R8G8B8A8_SINT:
         return DXGI_FORMAT_R8G8B8A8_TYPELESS;
      case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_R32_FLOAT:
      case DXGI_FORMAT_D32_FLOAT:
      case DXGI_FORMAT_R32_UINT:
      case DXGI_FORMAT_R32_SINT:
         return DXGI_FORMAT_R32_TYPELESS;
      default:
         return fmt;
      }
   }

   inline bool SafeCopyTexture(ID3D11DeviceContext* ctx, const DXR::SharedTexture& dst, ID3D11Resource* src)
   {
      if (!ctx || !dst.tex11 || !src) return false;
      com_ptr<ID3D11Texture2D> src_tex;
      if (FAILED(src->QueryInterface(&src_tex))) return false;
      D3D11_TEXTURE2D_DESC sd = {};
      src_tex->GetDesc(&sd);
      if (sd.Width != dst.width || sd.Height != dst.height || FormatFamily(sd.Format) != FormatFamily(dst.format) ||
          sd.SampleDesc.Count != 1 || sd.MipLevels != 1 || sd.ArraySize != 1)
         return false;
      ctx->CopyResource(dst.tex11.Get(), src);
      return true;
   }

   // Optional shared Stream-Output slice handed off from DLAA (avoids duplicate skinned VS+SO redraw!)
   struct SharedSO
   {
      ID3D11Buffer* buffer = nullptr;
      uint32_t first = 0;
      uint32_t count = 0;
      uint32_t vs_hash = 0;
   };

   struct SharedSOCopySlice
   {
      com_ptr<ID3D11Buffer> src;
      uint32_t src_first = 0;
      uint32_t dst_first = 0;
      uint32_t count = 0;
   };

   // Immutable shared-texture bundle held via shared_ptr by DeviceState, in-flight jobs, and tex_keepalive[kFramesInFlight]
   struct SharedTextureSet
   {
      UINT full_w = 0, full_h = 0, half_w = 0, half_h = 0;
      DXR::SharedTexture sh_half_depth, sh_half_normal, sh_scene, sh_prev_scene, sh_skin_clip, sh_hair_clip;
#if DEVELOPMENT
      DXR::SharedTexture sh_depth; // Full-res depth. Only a frame snapshot saves it, so it is made by the first one, see EnsureSnapshotDepth()
#endif
      DXR::SharedTexture sh_prev_gi_depth, sh_prev_gi_normal;     // Half-res previous-frame GI/Shadow guides (copied post-PreLight)
      DXR::SharedTexture sh_prev_refl_depth, sh_prev_refl_normal; // Half-res previous-frame Reflection guides (copied post-Refl, post-WaterGBuffer)
      DXR::SharedTexture& sh_normal = sh_half_normal; // Backwards-compatible alias for DevIPC grab_aov("normal") (zero extra VRAM!)
      DXR::SharedTexture sh_shadow_raw, sh_shadow_tmp, sh_shadow_hist[2]; // Null until RT Shadows are first enabled, see EnsureShadowTextures(). Changed with exec_mutex held
      bool shadow_textures_failed = false; // Out of memory: not tried again for this set
      DXR::SharedTexture sh_gi_raw, sh_gi_tmp, sh_gi_hist[2];
      DXR::SharedTexture sh_gi_dir_raw, sh_gi_dir_tmp, sh_gi_dir_hist[2];
      DXR::SharedTexture sh_gi_meta[2]; // Dual fast/slow GI+RTAO temporal metadata (aoFast, sunAoFast, giLumFast, histLen)
      DXR::SharedTexture sh_gi_dyn_raw, sh_gi_dyn[2]; // Half-res R8G8_UNORM dynamic-influence mask (r=charInfl, g=whiteCharShare)
      DXR::SharedTexture sh_refl_raw, sh_refl_tmp, sh_refl_hist[2], sh_refl_meta_raw, sh_refl_hitt[2];
   };

   struct PendingGpuBuffer
   {
      uintptr_t handle = 0;
      com_ptr<ID3D11Buffer> staging;
      size_t size = 0;
      bool is_vb = false;
      bool is_ib = false;
      uint32_t queued_at = 0;
   };

   struct PendingGpuTexture
   {
      uintptr_t handle = 0;
      com_ptr<ID3D11Texture2D> staging;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      UINT width = 0;
      UINT height = 0;
      size_t size = 0;
      uint32_t queued_at = 0;
   };

   struct PreLightJob
   {
      std::shared_ptr<SharedTextureSet> tex;
      DXR::ConstantsCPU constants = {};
      std::vector<DXR::RecordedInstance> instances;
      std::vector<DXR::RecordedDynamicSubmesh> skin_submeshes;
      uint32_t skin_verts = 0;
      uint64_t skin_topo_hash = 0;
      uint64_t frame_index = 0;
      bool do_shadows = false;
      bool do_gi = false;
      bool wait_immediately = false;
      bool scene_changed = false;
   };

   struct ReflJob
   {
      std::shared_ptr<SharedTextureSet> tex;
      DXR::ConstantsCPU constants = {};
      std::vector<DXR::RecordedDynamicSubmesh> skin_submeshes;
      std::vector<DXR::RecordedDynamicSubmesh> hair_submeshes;
      uint32_t hair_verts = 0;
      uint64_t hair_topo_hash = 0;
      uint64_t frame_index = 0;
      float water_fog_ext_rate = 0.f;
   };

   enum class DeferredJobKind : uint8_t
   {
      PreLightKick = 0,
      PreLightWait = 1,
      Refl = 2
   };

   struct DeferredJob
   {
      DeferredJobKind kind = DeferredJobKind::PreLightKick;
      com_ptr<ID3D11CommandList> partial;
      com_ptr<ID3D11CommandList> remainder;
      ID3D11DeviceContext* context = nullptr;
      uint32_t queued_at = 0;
      PreLightJob pre;
      ReflJob refl;
   };

   struct PendingPreLightApply
   {
      bool active = false;
      bool split_for_overlap = false;
      bool want_shadows = false;
      bool want_gi = false;
      bool full_depth_written = false; // sh_depth has the depth of this frame
      UINT width = 0, height = 0;
      std::shared_ptr<SharedTextureSet> tex;
      DXR::ConstantsCPU constants = {};
      com_ptr<ID3D11ShaderResourceView> depth_srv, normal_srv;
      com_ptr<ID3D11Texture2D> normal_tex, gbuf1_tex;
      com_ptr<ID3D11PixelShader> ps_apply;
      com_ptr<ID3D11VertexShader> vs_copy;

      void Reset()
      {
         active = split_for_overlap = want_shadows = want_gi = full_depth_written = false;
         width = height = 0;
         tex.reset();
         depth_srv.reset();
         normal_srv.reset();
         normal_tex.reset();
         gbuf1_tex.reset();
         ps_apply.reset();
         vs_copy.reset();
      }
   };

   // Stands in for the game's D3D11 device in DXR::Device::Init() on the background thread, which must never wait for the D3D11 lock: ReShade holds that for all of its present.
   // Init() only asks the device for its adapter, and to open the shared fence. The adapter was taken on the game's thread, and FinishAsyncInit() opens the fence there
   struct AdapterOnlyDevice
   {
      const void* const* vtable = Table();
      IDXGIAdapter* adapter = nullptr;

      static HRESULT STDMETHODCALLTYPE QueryInterface(AdapterOnlyDevice* self, REFIID riid, void** out)
      {
         if (!out) return E_POINTER;
         *out = riid == __uuidof(IDXGIDevice) || riid == __uuidof(ID3D11Device5) ? self : nullptr;
         return *out ? S_OK : E_NOINTERFACE;
      }
      static ULONG STDMETHODCALLTYPE Reference(AdapterOnlyDevice*) { return 1; } // Lives as long as the thread
      static HRESULT STDMETHODCALLTYPE GetAdapter(AdapterOnlyDevice* self, IDXGIAdapter** out)
      {
         if (!self->adapter) return E_FAIL;
         self->adapter->AddRef();
         *out = self->adapter;
         return S_OK;
      }
      // Init() only checks that it got something, and the thread drops it right after
      static HRESULT STDMETHODCALLTYPE OpenSharedFence(AdapterOnlyDevice* self, HANDLE, REFIID, void** out) { *out = self; return S_OK; }
      static HRESULT STDMETHODCALLTYPE Unused(AdapterOnlyDevice*) { return E_NOTIMPL; }

      // One table for both interfaces: IDXGIDevice::GetAdapter is number 7, ID3D11Device5::OpenSharedFence number 67. If Init() ever needs another one, it fails, and DXR stays off
      static const void* const* Table()
      {
         static const auto table = []
         {
            std::array<const void*, 69> t;
            t.fill(reinterpret_cast<const void*>(&Unused));
            t[0] = reinterpret_cast<const void*>(&QueryInterface);
            t[1] = t[2] = reinterpret_cast<const void*>(&Reference);
            t[7] = reinterpret_cast<const void*>(&GetAdapter);
            t[67] = reinterpret_cast<const void*>(&OpenSharedFence);
            return t;
         }();
         return table.data();
      }
   };

   // Creating the D3D12 device and its pipelines takes about 200 ms. A thread does that, while the game goes on without ray tracing.
   // StartAsyncInit() and FinishAsyncInit() run on the thread that presents. The thread between them makes no D3D11 calls, and takes no locks of ours but that of the status text
   struct AsyncInit
   {
      enum class Stage : uint32_t { Idle, Running, Loaded, Failed, Finished };
      std::atomic<Stage> stage = Stage::Idle; // The thread's last write. Until then all D3D12 objects belong to it
      std::atomic<bool> cancel = false;
      std::thread thread;
      DXR::ComPtr<IDXGIAdapter> adapter;
      HANDLE fence_handle = nullptr; // To open the D3D12 fence in D3D11
      uint32_t next_step = 0;        // Of CreateDevice11Objects()
      std::string ready_status;
      std::chrono::steady_clock::time_point started;
   };

   struct DeviceState
   {
      DXR::Device dev;
      DXR::ComPtr<ID3D12PipelineState> pso_unpack, pso_shadows, pso_refl, pso_gi, pso_denoise, pso_denoise_dual, pso_cam_collide;
      std::atomic<bool> pipelines_loaded = false; // Stored last. Nothing may use "dev", the pipelines or the D3D11 helpers below before, see IsReady()
      std::atomic<bool> init_attempted = false;
      AsyncInit init;

      // Protects D3D12 execution, shared texture reallocation, and FlushGPU across record & immediate threads
      std::mutex exec_mutex;
      // active_tex has its own mutex so the record thread never waits for a D3D12 build/submit just to copy the pointer.
      // Writers hold exec_mutex AND active_tex_mutex (in that order), so a reader may hold either one.
      std::mutex active_tex_mutex;
      std::shared_ptr<SharedTextureSet> active_tex;
      // Keeps shared textures alive across all kFramesInFlight GPU command allocators (safe across resizes!)
      std::vector<std::shared_ptr<SharedTextureSet>> tex_keepalive[DXR::kFramesInFlight];
      const SharedTextureSet* last_exec_tex = nullptr;

      // Pending async PreLight fence handoff between BeginPreLighting (kick) and EndPreLighting (wait)
      uint64_t pending_prelight_fence = 0;
      std::shared_ptr<SharedTextureSet> pending_prelight_tex;
      bool pending_prelight_submitted = false;
      bool pending_prelight_shadows_ok = false;
      bool pending_prelight_gi_ok = false;

      // Recorder-thread previous projection & view-to-world matrices
      bool has_prev_w2p = false;
      float prev_w2p[16] = {};
      float prev_p2w[16] = {};
      float prev_v2w[16] = {};

      // Execution-thread-owned temporal history state (protected by exec_mutex)
      uint64_t exec_frame_index = 0;
      uint64_t last_refl_exec_frame = 0;
      uint32_t exec_hist_idx = 0;
      uint32_t last_meta_slot = 0;
      bool exec_shadow_hist_valid = false;
      bool exec_gi_hist_valid = false;
      bool exec_refl_hist_valid = false;
      bool exec_prev_gi_guides_valid = false;
      bool exec_prev_refl_guides_valid = false;
      float exec_prev_jx = 0.f, exec_prev_jy = 0.f;
      float exec_cur_jx = 0.f, exec_cur_jy = 0.f;
      float exec_prev_eye[3] = {};
      float exec_prev_fwd[3] = {};
      bool has_exec_prev_cam = false;
      bool exec_was_tlas_streaming = false;
      uint32_t exec_frames_since_gi_reset = 0;
      uint32_t prelight_miss_streak = 0;
      uint32_t refl_miss_streak = 0;

      // D3D12 constant upload ring (14 CB slots per batch: 0=unpack, 1=shadows, 2=gi, 3..5=shadow denoise, 6..9=gi denoise 4-pass, 10..12=gi_dir fallback, 13=cam_collide)
      DXR::Buffer12 cb_ring[DXR::kFramesInFlight][14];
      // 4-ray 3D camera collision GPU output + zero-stall ring-buffered readback
      DXR::Buffer12 cam_collide_uav;
      D3D12_RESOURCE_STATES cam_collide_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      DXR::Buffer12 cam_collide_rb[DXR::kFramesInFlight];
      uint64_t cam_collide_fence[DXR::kFramesInFlight] = {};
      float cam_collide_desired[DXR::kFramesInFlight][3] = {};
      uint64_t cam_collide_last_read = 0;

      // D3D11 helper buffers & states
      com_ptr<ID3D11Buffer> skin_so_buf, hair_so_buf, pack_cb, apply_cb, chara_gi_cb;
      com_ptr<ID3D11ShaderResourceView> skin_so_srv, hair_so_srv;
      com_ptr<ID3D11Texture2D> room_key_tex;
      com_ptr<ID3D11ShaderResourceView> room_key_srv;
      com_ptr<ID3D11UnorderedAccessView> room_key_uav;
      struct CharaGITarget
      {
         com_ptr<ID3D11Texture2D> tex;
         com_ptr<ID3D11RenderTargetView> rtv;
         com_ptr<ID3D11ShaderResourceView> srv;
      };
      static constexpr UINT kCharaGIW = 480u, kCharaGIH = 270u;
      CharaGITarget chara_gi[2], chara_dir[2];
      bool chara_gi_valid = false;
      int chara_gi_slot = 0;
      com_ptr<ID3D11ShaderResourceView> last_gi_dyn_srv; // Record-thread handle to current frame's accumulated sh_gi_dyn_raw
      bool room_key_reset = true;
      com_ptr<ID3D11ComputeShader> cs_downsample_scene, cs_room_key;
      com_ptr<ID3D11SamplerState> smp_linear, smp_point;
      com_ptr<ID3D11BlendState> blend_shadows_only, blend_gi_only, blend_both;
      com_ptr<ID3D11DepthStencilState> no_depth;
      com_ptr<ID3D11RasterizerState> no_cull;
      DLAA::CaptureShaders own_captures; // Only if OnGeometryDraw() isn't given those of DLAA

      // Per-frame recording state (recorder thread)
      std::vector<DXR::RecordedInstance> recorded_instances;
      std::vector<DXR::RecordedDynamicSubmesh> recorded_skin_submeshes;
      std::vector<DXR::RecordedDynamicSubmesh> recorded_hair_submeshes;
      std::unordered_map<uint64_t, size_t> recorded_dedup;
      std::vector<SharedSOCopySlice> shared_so_slices;      // DLAA -> skin_so_buf, copied right before the skin pack
      std::vector<SharedSOCopySlice> shared_hair_so_slices; // DLAA -> hair_so_buf, copied right before the hair pack
      std::unordered_set<uint64_t> oversized_so_logged;     // Vertex shader hash, bit 32: hair
      std::unordered_set<uint64_t> prev_scene_keys;         // Previous frame's static room instance keys (detects floor/map switches even <2.5m apart!)
      bool has_rec_prev_cam = false;
      float rec_prev_eye[3] = {};
      float rec_prev_fwd[3] = {};
      DXR::CrowdBudget crowd;
      uint32_t skin_so_verts = 0;
      uint32_t hair_so_verts = 0;
      uint64_t skin_topo_hash = 14695981039346656037ull;
      uint64_t hair_topo_hash = 14695981039346656037ull;
      PendingPreLightApply pending_apply;
      bool prelight_done_this_frame = false;
      bool prelight_scheduled = false;
      bool seen_water_gb_this_frame = false;
      bool water_gbuf_copied_this_frame = false;
      float water_fog_ext_rate = 0.f;
      bool refl_done_this_frame = false;
      bool post_vfx_copied_this_frame = false;
      bool post_vfx_copied_prev_frame = false;
      uint64_t last_refl_record_frame = 0;
      bool frame_want_shadows = false;
      bool frame_want_gi = false;
      bool frame_want_refl = false;
      DXR::ConstantsCPU frame_constants = {};
      uint64_t frame_index = 1;
      std::atomic<uint32_t> presents = 0;
      std::atomic<uint32_t> last_prelight_present = 0;

      // Fallback GPU readback queues for VB/IBs & mid-scene t0 textures (all protected by gpu_cap_mutex)
      std::mutex gpu_cap_mutex;
      std::unordered_set<uintptr_t> queued_gpu_captures;
      std::vector<PendingGpuBuffer> pending_gpu_buffers;
      std::unordered_set<uintptr_t> queued_tex_captures;
      std::vector<PendingGpuTexture> pending_gpu_textures;
      std::atomic<uint32_t> pending_gpu_captures = 0; // Size of both queues, to skip the lock while they are empty
      std::atomic<bool> dxr_was_enabled = false;

      // Deferred-context FIFO job queue (PreLightKick -> PreLightWait -> Refl)
      std::mutex jobs_mutex;
      std::vector<DeferredJob> deferred_jobs;
      std::atomic<uint32_t> pending_jobs = 0;

      // Published by immediate thread ONLY when DXR actually produced valid outputs (gates composite & AO/SSR fallback)
      std::atomic<bool> valid_shadows = false;
      std::atomic<bool> valid_gi = false;
      std::atomic<bool> valid_refl = false;

      // Live stats
      std::atomic<uint32_t> stat_prelight_runs = 0;
      std::atomic<uint32_t> stat_refl_runs = 0;
      std::atomic<uint32_t> stat_recorded_draws = 0;
      std::atomic<uint32_t> stat_so_overflows = 0;  // Draws that really didn't fit. Only until the budget below knows about a new crowd
      std::atomic<uint32_t> stat_so_budgeted = 0;   // Draws of the characters that the budget left out
      std::atomic<uint32_t> stat_so_left_out = 0;   // How many characters that were in the last frame
      std::atomic<uint32_t> stat_so_oversized = 0;  // Draws with more vertices than kMaxSkinDrawVertices / kMaxHairDrawVertices. They cast no shadows and have no reflection
      std::atomic<uint32_t> stat_hair_so_shared = 0; // Hair draws with their vertices in the buffer of DLAA, captured once for both
      std::atomic<uint32_t> stat_tex_rejects = 0;   // Draws with a t0 texture that can't be captured
      std::atomic<uint32_t> stat_tex_reject_reason = 0; // Of the last one, see QueueGpuTextureCaptureIfMissing()
      std::atomic<uint32_t> stat_refl_cpu_us = 0;   // CPU time to record and submit the reflections batch (moving average)
      // Where the CPU time of the PreLight batch goes, in microseconds
      struct CpuTimer
      {
         std::atomic<uint32_t> average_x16 = 0, max = 0; // Moving average over about 16 batches. The maximum is that since the last snapshot
         void Add(std::chrono::steady_clock::duration time)
         {
            const uint32_t us = uint32_t(std::clamp<long long>(std::chrono::duration_cast<std::chrono::microseconds>(time).count(), 0, 10000000));
            const uint32_t average = average_x16.load(std::memory_order_relaxed);
            average_x16.store(average - average / 16 + us, std::memory_order_relaxed);
            if (us > max.load(std::memory_order_relaxed)) max.store(us, std::memory_order_relaxed);
         }
         uint32_t Average() const { return average_x16.load(std::memory_order_relaxed) / 16; }
      };
      struct PreLightTimers
      {
         CpuTimer flush;      // D3D11 flush and signal, before D3D12 may start
         CpuTimer alloc_wait; // Until the command allocator of this slot is free: the GPU is behind
         CpuTimer blas;       // Characters, and the queue of static geometry
         CpuTimer tlas;
         CpuTimer record;     // Rays, denoisers, copies and barriers
         CpuTimer exec;       // Close, submit and signal
         CpuTimer total;
      } prelight_timers;
      bool prev_f8 = false;
#if DEVELOPMENT
      DXR::ConstantsCPU snap_constants = {};
      uint32_t snap_skin_verts = 0;
      uint32_t snap_hair_verts = 0;
#endif

      // Waits for the background thread: at most for the D3D12 call that it is in. Not from a present, and never with "exec_mutex" held. Harmless if there is no thread
      void StopAsyncInit()
      {
         init.cancel.store(true, std::memory_order_release);
         if (init.thread.joinable()) init.thread.join();
         if (init.fence_handle) CloseHandle(init.fence_handle);
         init.fence_handle = nullptr;
         init.adapter.Reset();
      }

      ~DeviceState()
      {
         StopAsyncInit(); // Before anything else, it writes to "dev" and the pipelines
         const std::lock_guard lock(exec_mutex);
         dev.FlushGPU();
         if (dev.dev12) GlobalScene().Reset(&dev);
         for (auto& v : tex_keepalive) v.clear();
         pending_prelight_tex.reset();
         pending_apply.Reset();
         shared_so_slices.clear();
         shared_hair_so_slices.clear();
         const std::lock_guard tex_lock(active_tex_mutex);
         active_tex.reset();
         if (init_attempted) init_failed = false; // Another device can try again
      }
   };

   // Whether the D3D12 device, all pipelines and the D3D11 helpers are there. False while they load in the background, after a failure, and once the device is lost
   inline bool IsReady(const DeviceState& state) { return state.pipelines_loaded.load(std::memory_order_acquire) && state.dev.ready; }

   inline std::unique_lock<std::mutex> LockExec(DeviceState& state)
   {
      return DXR::Scene::LockTimed<std::unique_lock<std::mutex>>(state.exec_mutex, GlobalScene().hitch_exec_wait_us);
   }

   inline std::shared_ptr<SharedTextureSet> GetActiveTextures(DeviceState& state)
   {
      const std::lock_guard lock(state.active_tex_mutex);
      return state.active_tex;
   }

   // The most vertices that a single draw can add to the captures
   static constexpr uint32_t kMaxSkinDrawVertices = 240000;
   static constexpr uint32_t kMaxHairDrawVertices = 180000;

   // Queues the copy of the vertices that DLAA captured for this very draw. Neighbours become one copy. False if DLAA has none that match: the caller has to capture them itself
   inline bool QueueSharedSO(std::vector<SharedSOCopySlice>& slices, const SharedSO* shared_so, uint32_t vs_hash, uint32_t dst_first, uint32_t count)
   {
      if (!shared_so || !shared_so->buffer || shared_so->vs_hash != vs_hash || shared_so->count != count) return false;
      if (!slices.empty())
      {
         auto& back = slices.back();
         if (back.src.get() == shared_so->buffer && back.src_first + back.count == shared_so->first && back.dst_first + back.count == dst_first)
         {
            back.count += count;
            return true;
         }
      }
      slices.push_back({ shared_so->buffer, shared_so->first, dst_first, count });
      return true;
   }

   // Copies the queued slices into "target", and releases the buffers of DLAA
   inline void FlushSharedSO(ID3D11DeviceContext* ctx, std::vector<SharedSOCopySlice>& slices, ID3D11Buffer* target)
   {
      for (const auto& sl : slices)
      {
         if (!target || !sl.src || sl.count == 0) continue;
         const D3D11_BOX box = { sl.src_first * 16u, 0u, 0u, (sl.src_first + sl.count) * 16u, 1u, 1u };
         ctx->CopySubresourceRegion(target, 0, sl.dst_first * 16u, 0, 0, sl.src.get(), 0, &box);
      }
      slices.clear();
   }

   // For a draw that is too large to capture. Logs each shader once
   inline void OnOversizedSO(DeviceState& state, uint32_t vs_hash, uint32_t ps_hash, uint64_t vertices, bool hair)
   {
      state.stat_so_oversized++;
      if (!state.oversized_so_logged.insert(uint64_t(vs_hash) | (hair ? 1ull << 32 : 0ull)).second) return;
      reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: a {} draw with vertex shader 0x{:08X} and pixel shader 0x{:08X} has {} vertices, more than the {} that ray tracing can capture. It is missing there",
         hair ? "hair" : "character", vs_hash, ps_hash, vertices, hair ? kMaxHairDrawVertices : kMaxSkinDrawVertices).c_str());
   }

   // Returns and zeroes the DXR hitch counters. Call once per Present (any thread, lock-free).
   inline DXR::HitchStats TakeHitchStats() { return GlobalScene().TakeHitchStats(); }

   inline bool IsShadowsActive(const DeviceState& s) { return rt_shadows && IsReady(s) && s.valid_shadows.load(std::memory_order_acquire); }
   inline bool IsGIActive(const DeviceState& s) { return rt_gi && IsReady(s) && s.valid_gi.load(std::memory_order_acquire); }
   inline ID3D11ShaderResourceView* GetRoomKeySRV(const DeviceState& s) { return IsGIActive(s) ? s.room_key_srv.get() : nullptr; }
   inline ID3D11ShaderResourceView* GetGIDynSRV(const DeviceState& s) { return IsGIActive(s) ? s.last_gi_dyn_srv.get() : nullptr; }
   inline bool GetCharaGISRVs(const DeviceState& s, ID3D11ShaderResourceView*& gi_srv, ID3D11ShaderResourceView*& dir_srv)
   {
      const int slot = s.chara_gi_slot & 1;
      if (!chara_env_blend || !IsGIActive(s) || !s.chara_gi_valid || !s.chara_gi[slot].srv || !s.chara_dir[slot].srv)
      {
         gi_srv = nullptr;
         dir_srv = nullptr;
         return false;
      }
      gi_srv = s.chara_gi[slot].srv.get();
      dir_srv = s.chara_dir[slot].srv.get();
      return true;
   }

   inline bool EnsureCharaGITargets(ID3D11Device* dev11, DeviceState& state)
   {
      if (!state.chara_gi_cb)
      {
         const CD3D11_BUFFER_DESC desc(16u, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(dev11->CreateBuffer(&desc, nullptr, &state.chara_gi_cb))) return false;
      }
      auto ensure_pair = [&](DeviceState::CharaGITarget& t) -> bool {
         if (t.srv && t.rtv) return true;
         t = {};
         const CD3D11_TEXTURE2D_DESC td(DXGI_FORMAT_R16G16B16A16_FLOAT, DeviceState::kCharaGIW, DeviceState::kCharaGIH, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
         return SUCCEEDED(dev11->CreateTexture2D(&td, nullptr, &t.tex))
             && SUCCEEDED(dev11->CreateRenderTargetView(t.tex.get(), nullptr, &t.rtv))
             && SUCCEEDED(dev11->CreateShaderResourceView(t.tex.get(), nullptr, &t.srv));
      };
      return ensure_pair(state.chara_gi[0]) && ensure_pair(state.chara_gi[1])
          && ensure_pair(state.chara_dir[0]) && ensure_pair(state.chara_dir[1]);
   }

   inline bool Invert4x4(const float m[16], float inv[16])
   {
      double a[4][8] = {};
      for (int r = 0; r < 4; r++)
      {
         for (int c = 0; c < 4; c++) a[r][c] = m[r * 4 + c];
         a[r][r + 4] = 1.0;
      }
      for (int i = 0; i < 4; i++)
      {
         int p = i;
         for (int r = i + 1; r < 4; r++) if (std::fabs(a[r][i]) > std::fabs(a[p][i])) p = r;
         if (std::fabs(a[p][i]) < 1e-12) return false;
         if (p != i) for (int c = 0; c < 8; c++) std::swap(a[i][c], a[p][c]);
         const double d = a[i][i];
         for (int c = 0; c < 8; c++) a[i][c] /= d;
         for (int r = 0; r < 4; r++) if (r != i)
         {
            const double f = a[r][i];
            for (int c = 0; c < 8; c++) a[r][c] -= f * a[i][c];
         }
      }
      for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) inv[r * 4 + c] = float(a[r][c + 4]);
      return true;
   }

   // Gives up on DXR for this device: logs why, and frees what was captured for it. From any thread, takes neither "exec_mutex" nor "active_tex_mutex"
   inline void FailInit(DeviceState& state)
   {
      init_failed.store(true, std::memory_order_release);
      state.valid_shadows.store(false, std::memory_order_release);
      state.valid_gi.store(false, std::memory_order_release);
      state.valid_refl.store(false, std::memory_order_release);
      reshade::log::message(reshade::log::level::warning, ("Blue Reflection DXR: off, " + state.dev.GetStatus()).c_str());

      auto& scene = GlobalScene();
      decltype(scene.captured_buffers) buffers; // All of these are released after the locks
      decltype(scene.captured_textures) textures;
      decltype(state.pending_gpu_buffers) pending_buffers;
      decltype(state.pending_gpu_textures) pending_textures;
      {
         const auto lock = scene.LockCaptureExclusive();
         buffers.swap(scene.captured_buffers);
         textures.swap(scene.captured_textures);
         scene.total_captured_bytes = 0;
         scene.total_captured_tex_bytes = 0;
         scene.stat_captured_buffers = 0;
         scene.stat_captured_textures = 0;
      }
      {
         const std::lock_guard lock(state.gpu_cap_mutex);
         pending_buffers.swap(state.pending_gpu_buffers);
         pending_textures.swap(state.pending_gpu_textures);
         state.queued_gpu_captures.clear();
         state.queued_tex_captures.clear();
      }
   }

   // The part that takes long, on the background thread. Stops between two steps when it is canceled
   inline bool LoadDevice12(DeviceState& state)
   {
      const auto canceled = [&state] { return state.init.cancel.load(std::memory_order_acquire); };
      if (canceled()) return false;
      AdapterOnlyDevice adapter_only;
      adapter_only.adapter = state.init.adapter.Get();
      const bool created = state.dev.Init(reinterpret_cast<ID3D11Device*>(&adapter_only), false);
      state.dev.fence11.Reset(); // Our stand-in
      if (!created || canceled()) return false;
      state.init.ready_status = state.dev.GetStatus();
      state.dev.SetStatus("loading its shaders in the background");

      const auto load = [&](const char* file, DXR::ComPtr<ID3D12PipelineState>& pso) { return !canceled() && state.dev.LoadComputePipelineFromFile(dxr_shader_dir / file, pso); };
      const bool ok =
         load("Luma_BR_DXR_UnpackSkin.cso", state.pso_unpack) &&
         load("Luma_BR_RTShadows.cso", state.pso_shadows) &&
         load("Luma_BR_RTReflections.cso", state.pso_refl) &&
         load("Luma_BR_RTGI.cso", state.pso_gi) &&
         load("Luma_BR_DXR_Denoise.cso", state.pso_denoise);
      if (!ok)
      {
         if (!canceled()) state.dev.SetStatus("DXR shaders missing or rejected in " + dxr_shader_dir.string());
         return false;
      }
      // Optional joint dual-channel denoiser (fuses RTGI radiance + dominant bounce direction into ONE dispatch -> ~1.3ms saved!)
      (void)load("Luma_BR_DXR_DenoiseDual.cso", state.pso_denoise_dual);
      // Optional 4-ray 3D camera collision probe shader (gracefully skipped if missing)
      (void)load("Luma_BR_DXR_CamCollide.cso", state.pso_cam_collide);
      if (canceled()) return false;
      for (uint32_t f = 0; f < DXR::kFramesInFlight; f++)
         for (uint32_t c = 0; c < 14; c++)
            if (!state.dev.CreateBuffer12(sizeof(DXR::ConstantsCPU), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, state.cb_ring[f][c], true))
            {
               state.dev.SetStatus("D3D12 constant buffers could not be created");
               return false;
            }
      state.dev.CreateBuffer12(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, state.cam_collide_uav, false); // All buffers start like that
      state.cam_collide_state = D3D12_RESOURCE_STATE_COMMON;
      for (uint32_t f = 0; f < DXR::kFramesInFlight; f++)
         state.dev.CreateBuffer12(256, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, state.cam_collide_rb[f], false);

      if (FAILED(state.dev.dev12->CreateSharedHandle(state.dev.fence12.Get(), nullptr, GENERIC_ALL, nullptr, &state.init.fence_handle)))
      {
         state.init.fence_handle = nullptr;
         state.dev.SetStatus("CreateSharedHandle for fence failed");
         return false;
      }
      return !canceled();
   }

   // Releases what a failed init leaves behind in D3D11 and gives up
   inline void AbandonInit(DeviceState& state, const std::string& status = {})
   {
      if (!status.empty()) state.dev.SetStatus(status);
      state.skin_so_srv.reset();
      state.hair_so_srv.reset();
      state.skin_so_buf.reset();
      state.hair_so_buf.reset();
      FailInit(state);
   }

   // Starts the background thread, once per device. Call it as early as possible, on the thread that presents
   inline void StartAsyncInit(ID3D11Device* native_device, DeviceState& state)
   {
      if (!native_device || !WantsCaptures() || state.init_attempted.exchange(true, std::memory_order_acq_rel)) return;
      auto& init = state.init;
      init.started = std::chrono::steady_clock::now();
      state.dev.SetStatus("starting in the background");

      DXR::ComPtr<IDXGIDevice> dxgi_device;
      if (FAILED(native_device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) || FAILED(dxgi_device->GetAdapter(&init.adapter)))
      {
         AbandonInit(state, "Failed to query D3D11 DXGI adapter");
         return;
      }
      init.stage.store(AsyncInit::Stage::Running, std::memory_order_release);
      try
      {
         init.thread = std::thread([&state]
         {
            bool ok = false;
            try { ok = LoadDevice12(state); }
            catch (...)
            {
               state.dev.fence11.Reset();
               state.dev.SetStatus("out of memory");
            }
            state.init.stage.store(ok ? AsyncInit::Stage::Loaded : AsyncInit::Stage::Failed, std::memory_order_release);
         });
      }
      catch (const std::system_error&)
      {
         init.stage.store(AsyncInit::Stage::Finished, std::memory_order_release);
         AbandonInit(state, "its thread could not be started");
      }
   }

   // The D3D11 side, in steps, so that no frame gets all of it. Not while the background thread runs: the driver makes large D3D11 allocations wait for the creation of
   // the D3D12 device (up to 12 ms were measured), even though that doesn't take the D3D11 lock. Returns what went wrong
   constexpr uint32_t kDevice11Steps = 4;
   inline const char* CreateDevice11Objects(ID3D11Device* dev11, DeviceState& state, uint32_t step)
   {
      const auto stream_out = [dev11](uint32_t vertices, com_ptr<ID3D11Buffer>& buffer, com_ptr<ID3D11ShaderResourceView>& srv)
      {
         D3D11_BUFFER_DESC bd = {};
         bd.ByteWidth = vertices * 16;
         bd.Usage = D3D11_USAGE_DEFAULT;
         bd.BindFlags = D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE;
         D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
         sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
         sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
         sd.Buffer.NumElements = vertices;
         return SUCCEEDED(dev11->CreateBuffer(&bd, nullptr, &buffer)) && SUCCEEDED(dev11->CreateShaderResourceView(buffer.get(), &sd, &srv));
      };
      if (step == 0) return stream_out(DXR::Scene::kMaxSkinVertices, state.skin_so_buf, state.skin_so_srv) ? nullptr : "the buffer for skinned characters could not be created";
      if (step == 1) return stream_out(DXR::Scene::kMaxHairVertices, state.hair_so_buf, state.hair_so_srv) ? nullptr : "the buffer for hair could not be created";
      if (step == 2)
      {
         const CD3D11_BUFFER_DESC cbd16(16, D3D11_BIND_CONSTANT_BUFFER);
         const CD3D11_BUFFER_DESC cbd176(176, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(dev11->CreateBuffer(&cbd16, nullptr, &state.pack_cb)) || FAILED(dev11->CreateBuffer(&cbd176, nullptr, &state.apply_cb)))
            return "D3D11 constant buffers could not be created";

         const CD3D11_TEXTURE2D_DESC rkd(DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         if (SUCCEEDED(dev11->CreateTexture2D(&rkd, nullptr, &state.room_key_tex)))
         {
            dev11->CreateShaderResourceView(state.room_key_tex.get(), nullptr, &state.room_key_srv);
            dev11->CreateUnorderedAccessView(state.room_key_tex.get(), nullptr, &state.room_key_uav);
         }
         state.room_key_reset = true;
         return nullptr;
      }
      {
         CD3D11_SAMPLER_DESC sd{ CD3D11_DEFAULT() };
         sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
         dev11->CreateSamplerState(&sd, &state.smp_linear);
         sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
         dev11->CreateSamplerState(&sd, &state.smp_point);
      }
      {
         CD3D11_DEPTH_STENCIL_DESC dd{ CD3D11_DEFAULT() };
         dd.DepthEnable = FALSE;
         dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
         dev11->CreateDepthStencilState(&dd, &state.no_depth);
         CD3D11_RASTERIZER_DESC rd{ CD3D11_DEFAULT() };
         rd.CullMode = D3D11_CULL_NONE;
         dev11->CreateRasterizerState(&rd, &state.no_cull);
      }
      {
         D3D11_BLEND_DESC b = {};
         b.IndependentBlendEnable = TRUE;
         b.RenderTarget[0] = { FALSE, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0 };
         // Hybrid RT Shadows: MIN(rt_shadow, 4K_raster_shadow) so off-screen windows & alpha-cutout leaves are NEVER lost!
         b.RenderTarget[1] = { TRUE, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN, D3D11_COLOR_WRITE_ENABLE_ALPHA };
         dev11->CreateBlendState(&b, &state.blend_shadows_only);
         // Primary RTGI + 4K Raster Shadows: multiplies albedo.a by RTAO, rebalances flat primitive ambient in t9.rgb via SRC_ALPHA while adding RTGI bounce, and leaves t9.a (4K raster + contact shadows) 100% untouched!
         b.RenderTarget[0] = { TRUE, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALPHA };
         b.RenderTarget[1] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE };
         dev11->CreateBlendState(&b, &state.blend_gi_only);
         // RTGI + Hybrid RT Shadows: additive RTGI bounce in t9.rgb + MIN(rt_shadow, 4K_raster_shadow) in t9.a
         b.RenderTarget[1] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN, D3D11_COLOR_WRITE_ENABLE_ALL };
         dev11->CreateBlendState(&b, &state.blend_both);
      }
      return nullptr;
   }

   // Call on every present. Once the background thread is done, this creates the D3D11 side over the next few presents and then publishes it all, or gives up
   inline void FinishAsyncInit(ID3D11Device* dev11, DeviceState& state)
   {
      auto& init = state.init;
      const auto stage = init.stage.load(std::memory_order_acquire);
      if (!dev11 || (stage != AsyncInit::Stage::Loaded && stage != AsyncInit::Stage::Failed)) return;
      const char* error = stage == AsyncInit::Stage::Failed ? "" : nullptr; // The thread has already set the status
      if (!error && init.next_step < kDevice11Steps)
      {
         error = CreateDevice11Objects(dev11, state, init.next_step++);
         if (!error) return;
      }
      if (!error)
      {
         DXR::ComPtr<ID3D11Device5> dev11_5;
         if (FAILED(dev11->QueryInterface(IID_PPV_ARGS(&dev11_5))) || FAILED(dev11_5->OpenSharedFence(init.fence_handle, IID_PPV_ARGS(&state.dev.fence11))))
            error = "ID3D11Device5::OpenSharedFence failed";
      }
      init.stage.store(AsyncInit::Stage::Finished, std::memory_order_relaxed); // The thread is joined at the end, not in a present
      init.adapter.Reset();
      if (init.fence_handle) CloseHandle(init.fence_handle);
      init.fence_handle = nullptr;
      if (error)
      {
         AbandonInit(state, error);
         return;
      }
      state.dev.SetStatus(init.ready_status);
      state.pipelines_loaded.store(true, std::memory_order_release);
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - init.started).count();
      reshade::log::message(reshade::log::level::info, std::format("Blue Reflection DXR: {}, {} ms after its start in the background", init.ready_status, ms).c_str());
   }

   // Hot-reloads all 5 compiled SM 6.5 DXR compute pipelines at runtime without restarting the game!
   inline bool ReloadPipelines(DeviceState& state)
   {
      const std::lock_guard lock(state.exec_mutex);
      if (!IsReady(state)) return false; // After a failed init there is more missing than the pipelines
      if (!state.dev.FlushGPU()) return false;
      state.pending_prelight_fence = 0;
      state.pending_prelight_tex.reset();
      DXR::ComPtr<ID3D12PipelineState> u, sh, rf, gi, dn;
      const bool ok =
         state.dev.LoadComputePipelineFromFile(dxr_shader_dir / "Luma_BR_DXR_UnpackSkin.cso", u) &&
         state.dev.LoadComputePipelineFromFile(dxr_shader_dir / "Luma_BR_RTShadows.cso", sh) &&
         state.dev.LoadComputePipelineFromFile(dxr_shader_dir / "Luma_BR_RTReflections.cso", rf) &&
         state.dev.LoadComputePipelineFromFile(dxr_shader_dir / "Luma_BR_RTGI.cso", gi) &&
         state.dev.LoadComputePipelineFromFile(dxr_shader_dir / "Luma_BR_DXR_Denoise.cso", dn);
      if (!ok) return false;
      state.pso_unpack = u; state.pso_shadows = sh; state.pso_refl = rf; state.pso_gi = gi; state.pso_denoise = dn;
      DXR::ComPtr<ID3D12PipelineState> cc, dnd;
      if (state.dev.LoadComputePipelineFromFile(dxr_shader_dir / "Luma_BR_DXR_DenoiseDual.cso", dnd))
         state.pso_denoise_dual = dnd;
      if (state.dev.LoadComputePipelineFromFile(dxr_shader_dir / "Luma_BR_DXR_CamCollide.cso", cc))
         state.pso_cam_collide = cc;
      state.exec_shadow_hist_valid = false;
      state.exec_gi_hist_valid = false;
      state.exec_refl_hist_valid = false;
      state.pipelines_loaded.store(true, std::memory_order_release);
      reshade::log::message(reshade::log::level::info, "Blue Reflection DXR: hot-reloaded all 5 DXIL compute pipelines");
      return true;
   }

   inline std::shared_ptr<SharedTextureSet> EnsureTextures(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceState& state, UINT w, UINT h)
   {
      if (auto current = GetActiveTextures(state); current && current->full_w == w && current->full_h == h)
         return current; // RT Shadows can still be without textures, see EnsureShadowTextures()

      auto fresh = std::make_shared<SharedTextureSet>();
      const UINT hw = (std::max)(w / 2, 1u), hh = (std::max)(h / 2, 1u);
      const UINT sr_uav = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      const UINT sr_rt = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

      {
         const auto lock = LockExec(state);
         if (state.active_tex && state.active_tex->full_w == w && state.active_tex->full_h == h)
            return state.active_tex;

         bool ok =
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R32_FLOAT, sr_uav, fresh->sh_half_depth) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_UNORM, sr_uav, fresh->sh_half_normal) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R32_FLOAT, sr_uav, fresh->sh_prev_gi_depth) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_UNORM, sr_uav, fresh->sh_prev_gi_normal) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R32_FLOAT, sr_uav, fresh->sh_prev_refl_depth) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_UNORM, sr_uav, fresh->sh_prev_refl_normal) &&
            state.dev.CreateSharedTexture(dev11, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_rt, fresh->sh_scene) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R11G11B10_FLOAT, sr_uav, fresh->sh_prev_scene) &&
            state.dev.CreateSharedTexture(dev11, 4096, DXR::Scene::kMaxSkinVertices / 4096, DXGI_FORMAT_R32G32B32A32_FLOAT, sr_uav, fresh->sh_skin_clip) &&
            state.dev.CreateSharedTexture(dev11, 4096, DXR::Scene::kMaxHairVertices / 4096, DXGI_FORMAT_R32G32B32A32_FLOAT, sr_uav, fresh->sh_hair_clip) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_raw) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_tmp) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_hist[0]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_hist[1]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_dir_raw) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_dir_tmp) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_dir_hist[0]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_dir_hist[1]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_meta[0]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_gi_meta[1]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R8G8_UNORM, sr_uav, fresh->sh_gi_dyn_raw) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R8G8_UNORM, sr_uav, fresh->sh_gi_dyn[0]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R8G8_UNORM, sr_uav, fresh->sh_gi_dyn[1]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_refl_raw) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_refl_tmp) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_refl_hist[0]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_refl_hist[1]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_refl_meta_raw) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_refl_hitt[0]) &&
            state.dev.CreateSharedTexture(dev11, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT, sr_uav, fresh->sh_refl_hitt[1]);
         if (!ok) return nullptr;
         fresh->full_w = w; fresh->full_h = h;
         fresh->half_w = hw; fresh->half_h = hh;
         {
            const std::lock_guard tex_lock(state.active_tex_mutex);
            state.active_tex = fresh;
         }
         state.exec_shadow_hist_valid = false;
         state.exec_gi_hist_valid = false;
         state.exec_refl_hist_valid = false;
         state.exec_prev_gi_guides_valid = false;
         state.exec_prev_refl_guides_valid = false;
         state.exec_prev_jx = state.exec_prev_jy = state.exec_cur_jx = state.exec_cur_jy = 0.f;
         state.valid_shadows.store(false, std::memory_order_release);
         state.valid_gi.store(false, std::memory_order_release);
         state.valid_refl.store(false, std::memory_order_release);
      }

      // Initialize shared outputs to neutral values on D3D11 so unpopulated buffers can never darken or corrupt the scene
      if (ctx)
      {
         const float neutral_gi[4] = { 0.f, 0.f, 0.f, 1.f };
         const float neutral_refl[4] = { 0.f, 0.f, 0.f, 0.f };
         const float neutral_depth[4] = { 1.f, 1.f, 1.f, 1.f };
         const float neutral_norm[4] = { 0.5f, 0.5f, 0.f, 0.f };
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_gi_raw.uav11.Get(), neutral_gi);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_gi_dir_raw.uav11.Get(), neutral_gi);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_gi_dyn_raw.uav11.Get(), neutral_refl);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_gi_dyn[0].uav11.Get(), neutral_refl);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_gi_dyn[1].uav11.Get(), neutral_refl);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_refl_raw.uav11.Get(), neutral_refl);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_refl_meta_raw.uav11.Get(), neutral_refl);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_refl_hitt[0].uav11.Get(), neutral_refl);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_refl_hitt[1].uav11.Get(), neutral_refl);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_prev_gi_depth.uav11.Get(), neutral_depth);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_prev_gi_normal.uav11.Get(), neutral_norm);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_prev_refl_depth.uav11.Get(), neutral_depth);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_prev_refl_normal.uav11.Get(), neutral_norm);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_half_depth.uav11.Get(), neutral_depth);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_half_normal.uav11.Get(), neutral_norm);
         ctx->ClearUnorderedAccessViewFloat(fresh->sh_prev_scene.uav11.Get(), neutral_refl);
      }
      state.has_prev_w2p = false;
      return fresh;
   }

   // The textures of RT Shadows (33 MB in 4K), made when they are first needed: they are off by default
   inline bool EnsureShadowTextures(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceState& state, SharedTextureSet& tex)
   {
      if (tex.shadow_textures_failed) return false;
      if (tex.sh_shadow_hist[1].tex12) return true; // Made last. Only this thread makes them
      const UINT sr_uav = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      {
         const auto lock = LockExec(state);
         for (DXR::SharedTexture* const texture : { &tex.sh_shadow_raw, &tex.sh_shadow_tmp, &tex.sh_shadow_hist[0], &tex.sh_shadow_hist[1] })
         {
            if (state.dev.CreateSharedTexture(dev11, tex.half_w, tex.half_h, DXGI_FORMAT_R16G16_FLOAT, sr_uav, *texture)) continue;
            for (DXR::SharedTexture* const made : { &tex.sh_shadow_raw, &tex.sh_shadow_tmp, &tex.sh_shadow_hist[0], &tex.sh_shadow_hist[1] }) made->Reset(); // No batch has used them yet
            tex.shadow_textures_failed = true;
            reshade::log::message(reshade::log::level::warning, "Blue Reflection DXR: no memory for the textures of RT Shadows, the game's shadows stay");
            return false;
         }
         state.exec_shadow_hist_valid = false;
      }
      const float neutral_shadow[4] = { 1.f, 1.f, 1.f, 1.f };
      ctx->ClearUnorderedAccessViewFloat(tex.sh_shadow_raw.uav11.Get(), neutral_shadow);
      return true;
   }

#if DEVELOPMENT
   // Full-res depth for the frame snapshots (33 MB in 4K). Stays until the resolution changes
   inline bool EnsureSnapshotDepth(ID3D11Device* dev11, DeviceState& state, SharedTextureSet& tex)
   {
      if (tex.sh_depth.uav11) return true;
      const auto lock = LockExec(state);
      if (state.dev.CreateSharedTexture(dev11, tex.full_w, tex.full_h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, tex.sh_depth)) return true;
      tex.sh_depth.Reset();
      return false;
   }
#endif

   // Clears GPU staging capture sets whenever DXR transitions from OFF to ON so mid-scene buffers & textures capture cleanly
   inline void CheckDxrEnableTransition(DeviceState& state)
   {
      const bool enabled = AnyEnabled();
      const bool prev = state.dxr_was_enabled.exchange(enabled, std::memory_order_acq_rel);
      if (enabled && !prev)
      {
         const std::lock_guard lock(state.gpu_cap_mutex);
         state.queued_gpu_captures.clear();
         state.pending_gpu_buffers.clear();
         state.queued_tex_captures.clear();
         state.pending_gpu_textures.clear();
         state.pending_gpu_captures.store(0, std::memory_order_release);
      }
   }

   // Queues a one-time D3D11 staging copy for a static VB/IB that was filled after CreateBuffer (UpdateSubresource/Map) or created while DXR was off
   inline void QueueGpuBufferCaptureIfMissing(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceState& state, ID3D11Buffer* buf, bool is_vb, bool is_ib)
   {
      if (!dev11 || !ctx || !buf || !WantsCaptures()) return;
      const uintptr_t handle = reinterpret_cast<uintptr_t>(buf);
      if (GlobalScene().HasBuffer(handle)) return;

      D3D11_BUFFER_DESC bd = {};
      buf->GetDesc(&bd);
      if (bd.Usage == D3D11_USAGE_DYNAMIC || bd.Usage == D3D11_USAGE_STAGING) return;
      if (bd.ByteWidth == 0 || bd.ByteWidth > (16u << 20)) return;
      {
         const std::lock_guard lock(state.gpu_cap_mutex);
         if (state.queued_gpu_captures.contains(handle) || state.pending_gpu_buffers.size() >= 512)
            return;
      }

      D3D11_BUFFER_DESC sd = {};
      sd.ByteWidth = bd.ByteWidth;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      com_ptr<ID3D11Buffer> staging;
      if (FAILED(dev11->CreateBuffer(&sd, nullptr, &staging)) || !staging) return;
      ctx->CopyResource(staging.get(), buf);

      PendingGpuBuffer item;
      item.handle = handle;
      item.staging = std::move(staging);
      item.size = bd.ByteWidth;
      item.is_vb = is_vb;
      item.is_ib = is_ib;
      item.queued_at = state.presents.load(std::memory_order_relaxed);
      const std::lock_guard lock(state.gpu_cap_mutex);
      if (state.pending_gpu_buffers.size() < 512 && !state.queued_gpu_captures.contains(handle))
      {
         state.pending_gpu_buffers.push_back(std::move(item));
         state.queued_gpu_captures.insert(handle);
         state.pending_gpu_captures.store(uint32_t(state.pending_gpu_buffers.size() + state.pending_gpu_textures.size()), std::memory_order_release);
      }
   }

   // Queues a budgeted one-time D3D11 staging copy (deferred-context safe) for a t0 diffuse texture created while DXR was off
   inline void QueueGpuTextureCaptureIfMissing(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceState& state, ID3D11Resource* res)
   {
      if (!dev11 || !ctx || !res || !WantsCaptures()) return;
      const uintptr_t handle = reinterpret_cast<uintptr_t>(res);
      if (GlobalScene().HasTexture(handle)) return;
      {
         const std::lock_guard lock(state.gpu_cap_mutex);
         if (state.queued_tex_captures.contains(handle) || state.pending_gpu_textures.size() >= 192)
            return;
      }

      auto reject = [&](uint32_t reason)
      {
         state.stat_tex_reject_reason.store(reason, std::memory_order_relaxed);
         state.stat_tex_rejects.fetch_add(1, std::memory_order_relaxed);
      };
      com_ptr<ID3D11Texture2D> tex2d;
      if (FAILED(res->QueryInterface(&tex2d)) || !tex2d) return reject(1);
      D3D11_TEXTURE2D_DESC td = {};
      tex2d->GetDesc(&td);
      if (td.ArraySize != 1 || td.SampleDesc.Count != 1) return reject(2);
      if (td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) return reject(3);
      if (td.Usage == D3D11_USAGE_DYNAMIC || td.Usage == D3D11_USAGE_STAGING) return reject(4);
      if (td.Width < 4 || td.Height < 4 || td.Width > 8192 || td.Height > 8192) return reject(5);
      if (!DXR::Scene::IsSupportedDiffuseFormat(td.Format)) return reject(6);

      const UINT levels = (td.MipLevels > 0) ? td.MipLevels : 1u;
      UINT src_mip = 0;
      while (src_mip + 1 < levels && (std::max)((std::max)(td.Width >> src_mip, 1u), (std::max)(td.Height >> src_mip, 1u)) > 512u)
         src_mip++;
      const UINT mw = (std::max)(td.Width >> src_mip, 1u);
      const UINT mh = (std::max)(td.Height >> src_mip, 1u);
      if (mw > 2048u || mh > 2048u) return reject(5);

      const bool is_bc = DXR::Scene::IsBlockCompressedFormat(td.Format);
      if (is_bc && (mw < 4u || mh < 4u || (mw & 3u) != 0u || (mh & 3u) != 0u)) return reject(5);
      const bool is_bc1 = (td.Format == DXGI_FORMAT_BC1_TYPELESS || td.Format == DXGI_FORMAT_BC1_UNORM || td.Format == DXGI_FORMAT_BC1_UNORM_SRGB);
      const size_t est_bytes = is_bc
         ? (size_t(mw / 4u) * size_t(mh / 4u) * (is_bc1 ? 8ull : 16ull))
         : (size_t(mw) * size_t(mh) * 4ull);
      if (est_bytes == 0 || est_bytes > (4ull << 20)) return reject(5);

      D3D11_TEXTURE2D_DESC sd = {};
      sd.Width = mw;
      sd.Height = mh;
      sd.MipLevels = 1;
      sd.ArraySize = 1;
      sd.Format = td.Format;
      sd.SampleDesc.Count = 1;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      com_ptr<ID3D11Texture2D> staging;
      if (FAILED(dev11->CreateTexture2D(&sd, nullptr, &staging)) || !staging) return;
      ctx->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, tex2d.get(), src_mip, nullptr);

      PendingGpuTexture item;
      item.handle = handle;
      item.staging = std::move(staging);
      item.format = td.Format;
      item.width = mw;
      item.height = mh;
      item.size = est_bytes;
      item.queued_at = state.presents.load(std::memory_order_relaxed);
      const std::lock_guard lock(state.gpu_cap_mutex);
      if (state.pending_gpu_textures.size() < 192 && !state.queued_tex_captures.contains(handle))
      {
         state.pending_gpu_textures.push_back(std::move(item));
         state.queued_tex_captures.insert(handle);
         state.pending_gpu_captures.store(uint32_t(state.pending_gpu_buffers.size() + state.pending_gpu_textures.size()), std::memory_order_release);
      }
   }

   // Finds the diffuse texture of a draw. False if its average color isn't known (yet)
   inline bool ResolveDiffuse(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceState& state, uintptr_t& tex_handle, float albedo[3])
   {
      com_ptr<ID3D11ShaderResourceView> ps_t0;
      ctx->PSGetShaderResources(0, 1, &ps_t0);
      if (!ps_t0) return false;
      com_ptr<ID3D11Resource> t0_res;
      ps_t0->GetResource(&t0_res);
      if (!t0_res) return false;
      tex_handle = reinterpret_cast<uintptr_t>(t0_res.get());
      QueueGpuTextureCaptureIfMissing(dev11, ctx, state, t0_res.get());
      return GlobalScene().GetTextureAlbedo(tex_handle, albedo);
   }

   // World position of the first bone of a draw, for the budget of the Stream-Output buffers
   inline bool GetDrawOrigin(ID3D11DeviceContext* ctx, const DLAA::VertexShader& vs, float origin[3])
   {
      if (vs.place == DLAA::invalid || vs.place_size < 48 || size_t(vs.place) + 48 > ConstantWatch::size) return false;
      com_ptr<ID3D11Buffer> cb0;
      ctx->VSGetConstantBuffers(0, 1, &cb0);
      uint8_t data[ConstantWatch::size];
      if (!cb0 || !ConstantWatch::Get(cb0.get(), size_t(vs.place) + 48, data)) return false;
      float m[12];
      std::memcpy(m, data + vs.place, sizeof(m));
      for (int i = 0; i < 3; i++) origin[i] = m[i * 4 + 3];
      return std::isfinite(origin[0]) && std::isfinite(origin[1]) && std::isfinite(origin[2]) && (origin[0] != 0.f || origin[1] != 0.f || origin[2] != 0.f);
   }

   static constexpr size_t kReadbackBudgetBytes = 8u << 20;                              // Payload drained per Present
   static constexpr std::chrono::nanoseconds kReadbackBudgetTime = std::chrono::milliseconds(1); // CPU time spent draining per Present
   static constexpr uint32_t kReadbackExpirePresents = 600; // Must outlast the slowest budgeted drain of a full queue (512 buffers + 192 textures)

   // Reads back completed staging buffer & texture copies on the immediate context (zero stalls via DO_NOT_WAIT).
   // Drains at most 8 MB / 1 ms per Present but always at least one ready copy (which alone may be up to 16 MB); the rest keep their place in the queue.
   inline void ProcessPendingGpuCaptures(ID3D11DeviceContext* imm, DeviceState& state)
   {
      if (!imm || imm->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
      auto& scene = GlobalScene();
      // Nearly every frame: nothing is queued, and nothing was destroyed or evicted. Then no lock is needed, and nothing is allocated
      if (state.pending_gpu_captures.load(std::memory_order_acquire) == 0 &&
          !scene.has_destroyed_for_gpu_cap.load(std::memory_order_acquire) && !scene.has_evicted_for_gpu_cap.load(std::memory_order_acquire)) return;
      const auto drain_start = std::chrono::steady_clock::now();
      std::vector<uintptr_t> dead, evicted;
      scene.DrainDestroyedForGpuCap(dead);
      scene.DrainEvictedForGpuCap(evicted);
      std::unordered_set<uintptr_t> dead_set(dead.begin(), dead.end());

      const uint32_t now = state.presents.load(std::memory_order_relaxed);
      std::vector<PendingGpuBuffer> ready_bufs;
      std::vector<PendingGpuTexture> ready_texs;
      {
         const std::lock_guard lock(state.gpu_cap_mutex);
         for (uintptr_t h : dead)
         {
            state.queued_gpu_captures.erase(h);
            state.queued_tex_captures.erase(h);
         }
         for (uintptr_t h : evicted)
         {
            state.queued_gpu_captures.erase(h);
            state.queued_tex_captures.erase(h);
         }
         // Moves copies that are old enough to be ready into `ready`, purging ABA-destroyed handles and stale items before they are ever mapped
         auto take_ready = [&](auto& pending, auto& queued, auto& ready, size_t max_items)
         {
            size_t keep = 0;
            for (size_t i = 0; i < pending.size(); i++)
            {
               auto& item = pending[i];
               const uint32_t age = uint32_t(now - item.queued_at);
               if (dead_set.contains(item.handle) || age >= kReadbackExpirePresents)
                  queued.erase(item.handle);
               else if (age >= 2u && ready.size() < max_items)
                  ready.push_back(std::move(item));
               else
               {
                  if (keep != i) pending[keep] = std::move(item);
                  keep++;
               }
            }
            pending.resize(keep);
         };
         take_ready(state.pending_gpu_buffers, state.queued_gpu_captures, ready_bufs, 64);
         take_ready(state.pending_gpu_textures, state.queued_tex_captures, ready_texs, 32);
         state.pending_gpu_captures.store(uint32_t(state.pending_gpu_buffers.size() + state.pending_gpu_textures.size()), std::memory_order_release);
      }
      if (ready_bufs.empty() && ready_texs.empty()) return;
      if (!WantsCaptures())
      {
         const std::lock_guard lock(state.gpu_cap_mutex);
         for (const auto& item : ready_bufs) state.queued_gpu_captures.erase(item.handle);
         for (const auto& item : ready_texs) state.queued_tex_captures.erase(item.handle);
         return;
      }

      uint32_t drained = 0;
      size_t drained_bytes = 0;
      // Leaves items that are over budget or still being written by the GPU in `items`, in order; finished handles go to `done`
      auto drain = [&](auto& items, std::vector<uintptr_t>& done, auto&& already_captured, auto&& capture)
      {
         size_t keep = 0;
         for (size_t i = 0; i < items.size(); i++)
         {
            auto& item = items[i];
            bool retry = false;
            if (!already_captured(item.handle))
            {
               const bool in_budget = drained == 0 || (drained_bytes + item.size <= kReadbackBudgetBytes &&
                                                       std::chrono::steady_clock::now() - drain_start < kReadbackBudgetTime);
               D3D11_MAPPED_SUBRESOURCE mapped = {};
               const HRESULT hr = in_budget ? imm->Map(item.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) : DXGI_ERROR_WAS_STILL_DRAWING;
               if (SUCCEEDED(hr))
               {
                  if (mapped.pData) capture(item, mapped);
                  imm->Unmap(item.staging.get(), 0);
                  drained++;
                  drained_bytes += item.size;
               }
               else retry = (hr == DXGI_ERROR_WAS_STILL_DRAWING);
            }
            if (retry)
            {
               if (keep != i) items[keep] = std::move(item);
               keep++;
            }
            else
            {
               done.push_back(item.handle);
               item.staging.reset();
            }
         }
         items.resize(keep);
      };
      std::vector<uintptr_t> done_bufs, done_texs;
      auto drain_buffers = [&]
      {
         drain(ready_bufs, done_bufs, [&](uintptr_t h) { return scene.HasBuffer(h); }, [&](const PendingGpuBuffer& item, const D3D11_MAPPED_SUBRESOURCE& mapped)
         {
            scene.OnBufferCreated(item.handle, mapped.pData, item.size, item.is_vb, item.is_ib);
            scene.stat_gpu_readbacks++;
         });
      };
      auto drain_textures = [&]
      {
         drain(ready_texs, done_texs, [&](uintptr_t h) { return scene.HasTexture(h); }, [&](const PendingGpuTexture& item, const D3D11_MAPPED_SUBRESOURCE& mapped)
         {
            DXR::MipInitView mip0;
            mip0.data = mapped.pData;
            mip0.row_pitch = mapped.RowPitch;
            scene.OnTextureCreated(item.handle, item.format, item.width, item.height, 1, &mip0);
            scene.stat_tex_readbacks++;
         });
      };
      // Alternate which queue spends first so a long buffer backlog cannot starve textures (or the reverse)
      if (now & 1u) { drain_buffers(); drain_textures(); }
      else { drain_textures(); drain_buffers(); }
      if (drained_bytes > 0) scene.hitch_readback_kb.fetch_add(uint32_t((drained_bytes + 1023u) / 1024u), std::memory_order_relaxed);

      {
         // Put unfinished items back at the FRONT: they are the oldest, and the record thread may have queued newer ones meanwhile
         const std::lock_guard lock(state.gpu_cap_mutex);
         for (uintptr_t h : done_bufs) state.queued_gpu_captures.erase(h);
         for (uintptr_t h : done_texs) state.queued_tex_captures.erase(h);
         state.pending_gpu_buffers.insert(state.pending_gpu_buffers.begin(), std::make_move_iterator(ready_bufs.begin()), std::make_move_iterator(ready_bufs.end()));
         state.pending_gpu_textures.insert(state.pending_gpu_textures.begin(), std::make_move_iterator(ready_texs.begin()), std::make_move_iterator(ready_texs.end()));
         state.pending_gpu_captures.store(uint32_t(state.pending_gpu_buffers.size() + state.pending_gpu_textures.size()), std::memory_order_release);
      }
   }

   // Returns true for foliage/grass/flower billboards and decals that must never enter opaque DXR shadow BLASes or skin_so_buf
   inline bool IsBillboardOrDecal(uint32_t vs_hash, uint32_t ps_hash)
   {
      switch (vs_hash)
      {
      case 0x10BD3092u: // objectgrass vs#0
      case 0x22F419DBu: // objectgrasspbs vs#0
      case 0x79E5D73Bu: // objectgrasspbs_gb vs#0
      case 0x72E6CD4Cu: // objectgrasspbs_n vs#0
      case 0x7982EFE8u: // objectgrasspbs_n vs#1
      case 0xB5F524E8u: // objectgrasspbs_ngb vs#0
      case 0x6AA7BE50u: // objectgrasspbs_ngb vs#1
         return true;
      default:
         break;
      }
      switch (ps_hash)
      {
      case 0x94BCC18Du: // objectgrass ps#1
      case 0x14E59995u: // objectgrasspbs ps#1
      case 0xD3890EDCu: // objectgrasspbs_gb ps#1
      case 0x53B5FD65u: case 0x45DB0C1Au: case 0xAA9DC51Cu: case 0x75624D9Eu: case 0x1323A053u: case 0xB4D9C7B8u: // objectgrasspbs_n
      case 0xFEFDCE56u: case 0xCB624E34u: case 0x36751D24u: case 0x0D5309BAu: case 0xB31E0B04u: case 0xAA1EDF01u: // objectgrasspbs_ngb
      case 0xD49E3099u: // pbdecal_cdl ps#1
      case 0x2F60EAB2u: // pbdecal_cdl ps#2
      case 0xDEE999B5u: // pbge_decal ps#1
         return true;
      default:
         return false;
      }
   }

   // Records per-submesh diffuse texture handle, fallback albedo, and static source UV VB/IB layout for dynamic character draws
   inline void RecordDynamicSubmesh(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceState& state,
      const DrawDispatchData& draw_data, uint32_t first_vert, uint32_t out_verts, bool is_hair,
      std::vector<DXR::RecordedDynamicSubmesh>& out_list)
   {
      if (out_verts < 3 || out_list.size() >= DXR::Scene::kMaxDynSubmeshes) return;
      DXR::RecordedDynamicSubmesh sub;
      sub.first_tri = first_vert / 3u;
      sub.tri_count = out_verts / 3u;
      if (is_hair)
      {
         sub.albedo[0] = 0.28f; sub.albedo[1] = 0.25f; sub.albedo[2] = 0.30f;
         sub.flags |= 1u | 4u;
      }
      else
      {
         com_ptr<ID3D11DepthStencilState> dss;
         UINT stencil_ref = 0;
         ctx->OMGetDepthStencilState(&dss, &stencil_ref);
         if ((stencil_ref & 2u) != 0u) sub.flags |= 4u; // True character submesh (excludes swaying Courtyard trees in Slot 0)
      }

      ResolveDiffuse(dev11, ctx, state, sub.tex_handle, sub.albedo);

      com_ptr<ID3D11InputLayout> il;
      ctx->IAGetInputLayout(&il);
      DXR::LayoutInfo layout;
      if (il && GlobalScene().GetLayout(reinterpret_cast<uintptr_t>(il.get()), layout) && layout.has_uv)
      {
         com_ptr<ID3D11Buffer> uv_vb;
         UINT uv_stride = 0, uv_vb_off = 0;
         ctx->IAGetVertexBuffers(layout.uv_slot, 1, &uv_vb, &uv_stride, &uv_vb_off);

         com_ptr<ID3D11Buffer> ib;
         DXGI_FORMAT ib_fmt = DXGI_FORMAT_UNKNOWN;
         UINT ib_off = 0;
         bool ib_ok = true;
         if (draw_data.indexed)
         {
            ctx->IAGetIndexBuffer(&ib, &ib_fmt, &ib_off);
            ib_ok = (ib != nullptr && (ib_fmt == DXGI_FORMAT_R16_UINT || ib_fmt == DXGI_FORMAT_R32_UINT));
         }

         if (uv_vb && uv_stride > 0 && ib_ok)
         {
            QueueGpuBufferCaptureIfMissing(dev11, ctx, state, uv_vb.get(), true, false);
            if (ib) QueueGpuBufferCaptureIfMissing(dev11, ctx, state, ib.get(), false, true);

            const UINT ib_stride = (ib_fmt == DXGI_FORMAT_R16_UINT) ? 2u : 4u;
            sub.uv_key.vb = reinterpret_cast<uintptr_t>(uv_vb.get());
            sub.uv_key.ib = reinterpret_cast<uintptr_t>(ib.get());
            sub.uv_key.start_index = draw_data.indexed ? (draw_data.first_index + ib_off / ib_stride) : draw_data.first_vertex;
            sub.uv_key.index_count = out_verts;
            sub.uv_key.base_vertex = draw_data.indexed ? draw_data.vertex_offset : 0;
            sub.uv_key.ib_format = ib_fmt;
            sub.uv_key.is_strip = 0;
            sub.uv_key.uv_vb = reinterpret_cast<uintptr_t>(uv_vb.get());
            sub.uv_key.uv_vb_offset = uv_vb_off;
            sub.uv_key.uv_stride = uv_stride;
            sub.uv_key.uv_offset = layout.uv_offset;
            sub.uv_key.uv_format = layout.uv_format;
            sub.flags |= 2u;
         }
      }

      out_list.push_back(sub);
   }

   // Called on every 3D geometry draw when any DXR toggle is active:
   //  - Before ds-cll: records rigid solid GBuffer meshes (0x03 = shadows + reflections + GI, skipping grass/flower billboards & decals)
   //    and captures GBuffer skinned character bodies via SharedSO copy (when DLAA already streamed it) or Stream Output into skin_so_buf (0x04).
   //  - Between ds-cll and rlr: captures forward character hair, sheer cloth, and eyes into hair_so_buf so reflections never look bald!
   //    DLAA only gets to these meshes after mrlr, when the game draws them into the scene itself. So they are captured into its buffer, and it reuses them, see "DLAA::CaptureEarly()"
   // "dlaa_state": to share its stream-output shaders, instead of compiling the same ones again
   inline void OnGeometryDraw(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceState& state, uint32_t vs_hash, uint32_t ps_hash, const DrawDispatchData& draw_data, std::function<void()>* original_draw, const SharedSO* shared_so = nullptr, DLAA::DeviceState* dlaa_state = nullptr)
   {
      if (!WantsCaptures() || vs_hash == 0 || !original_draw || draw_data.indirect) return;
      if (ps_hash == 0xEDA3AD64u || ps_hash == 0x8F8EC11Bu) return; // Skip outline extrusion meshes
      if (IsBillboardOrDecal(vs_hash, ps_hash)) return;            // Never capture grass/flower billboard cards or decals as opaque RT geometry/skin!

      // Forward character hair / sailor blouse (0x76FAB128) / sheer cloth / eyes capture (strictly between ds-cll and rlr!)
      if (state.prelight_done_this_frame)
      {
         if (state.refl_done_this_frame || !state.frame_want_refl || !IsReady(state)) return;
         // Skip wasted forward character captures in modes where rlr (0x30BF4818) doesn't run. Battles do have it (152 of 154 snapshots)
         if (state.frame_index > 16 && state.last_refl_record_frame + 4 < state.frame_index) return;
         if (draw_data.instance_count > 1) return; // Characters/hair are never hardware-instanced; skip instanced VFX/petals!

         const DLAA::VertexShader* vs_info = nullptr;
         {
            const std::shared_lock lock(DLAA::shaders_mutex);
            auto it = DLAA::shaders.find(vs_hash);
            if (it == DLAA::shaders.end() || it->second.effect || it->second.code.empty() || it->second.position.empty()) return;
            vs_info = &it->second;
         }

         const bool is_hair_ps = CharacterShading::IsHair(ps_hash);
         const bool is_char_fwd_ps = is_hair_ps || ps_hash == 0x76FAB128u || ps_hash == DepthOfField::translucent_cloth_hash || CharacterShading::IsCharacterPostOutline(ps_hash);
         const bool is_skinned_char_vs = (vs_info->place_size > 48 || vs_info->char_deforms);
         if (!is_char_fwd_ps && !is_skinned_char_vs) return;

         com_ptr<ID3D11RenderTargetView> rt0;
         com_ptr<ID3D11DepthStencilView> dsv;
         ctx->OMGetRenderTargets(1, &rt0, &dsv);
         if (!rt0 || !dsv) return; // Must be main camera forward pass (with scene depth), never shadow/utility pass

         const UINT draw_verts = draw_data.indexed ? draw_data.index_count : draw_data.vertex_count;
         if (draw_verts < 3) return;
         D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
         ctx->IAGetPrimitiveTopology(&topo);
         // Stream-Output capture triangle lists only so strip restarts can never misalign vertex offsets!
         if (topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return;
         const uint64_t out_verts64 = uint64_t((draw_verts / 3) * 3);
         if (out_verts64 < 3) return;
         if (out_verts64 > kMaxHairDrawVertices)
         {
            OnOversizedSO(state, vs_hash, ps_hash, out_verts64, true);
            return;
         }
         float origin[3];
         if (!state.crowd.Admit(GetDrawOrigin(ctx, *vs_info, origin) ? origin : nullptr, uint32_t(out_verts64), true))
         {
            state.stat_so_budgeted++;
            return;
         }
         if (state.hair_so_verts + out_verts64 > DXR::Scene::kMaxHairVertices)
         {
            state.stat_so_overflows++;
            return;
         }
         const UINT out_verts = UINT(out_verts64);
         const auto record = [&]
         {
            RecordDynamicSubmesh(dev11, ctx, state, draw_data, state.hair_so_verts, out_verts, is_hair_ps, state.recorded_hair_submeshes);
            state.hair_so_verts += out_verts;
            state.hair_topo_hash = (state.hair_topo_hash ^ ((uint64_t(vs_hash) << 32) | uint64_t(out_verts))) * 1099511628211ull;
         };

         // One capture for both: into the buffer of DLAA, copied to hair_so_buf at rlr. Without DLAA it goes there directly, below.
         // "shared_so" is only there in frames without rlr, where this runs for the draws after mrlr
         DLAA::DeviceState::LastCapture early;
         SharedSO early_so;
         if (!shared_so && dlaa_state && DLAA::CaptureEarly(dev11, ctx, *dlaa_state, vs_hash, *vs_info, draw_data, out_verts, original_draw, early))
         {
            early_so = { early.buffer, early.first, early.count, early.vs_hash };
            shared_so = &early_so;
         }
         if (QueueSharedSO(state.shared_hair_so_slices, shared_so, vs_hash, state.hair_so_verts, out_verts))
         {
            state.stat_hair_so_shared++;
            record();
            return;
         }

         com_ptr<ID3D11GeometryShader> prev_gs;
         ctx->GSGetShader(&prev_gs, nullptr, nullptr);
         if (prev_gs) return;

         ID3D11GeometryShader* const gs = (dlaa_state ? dlaa_state->captures : state.own_captures).Get(dev11, vs_hash, *vs_info);
         if (!gs) return;

         com_ptr<ID3D11PixelShader> prev_ps;
         com_ptr<ID3D11Buffer> prev_so;
         ctx->PSGetShader(&prev_ps, nullptr, nullptr);
         ctx->SOGetTargets(1, &prev_so);

         ID3D11Buffer* target = state.hair_so_buf.get();
         const UINT offset = state.hair_so_verts * 16;
         ctx->GSSetShader(gs, nullptr, 0);
         ctx->PSSetShader(nullptr, nullptr, 0);
         ctx->SOSetTargets(1, &target, &offset);
         (*original_draw)();

         ID3D11Buffer* prev_so_raw = prev_so.get();
         const UINT zero_off = 0;
         ctx->SOSetTargets(prev_so_raw ? 1 : 0, prev_so_raw ? &prev_so_raw : nullptr, prev_so_raw ? &zero_off : nullptr);
         ctx->GSSetShader(nullptr, nullptr, 0);
         ctx->PSSetShader(prev_ps.get(), nullptr, 0);
         record();
         return;
      }

      if (!IsReady(state)) return;

      const DLAA::VertexShader* vs_info = nullptr;
      {
         const std::shared_lock lock(DLAA::shaders_mutex);
         auto it = DLAA::shaders.find(vs_hash);
         if (it == DLAA::shaders.end() || it->second.effect) return;
         vs_info = &it->second; // unordered_map entries are never erased or relocated
      }

      // Rigid static mesh with 3x4 mL2W matrix (including wind-swaying trees/bushes/props that have no bone skinning or vCtrl ->
      // zero per-frame Stream-Output overhead and FAST_TRACE static BLASes while keeping full foliage/props in Reflections & GI!)
      if (vs_info->place != DLAA::invalid && vs_info->place_size == 48 && !vs_info->char_deforms)
      {
         if (draw_data.instance_count > 1) return; // Skip hardware-instanced static draws (per-instance transforms live outside cb0!)
         com_array<ID3D11RenderTargetView, 4> rtvs;
         com_ptr<ID3D11DepthStencilView> dsv;
         ctx->OMGetRenderTargets(4, &rtvs[0], &dsv);
         if (!dsv || !rtvs[3]) return; // Must be main GBuffer (4 MRTs + DSV)
         const uint8_t inst_mask = 0x03u; // Solid architectural/prop mesh: casts RT shadows (0x01) + visible in Reflections/GI (0x02)

         if (vs_info->place + 48 > ConstantWatch::size) return;
         com_ptr<ID3D11Buffer> cb0;
         ctx->VSGetConstantBuffers(0, 1, &cb0);
         if (!cb0) return;
         uint8_t cbuf[ConstantWatch::size];
         if (!ConstantWatch::Get(cb0.get(), vs_info->place + 48, cbuf)) return;

         com_ptr<ID3D11InputLayout> il;
         ctx->IAGetInputLayout(&il);
         DXR::LayoutInfo layout;
         if (!il || !GlobalScene().GetLayout(reinterpret_cast<uintptr_t>(il.get()), layout)) return;

         com_ptr<ID3D11Buffer> vb;
         UINT stride = 0, vb_off = 0;
         ctx->IAGetVertexBuffers(layout.pos_slot, 1, &vb, &stride, &vb_off);
         if (!vb || stride == 0) return;

         D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
         ctx->IAGetPrimitiveTopology(&topo);
         if (topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST && topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) return;

         com_ptr<ID3D11Buffer> ib;
         DXGI_FORMAT ib_fmt = DXGI_FORMAT_UNKNOWN;
         UINT ib_off = 0;
         if (draw_data.indexed)
         {
            ctx->IAGetIndexBuffer(&ib, &ib_fmt, &ib_off);
            if (!ib) return;
         }

         const UINT count = draw_data.indexed ? draw_data.index_count : draw_data.vertex_count;
         if (count < 3) return;

         // If VB/IB was filled after CreateBuffer (no initial_data), capture it via 1-time GPU staging copy
         QueueGpuBufferCaptureIfMissing(dev11, ctx, state, vb.get(), true, false);
         if (ib) QueueGpuBufferCaptureIfMissing(dev11, ctx, state, ib.get(), false, true);

         com_ptr<ID3D11Buffer> uv_vb, norm_vb;
         UINT uv_stride = 0, uv_vb_off = 0, norm_stride = 0, norm_vb_off = 0;
         if (layout.has_uv)
         {
            if (layout.uv_slot == layout.pos_slot) { uv_vb = vb; uv_stride = stride; uv_vb_off = vb_off; }
            else
            {
               ctx->IAGetVertexBuffers(layout.uv_slot, 1, &uv_vb, &uv_stride, &uv_vb_off);
               if (uv_vb && uv_stride > 0) QueueGpuBufferCaptureIfMissing(dev11, ctx, state, uv_vb.get(), true, false);
            }
         }
         if (layout.has_norm)
         {
            if (layout.norm_slot == layout.pos_slot) { norm_vb = vb; norm_stride = stride; norm_vb_off = vb_off; }
            else if (layout.has_uv && layout.norm_slot == layout.uv_slot) { norm_vb = uv_vb; norm_stride = uv_stride; norm_vb_off = uv_vb_off; }
            else
            {
               ctx->IAGetVertexBuffers(layout.norm_slot, 1, &norm_vb, &norm_stride, &norm_vb_off);
               if (norm_vb && norm_stride > 0) QueueGpuBufferCaptureIfMissing(dev11, ctx, state, norm_vb.get(), true, false);
            }
         }

         DXR::RecordedInstance inst;
         inst.key.vb = reinterpret_cast<uintptr_t>(vb.get());
         inst.key.ib = reinterpret_cast<uintptr_t>(ib.get());
         const UINT ib_stride = (ib_fmt == DXGI_FORMAT_R16_UINT) ? 2 : 4;
         inst.key.start_index = draw_data.indexed ? (draw_data.first_index + ib_off / ib_stride) : draw_data.first_vertex;
         inst.key.index_count = count;
         inst.key.base_vertex = draw_data.indexed ? draw_data.vertex_offset : 0;
         inst.key.vb_offset = vb_off;
         inst.key.stride = stride;
         inst.key.pos_offset = layout.pos_offset;
         inst.key.pos_format = layout.pos_format;
         inst.key.ib_format = ib_fmt;
         inst.key.is_strip = (topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) ? 1 : 0;
         if (layout.has_uv && uv_vb && uv_stride > 0)
         {
            inst.key.uv_vb = reinterpret_cast<uintptr_t>(uv_vb.get());
            inst.key.uv_vb_offset = uv_vb_off;
            inst.key.uv_stride = uv_stride;
            inst.key.uv_offset = layout.uv_offset;
            inst.key.uv_format = layout.uv_format;
         }
         if (layout.has_norm && norm_vb && norm_stride > 0)
         {
            inst.key.norm_vb = reinterpret_cast<uintptr_t>(norm_vb.get());
            inst.key.norm_vb_offset = norm_vb_off;
            inst.key.norm_stride = norm_stride;
            inst.key.norm_offset = layout.norm_offset;
            inst.key.norm_format = layout.norm_format;
         }
         inst.instance_mask = inst_mask;

         std::memcpy(inst.transform, cbuf + vs_info->place, 48);
         bool finite = true;
         for (float f : inst.transform) if (!std::isfinite(f)) finite = false;
         if (!finite) return;
         inst.transform_hash = DXR::Scene::HashTransform(inst.transform);
         const uint64_t dedup_key = DXR::BlasKeyHash{}(inst.key) ^ (inst.transform_hash * 0x9E3779B97F4A7C15ull);
         auto [it, inserted] = state.recorded_dedup.emplace(dedup_key, state.recorded_instances.size());
         if (inserted)
         {
            // Look up real linear diffuse albedo AND capture texture handle for D3D12 bindless sampling!
            inst.has_albedo = ResolveDiffuse(dev11, ctx, state, inst.tex_handle, inst.meta.albedo);
            state.recorded_instances.push_back(inst);
         }
         else
         {
            DXR::RecordedInstance& first = state.recorded_instances[it->second];
            first.instance_mask |= inst_mask;
            if (first.tex_handle == 0) // The first draw of this mesh had no texture bound
               first.has_albedo = ResolveDiffuse(dev11, ctx, state, first.tex_handle, first.meta.albedo);
         }
         return;
      }

      // Skinned character/enemy mesh (bone palette place_size > 48, BLENDINDICES, or vCtrl character cloth):
      // Stream camera clip-space SV_Position triangles into skin_so_buf strictly during GBuffer draws!
      if ((vs_info->place_size > 48 || vs_info->char_deforms) && !vs_info->code.empty() && !vs_info->position.empty() && state.skin_so_buf)
      {
         if (draw_data.instance_count > 1) return; // Characters are never hardware-instanced; skip instanced grass/particles/battle debris!
         com_array<ID3D11RenderTargetView, 4> rtvs;
         com_ptr<ID3D11DepthStencilView> dsv;
         ctx->OMGetRenderTargets(4, &rtvs[0], &dsv);
         if (!dsv || !rtvs[3]) return; // Must be GBuffer (4 MRTs + DSV), never shadow-map space!

         com_ptr<ID3D11DepthStencilState> dss;
         ctx->OMGetDepthStencilState(&dss, nullptr);
         if (dss)
         {
            D3D11_DEPTH_STENCIL_DESC ds_desc = {};
            dss->GetDesc(&ds_desc);
            if (!ds_desc.DepthEnable || ds_desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO) return;
         }

         const UINT draw_verts = draw_data.indexed ? draw_data.index_count : draw_data.vertex_count;
         if (draw_verts < 3) return;
         D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
         ctx->IAGetPrimitiveTopology(&topo);
         // Stream-Output capture triangle lists only so strip restarts can never misalign vertex offsets!
         if (topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return;
         const uint64_t out_verts64 = uint64_t((draw_verts / 3) * 3);
         if (out_verts64 < 3) return;
         if (out_verts64 > kMaxSkinDrawVertices)
         {
            OnOversizedSO(state, vs_hash, ps_hash, out_verts64, false);
            return;
         }
         float origin[3];
         if (!state.crowd.Admit(GetDrawOrigin(ctx, *vs_info, origin) ? origin : nullptr, uint32_t(out_verts64), false))
         {
            state.stat_so_budgeted++;
            return;
         }
         if (state.skin_so_verts + out_verts64 > DXR::Scene::kMaxSkinVertices)
         {
            state.stat_so_overflows++;
            return;
         }
         const UINT out_verts = UINT(out_verts64);

         // Fast path: reuse DLAA's already-streamed clip-space SO slice (coalesced into CopySubresourceRegion before PackSkin!)
         if (QueueSharedSO(state.shared_so_slices, shared_so, vs_hash, state.skin_so_verts, out_verts))
         {
            RecordDynamicSubmesh(dev11, ctx, state, draw_data, state.skin_so_verts, out_verts, false, state.recorded_skin_submeshes);
            state.skin_so_verts += out_verts;
            state.skin_topo_hash = (state.skin_topo_hash ^ ((uint64_t(vs_hash) << 32) | uint64_t(out_verts))) * 1099511628211ull;
            return;
         }

         com_ptr<ID3D11GeometryShader> prev_gs;
         ctx->GSGetShader(&prev_gs, nullptr, nullptr);
         if (prev_gs) return;

         ID3D11GeometryShader* const gs = (dlaa_state ? dlaa_state->captures : state.own_captures).Get(dev11, vs_hash, *vs_info);
         if (!gs) return;

         com_ptr<ID3D11PixelShader> prev_ps;
         com_ptr<ID3D11Buffer> prev_so;
         ctx->PSGetShader(&prev_ps, nullptr, nullptr);
         ctx->SOGetTargets(1, &prev_so);

         ID3D11Buffer* target = state.skin_so_buf.get();
         const UINT offset = state.skin_so_verts * 16;
         ctx->GSSetShader(gs, nullptr, 0);
         ctx->PSSetShader(nullptr, nullptr, 0);
         ctx->SOSetTargets(1, &target, &offset);
         (*original_draw)();

         ID3D11Buffer* prev_so_raw = prev_so.get();
         const UINT zero_off = 0;
         ctx->SOSetTargets(prev_so_raw ? 1 : 0, prev_so_raw ? &prev_so_raw : nullptr, prev_so_raw ? &zero_off : nullptr);
         ctx->GSSetShader(nullptr, nullptr, 0);
         ctx->PSSetShader(prev_ps.get(), nullptr, 0);
         RecordDynamicSubmesh(dev11, ctx, state, draw_data, state.skin_so_verts, out_verts, false, state.recorded_skin_submeshes);
         state.skin_so_verts += out_verts;
         state.skin_topo_hash = (state.skin_topo_hash ^ ((uint64_t(vs_hash) << 32) | uint64_t(out_verts))) * 1099511628211ull;
      }
   }

   // Spatiotemporal + A-Trous denoise chain (12-SRV stride per pass so t1..t12 never collide across passes).
   // Non-refl (3 passes): SRV [desc_base+0..35], UAV [desc_base+36..41] (42 descs total).
   // Refl (4 passes):     SRV [desc_base+0..47], UAV [desc_base+48..55] (56 descs total).
   inline void RunDenoiseChain(DXR::Device& dev, ID3D12PipelineState* pso,
      DXR::SharedTexture& raw, DXR::SharedTexture& tmp, DXR::SharedTexture& prev_hist, DXR::SharedTexture& curr_hist,
      DXR::SharedTexture& half_depth, DXR::SharedTexture& half_normal,
      DXR::SharedTexture& prev_half_depth, DXR::SharedTexture& prev_half_normal,
      DXR::Buffer12* cb_slots, const DXR::ConstantsCPU& base_cb, DXGI_FORMAT fmt, uint32_t desc_base, float temporal_alpha,
      bool is_refl_mode, DXR::SharedTexture* raw_meta = nullptr, DXR::SharedTexture* cur_meta = nullptr, DXR::SharedTexture* prev_meta = nullptr,
      float prev_jx = 0.f, float prev_jy = 0.f)
   {
      auto makeTexSRV = [&](uint32_t idx, ID3D12Resource* r, DXGI_FORMAT f) {
         D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
         d.Format = f; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
         d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1;
         dev.dev12->CreateShaderResourceView(r, &d, dev.CpuHandle(idx));
      };
      auto makeTexUAV = [&](uint32_t idx, ID3D12Resource* r, DXGI_FORMAT f) {
         D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
         d.Format = f; d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
         dev.dev12->CreateUnorderedAccessView(r, nullptr, &d, dev.CpuHandle(idx));
      };

      const UINT gx = (raw.width + 7) / 8, gy = (raw.height + 7) / 8;
      const DXGI_FORMAT meta_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
      DXR::ConstantsCPU c = base_cb;
      c.litDir0[0] = prev_jx;
      c.litDir0[1] = prev_jy;
      c.prevJitterMisc[0] = prev_jx;
      c.prevJitterMisc[1] = prev_jy;
      c.litDir1[3] = temporal_alpha;
      c.ambCol[3] = is_refl_mode ? 1.f : 0.f;

      auto fillSRVs = [&](uint32_t base, ID3D12Resource* t1, ID3D12Resource* t2, ID3D12Resource* t8, ID3D12Resource* t9) {
         makeTexSRV(base + 0,  t1, fmt);
         makeTexSRV(base + 1,  t2, fmt);
         makeTexSRV(base + 2,  half_depth.tex12.Get(), DXGI_FORMAT_R32_FLOAT);
         makeTexSRV(base + 3,  half_normal.tex12.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
         makeTexSRV(base + 4,  nullptr, DXGI_FORMAT_R32_FLOAT);
         makeTexSRV(base + 5,  nullptr, fmt);
         makeTexSRV(base + 6,  nullptr, fmt);
         makeTexSRV(base + 7,  t8, meta_fmt);
         makeTexSRV(base + 8,  t9, meta_fmt);
         makeTexSRV(base + 9,  prev_half_depth.tex12.Get(), DXGI_FORMAT_R32_FLOAT);
         makeTexSRV(base + 10, prev_half_normal.tex12.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
         makeTexSRV(base + 11, nullptr, fmt);
      };

      if (is_refl_mode)
      {
         // Step 0: Temporal ReBLUR/SVGF accumulate (raw + prev_hist -> curr_hist, raw_meta + prev_meta -> cur_meta)
         c.jitterAndMisc[3] = 0.f;
         std::memcpy(cb_slots[0].mapped, &c, sizeof(c));
         {
            DXR::BarrierBatch bb(dev.cmd12.Get());
            bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(prev_hist.tex12.Get(), prev_hist.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(curr_hist.tex12.Get(), curr_hist.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (raw_meta) bb.Transition(raw_meta->tex12.Get(), raw_meta->state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (prev_meta) bb.Transition(prev_meta->tex12.Get(), prev_meta->state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (cur_meta) bb.Transition(cur_meta->tex12.Get(), cur_meta->state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         }
         fillSRVs(desc_base + 0, raw.tex12.Get(), prev_hist.tex12.Get(),
            raw_meta ? raw_meta->tex12.Get() : nullptr, prev_meta ? prev_meta->tex12.Get() : nullptr);
         makeTexUAV(desc_base + 48, curr_hist.tex12.Get(), fmt);
         makeTexUAV(desc_base + 49, cur_meta ? cur_meta->tex12.Get() : nullptr, meta_fmt);
         dev.cmd12->SetPipelineState(pso);
         dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[0].gpu_va);
         dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 0));
         dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 48));
         dev.cmd12->Dispatch(gx, gy, 1);

         // Step 1: A-Trous step 1 (curr_hist -> raw, guided by cur_meta in t8)
         c.jitterAndMisc[3] = 1.f;
         std::memcpy(cb_slots[1].mapped, &c, sizeof(c));
         {
            DXR::BarrierBatch bb(dev.cmd12.Get());
            bb.Transition(curr_hist.tex12.Get(), curr_hist.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (cur_meta) bb.Transition(cur_meta->tex12.Get(), cur_meta->state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         }
         fillSRVs(desc_base + 12, curr_hist.tex12.Get(), curr_hist.tex12.Get(), cur_meta ? cur_meta->tex12.Get() : nullptr, nullptr);
         makeTexUAV(desc_base + 50, raw.tex12.Get(), fmt);
         makeTexUAV(desc_base + 51, nullptr, meta_fmt);
         dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[1].gpu_va);
         dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 12));
         dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 50));
         dev.cmd12->Dispatch(gx, gy, 1);

         // Step 2: A-Trous step 2 (raw -> tmp, guided by cur_meta in t8)
         c.jitterAndMisc[3] = 2.f;
         std::memcpy(cb_slots[2].mapped, &c, sizeof(c));
         {
            DXR::BarrierBatch bb(dev.cmd12.Get());
            bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(tmp.tex12.Get(), tmp.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         }
         fillSRVs(desc_base + 24, raw.tex12.Get(), raw.tex12.Get(), cur_meta ? cur_meta->tex12.Get() : nullptr, nullptr);
         makeTexUAV(desc_base + 52, tmp.tex12.Get(), fmt);
         makeTexUAV(desc_base + 53, nullptr, meta_fmt);
         dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[2].gpu_va);
         dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 24));
         dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 52));
         dev.cmd12->Dispatch(gx, gy, 1);

         // Step 4: Wide A-Trous step 4 (tmp -> raw, monotonic 15x15 half-res = 30x30 4K px bell, final output lives in raw!)
         c.jitterAndMisc[3] = 4.f;
         std::memcpy(cb_slots[3].mapped, &c, sizeof(c));
         {
            DXR::BarrierBatch bb(dev.cmd12.Get());
            bb.Transition(tmp.tex12.Get(), tmp.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         }
         fillSRVs(desc_base + 36, tmp.tex12.Get(), tmp.tex12.Get(), cur_meta ? cur_meta->tex12.Get() : nullptr, nullptr);
         makeTexUAV(desc_base + 54, raw.tex12.Get(), fmt);
         makeTexUAV(desc_base + 55, nullptr, meta_fmt);
         dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[3].gpu_va);
         dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 36));
         dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 54));
         dev.cmd12->Dispatch(gx, gy, 1);
         return;
      }

      // Non-reflection mode (Shadows / GI fallback): Step 0 + A-Trous 1, 2
      c.jitterAndMisc[3] = 0.f;
      std::memcpy(cb_slots[0].mapped, &c, sizeof(c));
      {
         DXR::BarrierBatch bb(dev.cmd12.Get());
         bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(prev_hist.tex12.Get(), prev_hist.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(curr_hist.tex12.Get(), curr_hist.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      fillSRVs(desc_base + 0, raw.tex12.Get(), prev_hist.tex12.Get(), nullptr, nullptr);
      makeTexUAV(desc_base + 36, curr_hist.tex12.Get(), fmt);
      makeTexUAV(desc_base + 37, nullptr, meta_fmt);
      dev.cmd12->SetPipelineState(pso);
      dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[0].gpu_va);
      dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 0));
      dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 36));
      dev.cmd12->Dispatch(gx, gy, 1);

      // Step 1: A-Trous step 1 (curr_hist -> tmp)
      c.jitterAndMisc[3] = 1.f;
      std::memcpy(cb_slots[1].mapped, &c, sizeof(c));
      {
         DXR::BarrierBatch bb(dev.cmd12.Get());
         bb.Transition(curr_hist.tex12.Get(), curr_hist.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(tmp.tex12.Get(), tmp.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      fillSRVs(desc_base + 12, curr_hist.tex12.Get(), curr_hist.tex12.Get(), nullptr, nullptr);
      makeTexUAV(desc_base + 38, tmp.tex12.Get(), fmt);
      makeTexUAV(desc_base + 39, nullptr, meta_fmt);
      dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[1].gpu_va);
      dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 12));
      dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 38));
      dev.cmd12->Dispatch(gx, gy, 1);

      // Step 2: A-Trous step 2 (tmp -> raw, final output lives in raw!)
      c.jitterAndMisc[3] = 2.f;
      std::memcpy(cb_slots[2].mapped, &c, sizeof(c));
      {
         DXR::BarrierBatch bb(dev.cmd12.Get());
         bb.Transition(tmp.tex12.Get(), tmp.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      fillSRVs(desc_base + 24, tmp.tex12.Get(), tmp.tex12.Get(), nullptr, nullptr);
      makeTexUAV(desc_base + 40, raw.tex12.Get(), fmt);
      makeTexUAV(desc_base + 41, nullptr, meta_fmt);
      dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[2].gpu_va);
      dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 24));
      dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 40));
      dev.cmd12->Dispatch(gx, gy, 1);
   }

   // Joint dual-channel fast/slow temporal + 3-pass A-Trous denoise chain (Step 0 + A-Trous 1, 2, 4).
   // Uses 64 descriptors: SRV [desc_base+0..47] (12-SRV stride x 4 passes), UAV [desc_base+48..63] (4 UAVs x 4 passes).
   inline void RunDenoiseChainDual(DXR::Device& dev, ID3D12PipelineState* pso,
      DXR::SharedTexture& raw, DXR::SharedTexture& tmp, DXR::SharedTexture& prev_hist, DXR::SharedTexture& curr_hist,
      DXR::SharedTexture& raw2, DXR::SharedTexture& tmp2, DXR::SharedTexture& prev_hist2, DXR::SharedTexture& curr_hist2,
      DXR::SharedTexture& prev_meta, DXR::SharedTexture& curr_meta,
      DXR::SharedTexture& raw_dyn, DXR::SharedTexture& prev_dyn, DXR::SharedTexture& curr_dyn,
      DXR::SharedTexture& half_depth, DXR::SharedTexture& half_normal,
      DXR::SharedTexture& prev_half_depth, DXR::SharedTexture& prev_half_normal,
      DXR::Buffer12* cb_slots, const DXR::ConstantsCPU& base_cb, DXGI_FORMAT fmt, uint32_t desc_base, float temporal_alpha,
      float prev_jx = 0.f, float prev_jy = 0.f)
   {
      auto makeTexSRV = [&](uint32_t idx, ID3D12Resource* r, DXGI_FORMAT f) {
         D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
         d.Format = f; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
         d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1;
         dev.dev12->CreateShaderResourceView(r, &d, dev.CpuHandle(idx));
      };
      auto makeTexUAV = [&](uint32_t idx, ID3D12Resource* r, DXGI_FORMAT f) {
         D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
         d.Format = f; d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
         dev.dev12->CreateUnorderedAccessView(r, nullptr, &d, dev.CpuHandle(idx));
      };

      const UINT gx = (raw.width + 7) / 8, gy = (raw.height + 7) / 8;
      DXR::ConstantsCPU c = base_cb;
      c.litDir0[0] = prev_jx;
      c.litDir0[1] = prev_jy;
      c.prevJitterMisc[0] = prev_jx;
      c.prevJitterMisc[1] = prev_jy;
      c.litDir1[3] = temporal_alpha;
      c.ambCol[3] = 0.f;

      auto fillDualSRVs = [&](uint32_t base, ID3D12Resource* t1, ID3D12Resource* t2, ID3D12Resource* t6, ID3D12Resource* t7, ID3D12Resource* t8, ID3D12Resource* t9, ID3D12Resource* t12) {
         makeTexSRV(base + 0,  t1, fmt);
         makeTexSRV(base + 1,  t2, fmt);
         makeTexSRV(base + 2,  half_depth.tex12.Get(), DXGI_FORMAT_R32_FLOAT);
         makeTexSRV(base + 3,  half_normal.tex12.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
         makeTexSRV(base + 4,  nullptr, DXGI_FORMAT_R32_FLOAT);
         makeTexSRV(base + 5,  t6, fmt);
         makeTexSRV(base + 6,  t7, fmt);
         makeTexSRV(base + 7,  t8, fmt);
         makeTexSRV(base + 8,  t9, DXGI_FORMAT_R8G8_UNORM);
         makeTexSRV(base + 9,  prev_half_depth.tex12.Get(), DXGI_FORMAT_R32_FLOAT);
         makeTexSRV(base + 10, prev_half_normal.tex12.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
         makeTexSRV(base + 11, t12, DXGI_FORMAT_R8G8_UNORM);
      };

      // Step 0: Joint fast/slow temporal accumulate (raw/prev_hist -> curr_hist, raw2/prev_hist2 -> curr_hist2, prev_meta -> curr_meta, raw_dyn/prev_dyn -> curr_dyn)
      c.jitterAndMisc[3] = 0.f;
      std::memcpy(cb_slots[0].mapped, &c, sizeof(c));
      {
         DXR::BarrierBatch bb(dev.cmd12.Get());
         bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(prev_hist.tex12.Get(), prev_hist.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(curr_hist.tex12.Get(), curr_hist.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(raw2.tex12.Get(), raw2.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(prev_hist2.tex12.Get(), prev_hist2.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(curr_hist2.tex12.Get(), curr_hist2.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(prev_meta.tex12.Get(), prev_meta.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(curr_meta.tex12.Get(), curr_meta.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(raw_dyn.tex12.Get(), raw_dyn.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(prev_dyn.tex12.Get(), prev_dyn.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(curr_dyn.tex12.Get(), curr_dyn.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      fillDualSRVs(desc_base + 0, raw.tex12.Get(), prev_hist.tex12.Get(), raw2.tex12.Get(), prev_hist2.tex12.Get(), prev_meta.tex12.Get(), raw_dyn.tex12.Get(), prev_dyn.tex12.Get());
      makeTexUAV(desc_base + 48, curr_hist.tex12.Get(), fmt);
      makeTexUAV(desc_base + 49, curr_hist2.tex12.Get(), fmt);
      makeTexUAV(desc_base + 50, curr_meta.tex12.Get(), fmt);
      makeTexUAV(desc_base + 51, curr_dyn.tex12.Get(), DXGI_FORMAT_R8G8_UNORM);
      dev.cmd12->SetPipelineState(pso);
      dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[0].gpu_va);
      dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 0));
      dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 48));
      dev.cmd12->Dispatch(gx, gy, 1);

      // Step 1: Joint A-Trous step 1 (3x3 LDS-cached, curr_hist/curr_hist2 -> raw/raw2, guided by curr_meta + curr_dyn)
      c.jitterAndMisc[3] = 1.f;
      std::memcpy(cb_slots[1].mapped, &c, sizeof(c));
      {
         DXR::BarrierBatch bb(dev.cmd12.Get());
         bb.Transition(curr_hist.tex12.Get(), curr_hist.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(curr_hist2.tex12.Get(), curr_hist2.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(raw2.tex12.Get(), raw2.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(curr_meta.tex12.Get(), curr_meta.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(curr_dyn.tex12.Get(), curr_dyn.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      }
      fillDualSRVs(desc_base + 12, curr_hist.tex12.Get(), curr_hist.tex12.Get(), curr_hist2.tex12.Get(), curr_hist2.tex12.Get(), curr_meta.tex12.Get(), curr_dyn.tex12.Get(), nullptr);
      makeTexUAV(desc_base + 52, raw.tex12.Get(), fmt);
      makeTexUAV(desc_base + 53, raw2.tex12.Get(), fmt);
      makeTexUAV(desc_base + 54, nullptr, fmt);
      makeTexUAV(desc_base + 55, nullptr, DXGI_FORMAT_R8G8_UNORM);
      dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[1].gpu_va);
      dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 12));
      dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 52));
      dev.cmd12->Dispatch(gx, gy, 1);

      // Step 2: Joint A-Trous step 2 (raw/raw2 -> tmp/tmp2)
      c.jitterAndMisc[3] = 2.f;
      std::memcpy(cb_slots[2].mapped, &c, sizeof(c));
      {
         DXR::BarrierBatch bb(dev.cmd12.Get());
         bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(tmp.tex12.Get(), tmp.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(raw2.tex12.Get(), raw2.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(tmp2.tex12.Get(), tmp2.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      fillDualSRVs(desc_base + 24, raw.tex12.Get(), raw.tex12.Get(), raw2.tex12.Get(), raw2.tex12.Get(), curr_meta.tex12.Get(), curr_dyn.tex12.Get(), nullptr);
      makeTexUAV(desc_base + 56, tmp.tex12.Get(), fmt);
      makeTexUAV(desc_base + 57, tmp2.tex12.Get(), fmt);
      makeTexUAV(desc_base + 58, nullptr, fmt);
      makeTexUAV(desc_base + 59, nullptr, DXGI_FORMAT_R8G8_UNORM);
      dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[2].gpu_va);
      dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 24));
      dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 56));
      dev.cmd12->Dispatch(gx, gy, 1);

      // Step 4: Wide A-Trous step 4 (monotonic 15x15 half-res = 30x30 4K px bell with zero grid ripple, tmp/tmp2 -> raw/raw2)
      c.jitterAndMisc[3] = 4.f;
      std::memcpy(cb_slots[3].mapped, &c, sizeof(c));
      {
         DXR::BarrierBatch bb(dev.cmd12.Get());
         bb.Transition(tmp.tex12.Get(), tmp.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(raw.tex12.Get(), raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(tmp2.tex12.Get(), tmp2.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(raw2.tex12.Get(), raw2.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      fillDualSRVs(desc_base + 36, tmp.tex12.Get(), tmp.tex12.Get(), tmp2.tex12.Get(), tmp2.tex12.Get(), curr_meta.tex12.Get(), curr_dyn.tex12.Get(), nullptr);
      makeTexUAV(desc_base + 60, raw.tex12.Get(), fmt);
      makeTexUAV(desc_base + 61, raw2.tex12.Get(), fmt);
      makeTexUAV(desc_base + 62, nullptr, fmt);
      makeTexUAV(desc_base + 63, nullptr, DXGI_FORMAT_R8G8_UNORM);
      dev.cmd12->SetComputeRootConstantBufferView(0, cb_slots[3].gpu_va);
      dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(desc_base + 36));
      dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(desc_base + 60));
      dev.cmd12->Dispatch(gx, gy, 1);

      // Publish temporally accumulated dyn mask into non-ping-pong raw_dyn so D3D11 Apply & DLAA read the current frame race-free!
      {
         DXR::BarrierBatch bb(dev.cmd12.Get());
         bb.Transition(curr_dyn.tex12.Get(), curr_dyn.state12, D3D12_RESOURCE_STATE_COPY_SOURCE);
         bb.Transition(raw_dyn.tex12.Get(), raw_dyn.state12, D3D12_RESOURCE_STATE_COPY_DEST);
      }
      dev.cmd12->CopyResource(raw_dyn.tex12.Get(), curr_dyn.tex12.Get());
   }

   // Completes the D3D12 -> D3D11 wait for an async-submitted PreLight batch (caller holds exec_mutex!)
   inline void FinishPreLightWaitLocked(ID3D11DeviceContext* imm, DeviceState& state)
   {
      if (!state.pending_prelight_tex && state.pending_prelight_fence == 0) return;
      auto tex = std::move(state.pending_prelight_tex);
      const uint64_t fence_val = state.pending_prelight_fence;
      const bool submitted = state.pending_prelight_submitted;
      const bool shadows_ok = state.pending_prelight_shadows_ok;
      const bool gi_ok = state.pending_prelight_gi_ok;
      state.pending_prelight_fence = 0;
      state.pending_prelight_submitted = false;
      state.pending_prelight_shadows_ok = false;
      state.pending_prelight_gi_ok = false;

      const bool synced = submitted && state.dev.WaitOnD3D11(imm, fence_val);
      if (!synced)
      {
         GlobalScene().InvalidateAccelerationStructures();
         state.prelight_miss_streak = 3u;
      }

      const bool any_ok = shadows_ok || gi_ok;
      if (synced && any_ok)
         state.prelight_miss_streak = 0u;
      else if (synced && !any_ok)
         state.prelight_miss_streak++;

      // Hold the last valid GI/Shadow output across a single transient empty-TLAS miss (<=2 frames) instead of flashing neutral for 1 frame!
      const bool hold_last = synced && !any_ok && state.prelight_miss_streak < 3u && tex != nullptr &&
                             (state.valid_gi.load(std::memory_order_relaxed) || state.valid_shadows.load(std::memory_order_relaxed));
      if (!hold_last)
      {
         state.valid_shadows.store(synced && shadows_ok, std::memory_order_release);
         state.valid_gi.store(synced && gi_ok, std::memory_order_release);

         if (imm && tex)
         {
            if ((!synced || !shadows_ok) && tex->sh_shadow_raw.uav11) // Not made before RT Shadows are enabled
            {
               const float neutral_shadow[4] = { 1.f, 1.f, 1.f, 1.f };
               imm->ClearUnorderedAccessViewFloat(tex->sh_shadow_raw.uav11.Get(), neutral_shadow);
            }
            if (!synced || !gi_ok)
            {
               const float neutral_gi[4] = { 0.f, 0.f, 0.f, 1.f };
               imm->ClearUnorderedAccessViewFloat(tex->sh_gi_raw.uav11.Get(), neutral_gi);
               imm->ClearUnorderedAccessViewFloat(tex->sh_gi_dir_raw.uav11.Get(), neutral_gi);
            }
         }
      }
   }

   inline void ExecutePreLightWaitImmediate(ID3D11DeviceContext* imm, DeviceState& state)
   {
      const auto lock = LockExec(state);
      FinishPreLightWaitLocked(imm, state);
   }

   // Submits DXR Pre-Lighting on the D3D12 Async Compute queue (optionally deferring the D3D11 fence wait so Contact Shadows overlaps!)
   inline void ExecutePreLightKickImmediate(ID3D11DeviceContext* imm, DeviceState& state, const PreLightJob& job, bool wait_immediately)
   {
      const auto lock = LockExec(state);
      const auto cpu_start = std::chrono::steady_clock::now();
      if (state.pending_prelight_fence != 0 || state.pending_prelight_tex)
         FinishPreLightWaitLocked(imm, state);

      if (!IsReady(state) || !job.tex || !job.tex->sh_half_depth.tex12)
      {
         state.valid_shadows.store(false, std::memory_order_release);
         state.valid_gi.store(false, std::memory_order_release);
         return;
      }
      auto& timers = state.prelight_timers;
      auto lap_start = std::chrono::steady_clock::now();
      const auto lap = [&lap_start](DeviceState::CpuTimer* timer)
      {
         const auto now = std::chrono::steady_clock::now();
         const auto time = now - std::exchange(lap_start, now);
         if (timer) timer->Add(time);
         return time;
      };
      const bool flushed = state.dev.SyncD3D11ToD3D12(imm);
      lap(&timers.flush);
      const bool begun = flushed && state.dev.BeginCommands();
      GlobalScene().hitch_alloc_wait_us.fetch_add(uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(lap(&timers.alloc_wait)).count()), std::memory_order_relaxed);
      if (!begun)
      {
         GlobalScene().InvalidateAccelerationStructures();
         state.valid_shadows.store(false, std::memory_order_release);
         state.valid_gi.store(false, std::memory_order_release);
         return;
      }

      auto& t = *job.tex;
      auto& scene = GlobalScene();
      const uint32_t fslot = state.dev.frame_slot;

      // Clear deferred trash & keep shared textures alive for kFramesInFlight GPU slots (P1-1 resize safety!)
      scene.BeginBuildFrame(job.frame_index, job.scene_changed); // PreLight and Reflections share one streaming budget per frame
      scene.CollectGarbage(fslot);
      state.tex_keepalive[fslot].clear();
      state.tex_keepalive[fslot].push_back(job.tex);
      if (job.tex.get() != state.last_exec_tex)
      {
         state.exec_shadow_hist_valid = false;
         state.exec_gi_hist_valid = false;
         state.exec_refl_hist_valid = false;
         state.exec_prev_gi_guides_valid = false;
         state.exec_prev_refl_guides_valid = false;
         state.exec_was_tlas_streaming = false;
         state.exec_frames_since_gi_reset = 0;
         state.prelight_miss_streak = 3u;
         state.refl_miss_streak = 3u;
         state.exec_prev_jx = state.exec_prev_jy = state.exec_cur_jx = state.exec_cur_jy = 0.f;
         state.last_exec_tex = job.tex.get();
      }

      // Advance temporal history ping-pong cleanly on new frames; invalidate history across skipped frames, scene/floor changes, OR camera cuts
      bool camera_cut = job.scene_changed;
      if (job.scene_changed)
      {
         state.prelight_miss_streak = 3u;
         state.refl_miss_streak = 3u;
         state.exec_was_tlas_streaming = false;
      }
      const float cur_eye[3] = { job.constants.vEye[0], job.constants.vEye[1], job.constants.vEye[2] };
      const float cur_fwd[3] = { job.constants.mV2W[8], job.constants.mV2W[9], job.constants.mV2W[10] };
      if (state.has_exec_prev_cam)
      {
         const float dx = cur_eye[0] - state.exec_prev_eye[0];
         const float dy = cur_eye[1] - state.exec_prev_eye[1];
         const float dz = cur_eye[2] - state.exec_prev_eye[2];
         const float dist2 = dx * dx + dy * dy + dz * dz;
         const float fdot = cur_fwd[0] * state.exec_prev_fwd[0] + cur_fwd[1] * state.exec_prev_fwd[1] + cur_fwd[2] * state.exec_prev_fwd[2];
         if (dist2 > 250.f * 250.f || fdot < 0.766f) // >2.5m teleport or >40 deg instant cut
            camera_cut = true;
      }
      const bool contiguous = (state.exec_frame_index != 0 && job.frame_index == state.exec_frame_index + 1) && !camera_cut;
      if (job.frame_index != state.exec_frame_index)
      {
         std::memcpy(state.exec_prev_eye, cur_eye, sizeof(cur_eye));
         std::memcpy(state.exec_prev_fwd, cur_fwd, sizeof(cur_fwd));
         state.has_exec_prev_cam = true;
         if (!contiguous)
         {
            state.exec_shadow_hist_valid = false;
            state.exec_gi_hist_valid = false;
            state.exec_refl_hist_valid = false;
            state.exec_prev_gi_guides_valid = false;
            state.exec_prev_refl_guides_valid = false;
            state.exec_prev_jx = job.constants.jitterAndMisc[0];
            state.exec_prev_jy = job.constants.jitterAndMisc[1];
         }
         else
         {
            state.exec_hist_idx ^= 1u;
            state.exec_prev_jx = state.exec_cur_jx;
            state.exec_prev_jy = state.exec_cur_jy;
         }
         state.exec_cur_jx = job.constants.jitterAndMisc[0];
         state.exec_cur_jy = job.constants.jitterAndMisc[1];
         // If Reflections didn't execute for >2 frames (modes without rlr; battles do run 0x30BF4818, in 152 of 154 snapshots), retire stale reflection history & valid_refl!
         if (state.last_refl_exec_frame != 0 && job.frame_index > state.last_refl_exec_frame + 2)
         {
            state.exec_refl_hist_valid = false;
            state.valid_refl.store(false, std::memory_order_release);
         }
         state.exec_frame_index = job.frame_index;
      }

      DXR::ConstantsCPU cb = job.constants;
      cb.screenSize[2] = float(job.skin_verts);
      std::memcpy(state.cb_ring[fslot][0].mapped, &cb, sizeof(cb));

      GpuProfiler::BeginBatchD3D12(state.dev.dev12.Get(), state.dev.queue12.Get(), state.dev.fence12.Get(), fslot, false);
      auto record_time = lap(nullptr);
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_PreStart);

      if (job.skin_verts >= 3)
      {
         scene.BuildSkinnedBlas(state.dev, state.pso_unpack.Get(), t.sh_skin_clip, job.skin_verts, state.cb_ring[fslot][0].gpu_va, job.skin_topo_hash);
      }
      else
      {
         scene.has_skin_blas = false;
         scene.stat_skin_verts = 0;
      }
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_SkinBlasEnd);
      lap(&timers.blas);

      // Build dynamic submesh table BEFORE BuildTLAS so RTGI can tag true character hits (flag bit 2) vs swaying foliage!
      uint32_t skin_sub_start = 0, skin_sub_count = 0, hair_sub_start = 0, hair_sub_count = 0;
      const std::vector<DXR::RecordedDynamicSubmesh> no_hair_subs;
      scene.BuildSubmeshTable(state.dev, job.skin_submeshes, no_hair_subs, skin_sub_start, skin_sub_count, hair_sub_start, hair_sub_count);
      const bool tlas_ok = scene.BuildTLAS(state.dev, job.frame_index, cb.vEye, job.instances, cb.mW2P, job.scene_changed);
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_TlasEnd);
      lap(&timers.tlas);
      state.last_meta_slot = fslot;

      // Detect ongoing static BLAS streaming (e.g. first 2-4 frames after a floor change): cap GI N<=4 while streaming
      // and perform ONE clean history reset on the frame streaming completes so partial-room GI never locks in or darkens in steps!
      const uint32_t missing_now = scene.stat_missing_blas.load(std::memory_order_relaxed);
      const bool tlas_streaming = (job.instances.size() >= 8 && missing_now > (std::max)(2u, uint32_t(job.instances.size() / 32u)));
      if (state.exec_was_tlas_streaming && !tlas_streaming)
      {
         state.exec_gi_hist_valid = false;
         state.exec_refl_hist_valid = false;
         state.exec_frames_since_gi_reset = 0;
      }
      state.exec_was_tlas_streaming = tlas_streaming;

      bool shadows_ok = false;
      bool gi_ok = false;

      if (tlas_ok)
      {
         cb.screenSize[2] = float(t.half_w);
         cb.screenSize[3] = float(t.half_h);
         cb.jitterAndMisc[3] = 2.f;

         {
            DXR::BarrierBatch bb(state.dev.cmd12.Get());
            bb.Transition(t.sh_half_depth.tex12.Get(), t.sh_half_depth.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(t.sh_half_normal.tex12.Get(), t.sh_half_normal.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(t.sh_prev_gi_depth.tex12.Get(), t.sh_prev_gi_depth.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(t.sh_prev_gi_normal.tex12.Get(), t.sh_prev_gi_normal.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (job.do_gi)
               bb.Transition(t.sh_prev_scene.tex12.Get(), t.sh_prev_scene.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         }

         auto makeTexSRV = [&](uint32_t idx, ID3D12Resource* r, DXGI_FORMAT f) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
            d.Format = f; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1;
            state.dev.dev12->CreateShaderResourceView(r, &d, state.dev.CpuHandle(idx));
         };
         auto makeBufSRV = [&](uint32_t idx, ID3D12Resource* r, UINT num, UINT stride) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
            d.Format = DXGI_FORMAT_UNKNOWN; d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Buffer.NumElements = num; d.Buffer.StructureByteStride = stride;
            state.dev.dev12->CreateShaderResourceView(r, &d, state.dev.CpuHandle(idx));
         };
         auto makeTexUAV = [&](uint32_t idx, ID3D12Resource* r, DXGI_FORMAT f) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
            d.Format = f; d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            state.dev.dev12->CreateUnorderedAccessView(r, nullptr, &d, state.dev.CpuHandle(idx));
         };

         const UINT gx = (t.half_w + 7) / 8, gy = (t.half_h + 7) / 8;
         const uint32_t cur_h = state.exec_hist_idx & 1u, prev_h = (state.exec_hist_idx + 1u) & 1u;

         cb.prevJitterMisc[0] = state.exec_prev_jx;
         cb.prevJitterMisc[1] = state.exec_prev_jy;
         if (job.do_shadows)
         {
            cb.jitterAndMisc[2] = (state.exec_shadow_hist_valid && state.exec_prev_gi_guides_valid) ? 1.f : 0.f;
            cb.jitterAndMisc[3] = 4.f; // 4 stratified angular samples -> boil-free static & soft penumbra shadows on RTX 5090
            // t3..t5 let the rays through the gaps of leaves and fences. Without them (out of memory) the shader has to take every card as solid
            const bool cutouts_bound = scene.EnsureDynSubmeshes(state.dev) && scene.instance_meta[fslot].res && scene.static_tri_attr.res;
            cb.prevJitterMisc[2] = cutouts_bound ? 1.f : 0.f;
            std::memcpy(state.cb_ring[fslot][1].mapped, &cb, sizeof(cb));
            cb.prevJitterMisc[2] = 0.f; // Only for RT Shadows, the later passes copy this
            state.dev.Transition(t.sh_shadow_raw.tex12.Get(), t.sh_shadow_raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // t1..t5 = 66..70, u0 = 71: between the shadow denoiser (24..65) and RTGI (72..90)
            makeTexSRV(66, t.sh_half_depth.tex12.Get(), DXGI_FORMAT_R32_FLOAT);
            makeTexSRV(67, t.sh_half_normal.tex12.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
            makeBufSRV(68, scene.instance_meta[fslot].res.Get(), DXR::Scene::kMaxTlasInstances, sizeof(DXR::InstanceMetaCPU));
            makeBufSRV(69, scene.static_tri_attr.res.Get(), scene.StaticTriAttrCount(), sizeof(DXR::TriAttrCPU));
            makeBufSRV(70, scene.dyn_submeshes[fslot].res.Get(), DXR::Scene::kMaxDynSubmeshes, sizeof(DXR::SubmeshMetaCPU));
            makeTexUAV(71, t.sh_shadow_raw.tex12.Get(), DXGI_FORMAT_R16G16_FLOAT);
            state.dev.cmd12->SetPipelineState(state.pso_shadows.Get());
            state.dev.cmd12->SetComputeRootConstantBufferView(0, state.cb_ring[fslot][1].gpu_va);
            state.dev.cmd12->SetComputeRootShaderResourceView(1, scene.tlas.gpu_va);
            state.dev.cmd12->SetComputeRootDescriptorTable(2, state.dev.GpuHandle(66));
            state.dev.cmd12->SetComputeRootDescriptorTable(3, state.dev.GpuHandle(71));
            state.dev.BindBindlessTable();
            GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_ShRayStart);
            state.dev.cmd12->Dispatch(gx, gy, 1);
            GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_ShRayEnd);

            RunDenoiseChain(state.dev, state.pso_denoise.Get(), t.sh_shadow_raw, t.sh_shadow_tmp, t.sh_shadow_hist[prev_h], t.sh_shadow_hist[cur_h], t.sh_half_depth, t.sh_half_normal, t.sh_prev_gi_depth, t.sh_prev_gi_normal, &state.cb_ring[fslot][3], cb, DXGI_FORMAT_R16G16_FLOAT, 24, 0.08f, false, nullptr, nullptr, nullptr, state.exec_prev_jx, state.exec_prev_jy);
            GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_ShDenoiseEnd);
            state.exec_shadow_hist_valid = true;
            shadows_ok = true;
         }
         else
         {
            state.exec_shadow_hist_valid = false;
         }

         if (job.do_gi)
         {
            const bool gi_hist_ok = state.exec_gi_hist_valid && state.exec_prev_gi_guides_valid;
            if (!gi_hist_ok) state.exec_frames_since_gi_reset = 0;
            cb.jitterAndMisc[2] = gi_hist_ok ? 1.f : 0.f;
            cb.jitterAndMisc[3] = gi_hist_ok ? 2.f : 4.f; // 4 spp on reset frame -> clean frame 0 with zero steady-state cost; 2 spp steady-state!
            cb.prevJitterMisc[2] = (!gi_hist_ok) ? 0.f : ((state.exec_frames_since_gi_reset < 6u) ? std::clamp(float(state.exec_frames_since_gi_reset) / 6.f, 0.05f, 1.f) : 0.f);
            cb.prevJitterMisc[3] = tlas_streaming ? 4.f : 0.f;
            std::memcpy(state.cb_ring[fslot][2].mapped, &cb, sizeof(cb));
            {
               DXR::BarrierBatch bb(state.dev.cmd12.Get());
               bb.Transition(t.sh_gi_raw.tex12.Get(), t.sh_gi_raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
               bb.Transition(t.sh_gi_dir_raw.tex12.Get(), t.sh_gi_dir_raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
               bb.Transition(t.sh_gi_dyn_raw.tex12.Get(), t.sh_gi_dyn_raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            scene.EnsureDynSubmeshes(state.dev);
            makeTexSRV(72, t.sh_half_depth.tex12.Get(), DXGI_FORMAT_R32_FLOAT);
            makeTexSRV(73, t.sh_half_normal.tex12.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
            makeTexSRV(74, t.sh_prev_scene.tex12.Get(), DXGI_FORMAT_R11G11B10_FLOAT);
            makeBufSRV(75, scene.instance_meta[fslot].res.Get(), DXR::Scene::kMaxTlasInstances, sizeof(DXR::InstanceMetaCPU));
            makeTexSRV(76, nullptr, DXGI_FORMAT_R32_FLOAT);
            makeBufSRV(77, scene.static_tri_attr.res.Get(), scene.StaticTriAttrCount(), sizeof(DXR::TriAttrCPU));
            makeTexSRV(78, t.sh_prev_gi_depth.tex12.Get(), DXGI_FORMAT_R32_FLOAT);
            makeTexSRV(79, t.sh_prev_gi_normal.tex12.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
            makeBufSRV(80, scene.dyn_submeshes[fslot].res.Get(), DXR::Scene::kMaxDynSubmeshes, sizeof(DXR::SubmeshMetaCPU));
            makeTexUAV(88, t.sh_gi_raw.tex12.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUAV(89, t.sh_gi_dir_raw.tex12.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUAV(90, t.sh_gi_dyn_raw.tex12.Get(), DXGI_FORMAT_R8G8_UNORM);
            state.dev.cmd12->SetPipelineState(state.pso_gi.Get());
            state.dev.cmd12->SetComputeRootConstantBufferView(0, state.cb_ring[fslot][2].gpu_va);
            state.dev.cmd12->SetComputeRootShaderResourceView(1, scene.tlas.gpu_va);
            state.dev.cmd12->SetComputeRootDescriptorTable(2, state.dev.GpuHandle(72));
            state.dev.cmd12->SetComputeRootDescriptorTable(3, state.dev.GpuHandle(88));
            state.dev.BindBindlessTable();
            GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_GiRayStart);
            state.dev.cmd12->Dispatch(gx, gy, 1);
            GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_GiRayEnd);

            if (state.pso_denoise_dual)
            {
               RunDenoiseChainDual(state.dev, state.pso_denoise_dual.Get(),
                  t.sh_gi_raw, t.sh_gi_tmp, t.sh_gi_hist[prev_h], t.sh_gi_hist[cur_h],
                  t.sh_gi_dir_raw, t.sh_gi_dir_tmp, t.sh_gi_dir_hist[prev_h], t.sh_gi_dir_hist[cur_h],
                  t.sh_gi_meta[prev_h], t.sh_gi_meta[cur_h],
                  t.sh_gi_dyn_raw, t.sh_gi_dyn[prev_h], t.sh_gi_dyn[cur_h],
                  t.sh_half_depth, t.sh_half_normal, t.sh_prev_gi_depth, t.sh_prev_gi_normal,
                  &state.cb_ring[fslot][6], cb, DXGI_FORMAT_R16G16B16A16_FLOAT, 96, 0.12f,
                  state.exec_prev_jx, state.exec_prev_jy);
            }
            else
            {
               RunDenoiseChain(state.dev, state.pso_denoise.Get(), t.sh_gi_raw, t.sh_gi_tmp, t.sh_gi_hist[prev_h], t.sh_gi_hist[cur_h], t.sh_half_depth, t.sh_half_normal, t.sh_prev_gi_depth, t.sh_prev_gi_normal, &state.cb_ring[fslot][6], cb, DXGI_FORMAT_R16G16B16A16_FLOAT, 160, 0.12f, false, nullptr, nullptr, nullptr, state.exec_prev_jx, state.exec_prev_jy);
               RunDenoiseChain(state.dev, state.pso_denoise.Get(), t.sh_gi_dir_raw, t.sh_gi_dir_tmp, t.sh_gi_dir_hist[prev_h], t.sh_gi_dir_hist[cur_h], t.sh_half_depth, t.sh_half_normal, t.sh_prev_gi_depth, t.sh_prev_gi_normal, &state.cb_ring[fslot][10], cb, DXGI_FORMAT_R16G16B16A16_FLOAT, 202, 0.14f, false, nullptr, nullptr, nullptr, state.exec_prev_jx, state.exec_prev_jy);
            }
            GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_GiDenoiseEnd);
            cb.prevJitterMisc[2] = 0.f;
            cb.prevJitterMisc[3] = 0.f;
            state.exec_gi_hist_valid = true;
            if (state.exec_frames_since_gi_reset < 16u) state.exec_frames_since_gi_reset++;
            gi_ok = true;
         }
         else
         {
            state.exec_gi_hist_valid = false;
         }

         // Copy current PreLight half-res guides to prev_gi guides (isolated from OnWaterGBuffer repack!)
         {
            DXR::BarrierBatch bb(state.dev.cmd12.Get());
            bb.Transition(t.sh_half_depth.tex12.Get(), t.sh_half_depth.state12, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bb.Transition(t.sh_half_normal.tex12.Get(), t.sh_half_normal.state12, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bb.Transition(t.sh_prev_gi_depth.tex12.Get(), t.sh_prev_gi_depth.state12, D3D12_RESOURCE_STATE_COPY_DEST);
            bb.Transition(t.sh_prev_gi_normal.tex12.Get(), t.sh_prev_gi_normal.state12, D3D12_RESOURCE_STATE_COPY_DEST);
         }
         state.dev.cmd12->CopyResource(t.sh_prev_gi_depth.tex12.Get(), t.sh_half_depth.tex12.Get());
         state.dev.cmd12->CopyResource(t.sh_prev_gi_normal.tex12.Get(), t.sh_half_normal.tex12.Get());
         state.exec_prev_gi_guides_valid = true;

         // 16-ray 3D camera collision probe (~2 microseconds, zero GPU-CPU stall via completed readback ring)
         if (state.pso_cam_collide && state.cam_collide_uav.res && state.cam_collide_rb[fslot].res)
         {
            // Harvest newest GPU-completed probe result (typically 1 frame old = 16ms) with ZERO WaitForSingleObject!
            const uint64_t completed = state.dev.fence12 ? state.dev.fence12->GetCompletedValue() : 0;
            uint64_t best_val = state.cam_collide_last_read;
            int best_slot = -1;
            for (uint32_t i = 0; i < DXR::kFramesInFlight; i++)
            {
               if (state.cam_collide_fence[i] > best_val && state.cam_collide_fence[i] <= completed)
               {
                  best_val = state.cam_collide_fence[i];
                  best_slot = int(i);
               }
            }
            if (best_slot >= 0 && state.cam_collide_rb[best_slot].res)
            {
               D3D12_RANGE rd = { 0, 16 };
               void* ptr = nullptr;
               if (SUCCEEDED(state.cam_collide_rb[best_slot].res->Map(0, &rd, &ptr)) && ptr)
               {
                  float vals[4] = { 0.f, 0.f, 0.f, 1.f };
                  std::memcpy(vals, ptr, 16);
                  D3D12_RANGE wr = { 0, 0 };
                  state.cam_collide_rb[best_slot].res->Unmap(0, &wr);
                  CameraTools::PublishDxrCollision(vals[0], vals[1], vals[2], vals[3],
                     state.cam_collide_desired[best_slot][0], state.cam_collide_desired[best_slot][1], state.cam_collide_desired[best_slot][2]);
                  state.cam_collide_last_read = best_val;
               }
            }

            float orig_look[3] = {}, game_eye[3] = {}, desired_eye[3] = {};
            float vfov_rad = 0.78539816f;
            if (CameraTools::GetDxrCollisionProbe(orig_look, game_eye, desired_eye, vfov_rad))
            {
               DXR::ConstantsCPU cbc = cb;
               std::memcpy(cbc.litDir0, orig_look, 12);
               cbc.litDir0[3] = vfov_rad;
               std::memcpy(cbc.litCol0, game_eye, 12);
               cbc.litCol0[3] = (t.full_h > 0) ? (float(t.full_w) / float(t.full_h)) : (16.f / 9.f);
               std::memcpy(cbc.litDir1, desired_eye, 12);
               cbc.litDir1[3] = 12.f; // nearClip cm
               std::memcpy(cbc.vEye, desired_eye, 12);
               std::memcpy(state.cb_ring[fslot][13].mapped, &cbc, sizeof(cbc));

               D3D12_UNORDERED_ACCESS_VIEW_DESC uavd = {};
               uavd.Format = DXGI_FORMAT_UNKNOWN;
               uavd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
               uavd.Buffer.NumElements = 1;
               uavd.Buffer.StructureByteStride = 16;
               state.dev.dev12->CreateUnorderedAccessView(state.cam_collide_uav.res.Get(), nullptr, &uavd, state.dev.CpuHandle(250));

               state.dev.Transition(state.cam_collide_uav.res.Get(), state.cam_collide_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
               state.dev.cmd12->SetPipelineState(state.pso_cam_collide.Get());
               state.dev.cmd12->SetComputeRootConstantBufferView(0, state.cb_ring[fslot][13].gpu_va);
               state.dev.cmd12->SetComputeRootShaderResourceView(1, scene.tlas.gpu_va);
               state.dev.cmd12->SetComputeRootDescriptorTable(3, state.dev.GpuHandle(250));
               state.dev.cmd12->Dispatch(1, 1, 1);

               state.dev.Transition(state.cam_collide_uav.res.Get(), state.cam_collide_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
               state.dev.cmd12->CopyBufferRegion(state.cam_collide_rb[fslot].res.Get(), 0, state.cam_collide_uav.res.Get(), 0, 16);
               state.dev.Transition(state.cam_collide_uav.res.Get(), state.cam_collide_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
               // Tag with next fence value that ExecuteAndSignal will signal + remember the exact issued desiredEye for this ring slot
               std::memcpy(state.cam_collide_desired[fslot], desired_eye, 12);
               state.cam_collide_fence[fslot] = state.dev.fence_value.load(std::memory_order_relaxed) + 1;
            }
         }
         state.stat_prelight_runs++;
      }

      // Batch ALL final shared texture transitions back to COMMON in a single ResourceBarrier call!
      {
         DXR::BarrierBatch bb(state.dev.cmd12.Get());
         if (tlas_ok)
         {
            if (shadows_ok)
            {
               bb.Transition(t.sh_shadow_raw.tex12.Get(), t.sh_shadow_raw.state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_shadow_tmp.tex12.Get(), t.sh_shadow_tmp.state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_shadow_hist[0].tex12.Get(), t.sh_shadow_hist[0].state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_shadow_hist[1].tex12.Get(), t.sh_shadow_hist[1].state12, D3D12_RESOURCE_STATE_COMMON);
            }
            if (gi_ok)
            {
               bb.Transition(t.sh_gi_raw.tex12.Get(), t.sh_gi_raw.state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_tmp.tex12.Get(), t.sh_gi_tmp.state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_hist[0].tex12.Get(), t.sh_gi_hist[0].state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_hist[1].tex12.Get(), t.sh_gi_hist[1].state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_dir_raw.tex12.Get(), t.sh_gi_dir_raw.state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_dir_tmp.tex12.Get(), t.sh_gi_dir_tmp.state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_dir_hist[0].tex12.Get(), t.sh_gi_dir_hist[0].state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_dir_hist[1].tex12.Get(), t.sh_gi_dir_hist[1].state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_meta[0].tex12.Get(), t.sh_gi_meta[0].state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_meta[1].tex12.Get(), t.sh_gi_meta[1].state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_dyn_raw.tex12.Get(), t.sh_gi_dyn_raw.state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_dyn[0].tex12.Get(), t.sh_gi_dyn[0].state12, D3D12_RESOURCE_STATE_COMMON);
               bb.Transition(t.sh_gi_dyn[1].tex12.Get(), t.sh_gi_dyn[1].state12, D3D12_RESOURCE_STATE_COMMON);
            }
            bb.Transition(t.sh_half_depth.tex12.Get(), t.sh_half_depth.state12, D3D12_RESOURCE_STATE_COMMON);
            bb.Transition(t.sh_half_normal.tex12.Get(), t.sh_half_normal.state12, D3D12_RESOURCE_STATE_COMMON);
            bb.Transition(t.sh_prev_gi_depth.tex12.Get(), t.sh_prev_gi_depth.state12, D3D12_RESOURCE_STATE_COMMON);
            bb.Transition(t.sh_prev_gi_normal.tex12.Get(), t.sh_prev_gi_normal.state12, D3D12_RESOURCE_STATE_COMMON);
            if (job.do_gi)
               bb.Transition(t.sh_prev_scene.tex12.Get(), t.sh_prev_scene.state12, D3D12_RESOURCE_STATE_COMMON);
         }
         bb.Transition(t.sh_skin_clip.tex12.Get(), t.sh_skin_clip.state12, D3D12_RESOURCE_STATE_COMMON);
      }
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_PreEnd);
      GpuProfiler::ResolveBatchD3D12(state.dev.cmd12.Get(), fslot, state.dev.fence_value.load(std::memory_order_relaxed) + 1);

      record_time += lap(nullptr);
      timers.record.Add(record_time);
      uint64_t fence_val = 0;
      const bool submitted = state.dev.ExecuteAndSignal(fence_val);
      lap(&timers.exec);
      timers.total.Add(lap_start - cpu_start);
      GpuProfiler::SetPreLightCpuUs(uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(lap_start - cpu_start).count()));
      state.pending_prelight_fence = fence_val;
      state.pending_prelight_tex = job.tex;
      state.pending_prelight_submitted = submitted;
      state.pending_prelight_shadows_ok = shadows_ok;
      state.pending_prelight_gi_ok = gi_ok;
      state.last_prelight_present.store(state.presents.load(std::memory_order_relaxed), std::memory_order_release);

      if (!submitted || wait_immediately)
         FinishPreLightWaitLocked(imm, state);
   }

   // Executes DXR Reflections on the D3D11 immediate context (reusing TLAS built in PreLight + newly lit sceneColor)
   // The caller has to flush "imm" afterwards: the wait for D3D12 is only queued here, so that whatever comes next is submitted together with it
   inline void ExecuteReflImmediate(ID3D11DeviceContext* imm, DeviceState& state, const ReflJob& job)
   {
      const auto lock = LockExec(state);
      const auto cpu_start = std::chrono::steady_clock::now();
      if (state.pending_prelight_fence != 0 || state.pending_prelight_tex)
         FinishPreLightWaitLocked(imm, state);

      auto& scene = GlobalScene();
      if (!IsReady(state) || !scene.has_tlas || !job.tex || !job.tex->sh_scene.tex12)
      {
         state.refl_miss_streak++;
         const bool hold_refl = IsReady(state) && job.tex && state.refl_miss_streak < 3u && state.valid_refl.load(std::memory_order_relaxed);
         if (!hold_refl)
         {
            state.exec_refl_hist_valid = false;
            state.valid_refl.store(false, std::memory_order_release);
            if (job.tex)
            {
               const float z[4] = { 0.f, 0.f, 0.f, 0.f };
               imm->ClearUnorderedAccessViewFloat(job.tex->sh_refl_raw.uav11.Get(), z);
            }
         }
         return;
      }
      const bool flushed = state.dev.SyncD3D11ToD3D12(imm);
      const auto alloc_start = std::chrono::steady_clock::now();
      const bool begun = flushed && state.dev.BeginCommands();
      scene.hitch_alloc_wait_us.fetch_add(uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - alloc_start).count()), std::memory_order_relaxed);
      if (!begun)
      {
         scene.InvalidateAccelerationStructures();
         state.exec_refl_hist_valid = false;
         state.valid_refl.store(false, std::memory_order_release);
         if (job.tex)
         {
            const float z[4] = { 0.f, 0.f, 0.f, 0.f };
            imm->ClearUnorderedAccessViewFloat(job.tex->sh_refl_raw.uav11.Get(), z);
         }
         return;
      }

      auto& t = *job.tex;
      const uint32_t fslot = state.dev.frame_slot;
      scene.BeginBuildFrame(job.frame_index); // PreLight and Reflections share one streaming budget per frame
      scene.CollectGarbage(fslot);
      state.tex_keepalive[fslot].clear();
      state.tex_keepalive[fslot].push_back(job.tex);
      if (job.tex.get() != state.last_exec_tex)
      {
         state.exec_shadow_hist_valid = false;
         state.exec_gi_hist_valid = false;
         state.exec_refl_hist_valid = false;
         state.exec_prev_gi_guides_valid = false;
         state.exec_prev_refl_guides_valid = false;
         state.exec_prev_jx = state.exec_prev_jy = state.exec_cur_jx = state.exec_cur_jy = 0.f;
         state.last_exec_tex = job.tex.get();
      }

      GpuProfiler::BeginBatchD3D12(state.dev.dev12.Get(), state.dev.queue12.Get(), state.dev.fence12.Get(), fslot, true);
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_ReflStart);

      // Populate per-frame dynamic character submesh metadata table (bindless diffuse tex + cached static UVs)
      uint32_t skin_sub_start = 0, skin_sub_count = 0, hair_sub_start = 0, hair_sub_count = 0;
      scene.BuildSubmeshTable(state.dev, job.skin_submeshes, job.hair_submeshes, skin_sub_start, skin_sub_count, hair_sub_start, hair_sub_count);

      // Build/refit forward hair/sheer cloth/eye BLAS and refit TLAS Slot 1 so characters have full hairstyles in glass/floor reflections!
      bool meta_updated = false;
      if (job.hair_verts >= 3 && t.sh_hair_clip.tex12)
      {
         DXR::ConstantsCPU cb_hair = job.constants;
         cb_hair.screenSize[2] = float(job.hair_verts);
         std::memcpy(state.cb_ring[fslot][5].mapped, &cb_hair, sizeof(cb_hair));
         if (scene.BuildHairBlas(state.dev, state.pso_unpack.Get(), t.sh_hair_clip, job.hair_verts, state.cb_ring[fslot][5].gpu_va, job.hair_topo_hash))
         {
            scene.EmitTLAS(state.dev, true);
            state.last_meta_slot = fslot;
            meta_updated = true;
         }
         state.dev.Transition(t.sh_hair_clip.tex12.Get(), t.sh_hair_clip.state12, D3D12_RESOURCE_STATE_COMMON);
      }
      else
      {
         scene.has_hair_blas = false;
         scene.stat_hair_verts = 0;
      }
      if (!meta_updated && scene.has_tlas && scene.WriteCurrentInstanceMeta(state.dev))
         state.last_meta_slot = fslot;
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_HairBlasEnd);

      if (!scene.has_tlas)
      {
         if (!state.dev.ExecuteAndSyncToD3D11(imm)) scene.InvalidateAccelerationStructures();
         state.exec_refl_hist_valid = false;
         state.valid_refl.store(false, std::memory_order_release);
         const float z[4] = { 0.f, 0.f, 0.f, 0.f };
         imm->ClearUnorderedAccessViewFloat(t.sh_refl_raw.uav11.Get(), z);
         return;
      }

      const uint32_t cur_h = state.exec_hist_idx & 1u, prev_h = (state.exec_hist_idx + 1u) & 1u;
      DXR::ConstantsCPU cb = job.constants;
      cb.screenSize[2] = float(t.half_w);
      cb.screenSize[3] = float(t.half_h);
      const bool refl_hist_ok = state.exec_refl_hist_valid && state.exec_prev_refl_guides_valid &&
                                state.last_refl_exec_frame != 0 && job.frame_index == state.last_refl_exec_frame + 1;
      cb.jitterAndMisc[2] = refl_hist_ok ? 1.f : 0.f;
      cb.jitterAndMisc[3] = 2.f;
      cb.prevJitterMisc[0] = state.exec_prev_jx;
      cb.prevJitterMisc[1] = state.exec_prev_jy;
      cb.prevJitterMisc[2] = job.water_fog_ext_rate;
      std::memcpy(state.cb_ring[fslot][0].mapped, &cb, sizeof(cb));

      {
         DXR::BarrierBatch bb(state.dev.cmd12.Get());
         bb.Transition(t.sh_half_depth.tex12.Get(), t.sh_half_depth.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(t.sh_half_normal.tex12.Get(), t.sh_half_normal.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(t.sh_prev_refl_depth.tex12.Get(), t.sh_prev_refl_depth.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(t.sh_prev_refl_normal.tex12.Get(), t.sh_prev_refl_normal.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(t.sh_scene.tex12.Get(), t.sh_scene.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         bb.Transition(t.sh_refl_raw.tex12.Get(), t.sh_refl_raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(t.sh_refl_meta_raw.tex12.Get(), t.sh_refl_meta_raw.state12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         bb.Transition(t.sh_refl_hitt[prev_h].tex12.Get(), t.sh_refl_hitt[prev_h].state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         if (scene.skin_vb.res) bb.Transition(scene.skin_vb.res.Get(), scene.skin_vb_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         if (scene.hair_vb.res) bb.Transition(scene.hair_vb.res.Get(), scene.hair_vb_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      }

      auto makeTexSRV = [&](uint32_t idx, ID3D12Resource* r, DXGI_FORMAT f) {
         D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
         d.Format = f; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
         d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1;
         state.dev.dev12->CreateShaderResourceView(r, &d, state.dev.CpuHandle(idx));
      };
      auto makeBufSRV = [&](uint32_t idx, ID3D12Resource* r, UINT num, UINT stride) {
         D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
         d.Format = DXGI_FORMAT_UNKNOWN; d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
         d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
         d.Buffer.NumElements = num; d.Buffer.StructureByteStride = stride;
         state.dev.dev12->CreateShaderResourceView(r, &d, state.dev.CpuHandle(idx));
      };
      auto makeTexUAV = [&](uint32_t idx, ID3D12Resource* r, DXGI_FORMAT f) {
         D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
         d.Format = f; d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
         state.dev.dev12->CreateUnorderedAccessView(r, nullptr, &d, state.dev.CpuHandle(idx));
      };

      const uint32_t meta_slot = state.last_meta_slot % DXR::kFramesInFlight;
      ID3D12Resource* meta_res = scene.instance_meta[meta_slot].res ? scene.instance_meta[meta_slot].res.Get() : scene.instance_meta[fslot].res.Get();
      scene.EnsureStaticTriAttr(state.dev, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      scene.EnsureDynSubmeshes(state.dev);
      ID3D12Resource* dummy_vb = scene.EnsureDummyVertBuffer(state.dev);
      const UINT skin_elems = scene.skin_vb.res ? (std::min)(UINT(scene.skin_vb.size / 12ull), (std::max)(scene.stat_skin_verts.load(std::memory_order_relaxed), 3u)) : 3u;
      const UINT hair_elems = scene.hair_vb.res ? (std::min)(UINT(scene.hair_vb.size / 12ull), (std::max)(scene.stat_hair_verts.load(std::memory_order_relaxed), 3u)) : 3u;

      makeTexSRV(0, t.sh_half_depth.tex12.Get(), DXGI_FORMAT_R32_FLOAT);
      makeTexSRV(1, t.sh_half_normal.tex12.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
      makeTexSRV(2, t.sh_scene.tex12.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
      makeBufSRV(3, meta_res, DXR::Scene::kMaxTlasInstances, sizeof(DXR::InstanceMetaCPU));
      makeBufSRV(4, scene.static_tri_attr.res.Get(), scene.StaticTriAttrCount(), sizeof(DXR::TriAttrCPU));
      makeBufSRV(5, scene.dyn_submeshes[fslot].res.Get(), DXR::Scene::kMaxDynSubmeshes, sizeof(DXR::SubmeshMetaCPU));
      makeBufSRV(6, scene.skin_vb.res ? scene.skin_vb.res.Get() : dummy_vb, skin_elems, 12u);
      makeBufSRV(7, scene.hair_vb.res ? scene.hair_vb.res.Get() : dummy_vb, hair_elems, 12u);
      makeTexUAV(16, t.sh_refl_raw.tex12.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
      makeTexUAV(17, t.sh_refl_meta_raw.tex12.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

      const UINT gx = (t.half_w + 7) / 8, gy = (t.half_h + 7) / 8;
      state.dev.cmd12->SetPipelineState(state.pso_refl.Get());
      state.dev.cmd12->SetComputeRootConstantBufferView(0, state.cb_ring[fslot][0].gpu_va);
      state.dev.cmd12->SetComputeRootShaderResourceView(1, scene.tlas.gpu_va);
      state.dev.cmd12->SetComputeRootDescriptorTable(2, state.dev.GpuHandle(0));
      state.dev.cmd12->SetComputeRootDescriptorTable(3, state.dev.GpuHandle(16));
      state.dev.BindBindlessTable();
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_ReflRayStart);
      state.dev.cmd12->Dispatch(gx, gy, 1);
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_ReflRayEnd);

      RunDenoiseChain(state.dev, state.pso_denoise.Get(), t.sh_refl_raw, t.sh_refl_tmp, t.sh_refl_hist[prev_h], t.sh_refl_hist[cur_h], t.sh_half_depth, t.sh_half_normal, t.sh_prev_refl_depth, t.sh_prev_refl_normal, &state.cb_ring[fslot][1], cb, DXGI_FORMAT_R16G16B16A16_FLOAT, 96, 0.08f, true, &t.sh_refl_meta_raw, &t.sh_refl_hitt[cur_h], &t.sh_refl_hitt[prev_h], state.exec_prev_jx, state.exec_prev_jy);
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_ReflDenoiseEnd);
      state.exec_refl_hist_valid = true;
      state.last_refl_exec_frame = job.frame_index;

      // Copy current Refl half-res guides (post-WaterGBuffer) to prev_refl guides for next frame's reflection validation
      {
         DXR::BarrierBatch bb(state.dev.cmd12.Get());
         bb.Transition(t.sh_half_depth.tex12.Get(), t.sh_half_depth.state12, D3D12_RESOURCE_STATE_COPY_SOURCE);
         bb.Transition(t.sh_half_normal.tex12.Get(), t.sh_half_normal.state12, D3D12_RESOURCE_STATE_COPY_SOURCE);
         bb.Transition(t.sh_prev_refl_depth.tex12.Get(), t.sh_prev_refl_depth.state12, D3D12_RESOURCE_STATE_COPY_DEST);
         bb.Transition(t.sh_prev_refl_normal.tex12.Get(), t.sh_prev_refl_normal.state12, D3D12_RESOURCE_STATE_COPY_DEST);
      }
      state.dev.cmd12->CopyResource(t.sh_prev_refl_depth.tex12.Get(), t.sh_half_depth.tex12.Get());
      state.dev.cmd12->CopyResource(t.sh_prev_refl_normal.tex12.Get(), t.sh_half_normal.tex12.Get());
      state.exec_prev_refl_guides_valid = true;

      {
         DXR::BarrierBatch bb(state.dev.cmd12.Get());
         bb.Transition(t.sh_refl_raw.tex12.Get(), t.sh_refl_raw.state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_refl_meta_raw.tex12.Get(), t.sh_refl_meta_raw.state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_refl_tmp.tex12.Get(), t.sh_refl_tmp.state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_refl_hist[0].tex12.Get(), t.sh_refl_hist[0].state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_refl_hist[1].tex12.Get(), t.sh_refl_hist[1].state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_refl_hitt[0].tex12.Get(), t.sh_refl_hitt[0].state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_refl_hitt[1].tex12.Get(), t.sh_refl_hitt[1].state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_half_depth.tex12.Get(), t.sh_half_depth.state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_half_normal.tex12.Get(), t.sh_half_normal.state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_prev_refl_depth.tex12.Get(), t.sh_prev_refl_depth.state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_prev_refl_normal.tex12.Get(), t.sh_prev_refl_normal.state12, D3D12_RESOURCE_STATE_COMMON);
         bb.Transition(t.sh_scene.tex12.Get(), t.sh_scene.state12, D3D12_RESOURCE_STATE_COMMON);
         if (scene.skin_vb.res) bb.Transition(scene.skin_vb.res.Get(), scene.skin_vb_state, D3D12_RESOURCE_STATE_COMMON);
         if (scene.hair_vb.res) bb.Transition(scene.hair_vb.res.Get(), scene.hair_vb_state, D3D12_RESOURCE_STATE_COMMON);
      }
      GpuProfiler::MarkD3D12(state.dev.cmd12.Get(), fslot, GpuProfiler::M12_ReflEnd);
      GpuProfiler::ResolveBatchD3D12(state.dev.cmd12.Get(), fslot, state.dev.fence_value.load(std::memory_order_relaxed) + 1);

      uint64_t fence_val = 0;
      bool synced = state.dev.ExecuteAndSignal(fence_val);
      if (synced && fence_val != 0)
      {
         DXR::ComPtr<ID3D11DeviceContext4> imm4;
         synced = SUCCEEDED(imm->QueryInterface(IID_PPV_ARGS(&imm4))) && SUCCEEDED(imm4->Wait(state.dev.fence11.Get(), fence_val));
      }
      const auto cpu_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - cpu_start).count();
      state.stat_refl_cpu_us = uint32_t((state.stat_refl_cpu_us.load(std::memory_order_relaxed) * 7ull + uint64_t((std::min)(cpu_us, decltype(cpu_us)(1000000)))) / 8ull);
      GpuProfiler::SetReflCpuUs(state.stat_refl_cpu_us.load(std::memory_order_relaxed));
      if (!synced)
      {
         scene.InvalidateAccelerationStructures();
         state.refl_miss_streak = 3u;
      }
      else
      {
         state.refl_miss_streak = 0u;
      }
      state.valid_refl.store(synced, std::memory_order_release);
      if (synced) state.stat_refl_runs++;
   }

   // Merged half-res quad-pack CS helper: writes "full_depth" (4K, only for snapshots, else null) + half-res sh_half_depth + half-res packed sh_half_normal in ONE dispatch!
   inline void PackHalfResInputs(ID3D11DeviceContext* ctx, DeviceState& state, ID3D11ComputeShader* cs_pack_ds, SharedTextureSet& tex,
      ID3D11ShaderResourceView* depth_srv, ID3D11ShaderResourceView* stencil_srv, ID3D11ShaderResourceView* normal_srv, ID3D11ShaderResourceView* gbuf1_srv, ID3D11ShaderResourceView* gbuf0_srv = nullptr, ID3D11UnorderedAccessView* full_depth = nullptr)
   {
      const UINT pack_params[4] = { tex.full_w, tex.full_h, tex.half_w, tex.half_h | (full_depth ? 0u : 0x80000000u) };
      ctx->UpdateSubresource(state.pack_cb.get(), 0, nullptr, pack_params, 0, 0);
      ID3D11Buffer* pcb = state.pack_cb.get();
      ID3D11ShaderResourceView* srvs[5] = { depth_srv, stencil_srv, normal_srv, gbuf1_srv, gbuf0_srv };
      ID3D11UnorderedAccessView* uavs[3] = { full_depth, tex.sh_half_depth.uav11.Get(), tex.sh_half_normal.uav11.Get() };
      ID3D11UnorderedAccessView* no_uavs[3] = {};
      ID3D11ShaderResourceView* no_srvs[5] = {};
      ctx->CSSetConstantBuffers(0, 1, &pcb);
      ctx->CSSetShaderResources(0, 5, srvs);
      ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
      ctx->CSSetShader(cs_pack_ds, nullptr, 0);
      ctx->Dispatch((tex.half_w + 7) / 8, (tex.half_h + 7) / 8, 1);
      ctx->CSSetUnorderedAccessViews(0, 3, no_uavs, nullptr);
      ctx->CSSetShaderResources(0, 5, no_srvs);
   }

   // 2x2 box-downsample CS into half-res R11G11B10_FLOAT sh_prev_scene (8x smaller in L2 for incoherent diffuse RTGI rays!)
   inline bool DownsampleToPrevScene(ID3D11DeviceContext* ctx, DeviceState& state, SharedTextureSet& tex, ID3D11ShaderResourceView* scene_srv)
   {
      if (!ctx || !scene_srv || !tex.sh_prev_scene.uav11 || !state.cs_downsample_scene || !state.pack_cb) return false;
      const UINT params[4] = { tex.full_w, tex.full_h, tex.half_w, tex.half_h };
      ctx->UpdateSubresource(state.pack_cb.get(), 0, nullptr, params, 0, 0);
      ID3D11Buffer* pcb = state.pack_cb.get();
      ID3D11ShaderResourceView* srv = scene_srv;
      ID3D11UnorderedAccessView* uav = tex.sh_prev_scene.uav11.Get();
      ID3D11ShaderResourceView* no_srv = nullptr;
      ID3D11UnorderedAccessView* no_uav = nullptr;
      ctx->CSSetConstantBuffers(0, 1, &pcb);
      ctx->CSSetShaderResources(0, 1, &srv);
      ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
      ctx->CSSetShader(state.cs_downsample_scene.get(), nullptr, 0);
      ctx->Dispatch((tex.half_w + 7) / 8, (tex.half_h + 7) / 8, 1);
      ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
      ctx->CSSetShaderResources(0, 1, &no_srv);
      return true;
   }

   // Phase 1 of DXR Pre-Lighting: packs half-res guides & skinned vertices and kicks D3D12 Async Compute WITHOUT blocking D3D11!
   // Call Contact Shadows between BeginPreLighting and EndPreLighting so 4K Contact Shadows overlaps D3D12 RTGI + Denoise!
   // Returns true when a scene/floor change or hard camera cut occurred so VfxLights/LightShafts reset their temporal history in lockstep.
   inline bool BeginPreLighting(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceData& device_data, DeviceState& state, AmbientOcclusion::DeviceState& ao_state, DLAA::DeviceState& dlaa_state, float jitter_x, float jitter_y, bool split_for_overlap = true, const float* amb_spc_scl = nullptr)
   {
      if (!AnyEnabled() || state.prelight_done_this_frame) return false;
      state.prelight_done_this_frame = true;
      state.prelight_scheduled = false;
      state.pending_apply.Reset();

      auto fail_early = [&]()
      {
         state.valid_shadows.store(false, std::memory_order_release);
         state.valid_gi.store(false, std::memory_order_release);
      };

      // Snapshot toggles once per frame so mid-frame UI clicks never desync prelight & composite
      bool want_shadows = rt_shadows;
      const bool want_gi = rt_gi;
      const bool want_refl = rt_reflections;
      state.frame_want_shadows = want_shadows;
      state.frame_want_gi = want_gi;
      state.frame_want_refl = want_refl;

      if (!IsReady(state)) { fail_early(); return false; } // Also while it still loads: the frame is that of the game

      com_ptr<ID3D11ShaderResourceView> inputs[6];
      ctx->PSGetShaderResources(4, 6, &inputs[0]);
      com_ptr<ID3D11Buffer> cb0;
      ctx->PSGetConstantBuffers(0, 1, &cb0);
      if (!inputs[0] || !inputs[1] || !inputs[2] || !inputs[3] || !inputs[5] || !cb0) { fail_early(); return false; }

      com_ptr<ID3D11Resource> depth_res, gbuf1_res, normal_res;
      inputs[0]->GetResource(&depth_res);
      inputs[2]->GetResource(&gbuf1_res);
      inputs[3]->GetResource(&normal_res);
      com_ptr<ID3D11Texture2D> depth_tex, normal_tex, gbuf1_tex;
      if (!depth_res || FAILED(depth_res->QueryInterface(&depth_tex))) { fail_early(); return false; }
      if (normal_res) normal_res->QueryInterface(&normal_tex);
      if (gbuf1_res) gbuf1_res->QueryInterface(&gbuf1_tex);
      D3D11_TEXTURE2D_DESC dd = {};
      depth_tex->GetDesc(&dd);
      if (dd.Width < 64 || dd.Height < 64) { fail_early(); return false; }

      auto tex = EnsureTextures(dev11, ctx, state, dd.Width, dd.Height);
      if (!tex) { fail_early(); return false; }
      if (want_shadows && !EnsureShadowTextures(dev11, ctx, state, *tex)) state.frame_want_shadows = want_shadows = false;
      state.last_gi_dyn_srv = tex->sh_gi_dyn_raw.srv11.Get();

      float ds_cb[72] = {};
      if (!ConstantWatch::Get(cb0.get(), sizeof(ds_cb), ds_cb)) { fail_early(); return false; }

      if (!AmbientOcclusion::GetTarget(dev11, inputs[0].get(), ao_state.depth, true, dd.Width, dd.Height) ||
          !AmbientOcclusion::GetTarget(dev11, inputs[1].get(), ao_state.albedo, false, dd.Width, dd.Height) ||
          !AmbientOcclusion::GetTarget(dev11, inputs[5].get(), ao_state.ambient, false, dd.Width, dd.Height))
      {
         fail_early();
         return false;
      }

      com_ptr<ID3D11ComputeShader> cs_pack_ds = FindComputeShader(device_data, CompileTimeStringHash("BR DXR Pack DepthStencil"));
      com_ptr<ID3D11ComputeShader> cs_pack_skin = FindComputeShader(device_data, CompileTimeStringHash("BR DXR Pack Skin"));
      if (!state.cs_downsample_scene)
         state.cs_downsample_scene = FindComputeShader(device_data, CompileTimeStringHash("BR DXR Downsample Scene"));
      if (!state.cs_room_key)
         state.cs_room_key = FindComputeShader(device_data, CompileTimeStringHash("BR DXR Room Key"));
      com_ptr<ID3D11PixelShader> ps_apply = FindPixelShader(device_data, CompileTimeStringHash("BR DXR Apply PreLight"));
      com_ptr<ID3D11VertexShader> vs_copy;
      {
         const std::shared_lock lock(s_mutex_shader_objects);
         if (auto it = device_data.native_vertex_shaders.find(CompileTimeStringHash("Copy VS")); it != device_data.native_vertex_shaders.end())
            vs_copy = it->second;
      }
      if (!cs_pack_ds || !cs_pack_skin || !ps_apply || !vs_copy) { fail_early(); return false; }

      DXR::ConstantsCPU c = {};
      std::memcpy(c.mV2W, &ds_cb[36], 64);
      std::memcpy(c.mP2W, &ds_cb[52], 64);
      if (!Invert4x4(c.mP2W, c.mW2P)) { fail_early(); return false; }
      std::memcpy(c.mPrevW2P, state.has_prev_w2p ? state.prev_w2p : c.mW2P, 64);
      std::memcpy(c.mPrevP2W, state.has_prev_w2p ? state.prev_p2w : c.mP2W, 64);
      std::memcpy(c.mPrevV2W, state.has_prev_w2p ? state.prev_v2w : c.mV2W, 64);
      std::memcpy(state.prev_w2p, c.mW2P, 64);
      std::memcpy(state.prev_p2w, c.mP2W, 64);
      std::memcpy(state.prev_v2w, c.mV2W, 64);
      state.has_prev_w2p = true;
      std::memcpy(c.litDir0, &ds_cb[0], 12);
      c.litDir0[3] = 0.012f; // Physical sun angular radius (~0.7 deg)
      std::memcpy(c.litCol0, &ds_cb[8], 12);
      c.litCol0[3] = float(state.frame_index & 0xFFFFu);
      std::memcpy(c.litDir1, &ds_cb[4], 12);
      c.litDir1[3] = sun_softness * Shadows::softness;
      std::memcpy(c.litCol1, &ds_cb[12], 12);
      c.litCol1[3] = 1.f; // Strength applied once in Apply PreLight (avoids squaring!)
      // Use mrlr's live scene-authored vAmbSpcScl (e.g. warm golden sunset in 1F Hallway, pastel cyan in Common)
      // instead of a hardcoded cold blue ambient so off-screen / occluded reflection & GI bounce matches tSceneColor!
      if (amb_spc_scl && amb_spc_scl[3] > 0.5f &&
          std::isfinite(amb_spc_scl[0]) && std::isfinite(amb_spc_scl[1]) && std::isfinite(amb_spc_scl[2]) &&
          (amb_spc_scl[0] + amb_spc_scl[1] + amb_spc_scl[2]) > 0.05f &&
          (std::fabs(amb_spc_scl[0] - 1.f) > 1e-3f || std::fabs(amb_spc_scl[1] - 1.f) > 1e-3f || std::fabs(amb_spc_scl[2] - 1.f) > 1e-3f))
      {
         c.ambCol[0] = std::clamp(amb_spc_scl[0] * 0.38f, 0.06f, 1.10f);
         c.ambCol[1] = std::clamp(amb_spc_scl[1] * 0.38f, 0.06f, 1.10f);
         c.ambCol[2] = std::clamp(amb_spc_scl[2] * 0.38f, 0.06f, 1.10f);
      }
      else
      {
         c.ambCol[0] = 0.25f; c.ambCol[1] = 0.28f; c.ambCol[2] = 0.36f;
      }
      c.ambCol[3] = refl_strength;
      std::memcpy(c.vEye, &ds_cb[16], 12);
      c.vEye[3] = 0.82f;
      c.screenSize[0] = float(dd.Width); c.screenSize[1] = float(dd.Height);
      c.screenSize[2] = float(tex->half_w); c.screenSize[3] = float(tex->half_h);
      c.jitterAndMisc[0] = jitter_x; c.jitterAndMisc[1] = jitter_y;
      state.frame_constants = c;

      // Detect floor/map switches even across loading pauses or <2.5 m room-to-room hops (e.g. Writers' Room <-> Festival Committee = 1.59 m!)
      // by comparing static rigid instance keys against the previous 3D scene frame (menus keep ~100% match; new floors drop <25%!).
      bool scene_changed = false;
      {
         std::unordered_set<uint64_t> cur_keys;
         cur_keys.reserve(state.recorded_instances.size() + 8);
         size_t matched = 0;
         for (const auto& inst : state.recorded_instances)
         {
            const uint64_t rkey = DXR::BlasKeyHash{}(inst.key) ^ (inst.transform_hash * 0x9E3779B97F4A7C15ull);
            if (cur_keys.insert(rkey).second && state.prev_scene_keys.find(rkey) != state.prev_scene_keys.end())
               matched++;
         }
         const size_t min_n = (std::min)(cur_keys.size(), state.prev_scene_keys.size());
         if (min_n >= 16 && matched * 4 < min_n)
            scene_changed = true;
         state.prev_scene_keys.swap(cur_keys);
      }
      bool rec_camera_cut = scene_changed;
      {
         const float re[3] = { c.vEye[0], c.vEye[1], c.vEye[2] };
         const float rf[3] = { c.mV2W[8], c.mV2W[9], c.mV2W[10] };
         if (state.has_rec_prev_cam)
         {
            const float dx = re[0] - state.rec_prev_eye[0], dy = re[1] - state.rec_prev_eye[1], dz = re[2] - state.rec_prev_eye[2];
            const float fdot = rf[0] * state.rec_prev_fwd[0] + rf[1] * state.rec_prev_fwd[1] + rf[2] * state.rec_prev_fwd[2];
            if (dx * dx + dy * dy + dz * dz > 250.f * 250.f || fdot < 0.766f)
               rec_camera_cut = true;
         }
         std::memcpy(state.rec_prev_eye, re, sizeof(re));
         std::memcpy(state.rec_prev_fwd, rf, sizeof(rf));
         state.has_rec_prev_cam = true;
      }
      if (rec_camera_cut) state.room_key_reset = true;

      DrawStateStack<DrawStateStackType::FullGraphics> gstack;
      DrawStateStack<DrawStateStackType::Compute> cstack;
      gstack.Cache(ctx, device_data.uav_max_count);
      cstack.Cache(ctx, device_data.uav_max_count);
      GpuProfiler::MarkD3D11(ctx, GpuProfiler::M11_DxrPrePackStart);
      ctx->OMSetRenderTargets(0, nullptr, nullptr);

      // Single merged half-res quad-pack CS: replaces 4K normal copy + 4K gbuf1 copy + 4K depth/stencil pack!
      // No shader reads the full-res sh_depth, only the frame snapshots save it
      ID3D11UnorderedAccessView* full_depth = nullptr;
#if DEVELOPMENT
      if (FrameSnapshot::IsRecording() && EnsureSnapshotDepth(dev11, state, *tex)) full_depth = tex->sh_depth.uav11.Get();
#endif
      PackHalfResInputs(ctx, state, cs_pack_ds.get(), *tex, inputs[0].get(), ao_state.depth.stencil.get(), inputs[3].get(), inputs[2].get(), inputs[1].get(), full_depth);

      // Low-ambient room key (1 threadgroup of 64 threads over untouched ds-cll_t9 ambient -> 1x1 R32F key)
      if (state.cs_room_key && state.room_key_uav)
      {
         const float sun_lum = (std::max)(c.litCol0[0], 0.f) * 0.2126f + (std::max)(c.litCol0[1], 0.f) * 0.7152f + (std::max)(c.litCol0[2], 0.f) * 0.0722f;
         struct { uint32_t w; uint32_t h; float sun_lum; float reset; } kp = { dd.Width, dd.Height, sun_lum, state.room_key_reset ? 1.f : 0.f };
         state.room_key_reset = false;
         ctx->UpdateSubresource(state.pack_cb.get(), 0, nullptr, &kp, 0, 0);
         ID3D11Buffer* kcb = state.pack_cb.get();
         ID3D11ShaderResourceView* ksrvs[3] = { inputs[5].get(), inputs[0].get(), ao_state.depth.stencil.get() };
         ID3D11ShaderResourceView* no_ksrvs[3] = {};
         ID3D11UnorderedAccessView* kuav = state.room_key_uav.get();
         ID3D11UnorderedAccessView* no_kuav = nullptr;
         ctx->CSSetConstantBuffers(0, 1, &kcb);
         ctx->CSSetShaderResources(0, 3, ksrvs);
         ctx->CSSetUnorderedAccessViews(0, 1, &kuav, nullptr);
         ctx->CSSetShader(state.cs_room_key.get(), nullptr, 0);
         ctx->Dispatch(1, 1, 1);
         ctx->CSSetUnorderedAccessViews(0, 1, &no_kuav, nullptr);
         ctx->CSSetShaderResources(0, 3, no_ksrvs);
      }

      // Flush coalesced SharedSO slices from DLAA's SO buffer into skin_so_buf right before PackSkin
      FlushSharedSO(ctx, state.shared_so_slices, state.skin_so_buf.get());

      if (state.skin_so_verts >= 3 && state.skin_so_srv)
      {
         const UINT sp[4] = { state.skin_so_verts, 0, 0, 0 };
         ctx->UpdateSubresource(state.pack_cb.get(), 0, nullptr, sp, 0, 0);
         ID3D11Buffer* pcb = state.pack_cb.get();
         ID3D11ShaderResourceView* ssrv = state.skin_so_srv.get();
         ID3D11UnorderedAccessView* suav = tex->sh_skin_clip.uav11.Get();
         ID3D11ShaderResourceView* no_srv = nullptr;
         ID3D11UnorderedAccessView* no_uav = nullptr;
         ctx->CSSetConstantBuffers(0, 1, &pcb);
         ctx->CSSetShaderResources(0, 1, &ssrv);
         ctx->CSSetUnorderedAccessViews(0, 1, &suav, nullptr);
         ctx->CSSetShader(cs_pack_skin.get(), nullptr, 0);
         ctx->Dispatch((state.skin_so_verts + 63) / 64, 1, 1);
         ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
         ctx->CSSetShaderResources(0, 1, &no_srv);
      }

      // Restore D3D11 state BEFORE finishing kick.partial so any Contact Shadows pass between Begin/End sees clean game state!
      gstack.Restore(ctx);
      cstack.Restore(ctx);

      PreLightJob job;
      job.tex = tex;
      job.constants = c;
      job.instances.swap(state.recorded_instances);
      job.skin_submeshes = state.recorded_skin_submeshes;
      job.skin_verts = state.skin_so_verts;
      job.skin_topo_hash = state.skin_topo_hash;
      job.frame_index = state.frame_index;
      job.do_shadows = want_shadows;
      job.do_gi = want_gi;
      job.wait_immediately = !split_for_overlap;
      job.scene_changed = scene_changed;
      state.stat_recorded_draws = uint32_t(job.instances.size());

      bool scheduled = false;
      if (ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
      {
         ExecutePreLightKickImmediate(ctx, state, job, !split_for_overlap);
         scheduled = true;
      }
      else
      {
         DeferredJob dj;
         dj.kind = DeferredJobKind::PreLightKick;
         dj.context = ctx;
         dj.queued_at = state.presents.load(std::memory_order_relaxed);
         dj.pre = std::move(job);
         dlaa_state.splitting_thread.store(GetCurrentThreadId(), std::memory_order_release);
         scheduled = SUCCEEDED(ctx->FinishCommandList(TRUE, &dj.partial)) && dj.partial;
         dlaa_state.splitting_thread.store(0, std::memory_order_release);
         if (scheduled)
         {
            DLAA::RepairBuffers(ctx, dlaa_state);
            const std::lock_guard lock(state.jobs_mutex);
            state.deferred_jobs.push_back(std::move(dj));
            state.pending_jobs = uint32_t(state.deferred_jobs.size());
         }
      }

      state.prelight_scheduled = scheduled;
      if (!scheduled) { fail_early(); return rec_camera_cut; }

      state.pending_apply.active = true;
      state.pending_apply.split_for_overlap = split_for_overlap;
      state.pending_apply.want_shadows = want_shadows;
      state.pending_apply.want_gi = want_gi;
      state.pending_apply.full_depth_written = full_depth != nullptr;
      state.pending_apply.width = dd.Width;
      state.pending_apply.height = dd.Height;
      state.pending_apply.tex = tex;
      state.pending_apply.constants = c;
      state.pending_apply.depth_srv = inputs[0];
      state.pending_apply.normal_srv = inputs[3];
      state.pending_apply.normal_tex = normal_tex;
      state.pending_apply.gbuf1_tex = gbuf1_tex;
      state.pending_apply.ps_apply = ps_apply;
      state.pending_apply.vs_copy = vs_copy;
      return rec_camera_cut;
   }

   // Phase 2 of DXR Pre-Lighting: inserts D3D11 fence wait on async D3D12 PreLight and composites RT Shadows + RTGI/RTAO!
   inline void EndPreLighting(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceData& device_data, DeviceState& state, AmbientOcclusion::DeviceState& ao_state, DLAA::DeviceState& dlaa_state, bool latched_gi_active = true)
   {
      if (!state.pending_apply.active) return;
      auto ap = std::move(state.pending_apply);
      state.pending_apply.Reset();

      bool wait_ok = true;
      if (ap.split_for_overlap)
      {
         if (ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
         {
            ExecutePreLightWaitImmediate(ctx, state);
         }
         else
         {
            DeferredJob wj;
            wj.kind = DeferredJobKind::PreLightWait;
            wj.context = ctx;
            wj.queued_at = state.presents.load(std::memory_order_relaxed);
            dlaa_state.splitting_thread.store(GetCurrentThreadId(), std::memory_order_release);
            wait_ok = SUCCEEDED(ctx->FinishCommandList(TRUE, &wj.partial)) && wj.partial;
            dlaa_state.splitting_thread.store(0, std::memory_order_release);
            if (wait_ok)
            {
               DLAA::RepairBuffers(ctx, dlaa_state);
               const std::lock_guard lock(state.jobs_mutex);
               state.deferred_jobs.push_back(std::move(wj));
               state.pending_jobs = uint32_t(state.deferred_jobs.size());
            }
         }
      }

      // Only composite Shadows/GI when DXR has confirmed valid output (or immediate just succeeded);
      // on frame 0 / empty TLAS / device-removed, existing raster shadows & AO stay completely intact!
      const bool apply_sh = wait_ok && ap.want_shadows && state.valid_shadows.load(std::memory_order_acquire);
      const bool apply_gi = wait_ok && ap.want_gi && latched_gi_active;
      if (apply_sh || apply_gi)
      {
         DrawStateStack<DrawStateStackType::FullGraphics> gstack;
         gstack.Cache(ctx, device_data.uav_max_count);

         ID3D11ShaderResourceView* srvs[10] = {
            ap.tex->sh_shadow_raw.srv11.Get(),
            ap.tex->sh_gi_raw.srv11.Get(),
            ap.depth_srv.get(),
            ao_state.depth.stencil.get(),
            ap.tex->sh_gi_dir_raw.srv11.Get(),
            ap.normal_srv.get(),
            ap.tex->sh_half_depth.srv11.Get(),
            ap.tex->sh_half_normal.srv11.Get(),
            state.room_key_srv.get(),
            ap.tex->sh_gi_dyn_raw.srv11.Get()
         };
         ID3D11ShaderResourceView* no_srvs10[10] = {};
         ID3D11SamplerState* smps[2] = { state.smp_linear.get(), state.smp_point.get() };
         ID3D11RenderTargetView* rtvs[2] = { ao_state.albedo.rtv.get(), ao_state.ambient.rtv.get() };
         const D3D11_VIEWPORT vp = { 0.f, 0.f, float(ap.width), float(ap.height), 0.f, 1.f };

         ctx->OMSetRenderTargets(2, rtvs, nullptr);
         ctx->OMSetDepthStencilState(state.no_depth.get(), 0);
         ctx->RSSetState(state.no_cull.get());
         ctx->RSSetViewports(1, &vp);
         ctx->IASetInputLayout(nullptr);
         ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
         ctx->VSSetShader(ap.vs_copy.get(), nullptr, 0);
         ctx->PSSetShader(ap.ps_apply.get(), nullptr, 0);
         ctx->PSSetShaderResources(0, 10, srvs);
         ctx->PSSetSamplers(0, 2, smps);

         auto fillBaseApplyParams = [&](float use_sh, float use_gi, float out_params[44]) {
            std::memset(out_params, 0, sizeof(float) * 44);
            out_params[0] = use_sh;
            out_params[1] = use_gi;
            out_params[2] = gi_strength;
            out_params[3] = AmbientOcclusion::strength;
            out_params[4] = split_screen_ab ? 1.f : 0.f;
            out_params[5] = (ap.tex->sh_half_depth.srv11 && ap.tex->sh_half_normal.srv11) ? 1.f : 0.f;
            out_params[6] = state.room_key_srv ? 1.f : 0.f;
            out_params[7] = ap.tex->sh_gi_dyn_raw.srv11 ? 1.f : 0.f;
            std::memcpy(&out_params[8],  &ap.constants.mV2W[0], 16);
            std::memcpy(&out_params[12], &ap.constants.mV2W[4], 16);
            std::memcpy(&out_params[16], &ap.constants.mV2W[8], 16);
            std::memcpy(&out_params[20], ap.constants.vEye, 16);
            out_params[23] = chara_env_blend ? 1.f : -1.f;
            std::memcpy(&out_params[24], ap.constants.mP2W, 64);
            out_params[40] = ap.constants.jitterAndMisc[0];
            out_params[41] = ap.constants.jitterAndMisc[1];
            out_params[42] = float(ap.tex->half_w);
            out_params[43] = float(ap.tex->half_h);
         };

         ID3D11Buffer* acb = state.apply_cb.get();
         ctx->PSSetConstantBuffers(0, 1, &acb);
         // Separate GI and Shadow blend passes so Hybrid RT Shadows never bypasses RTGI's ambientScale rebalance!
         if (apply_gi)
         {
            float apply_params[44];
            fillBaseApplyParams(0.f, 1.f, apply_params);
            ctx->UpdateSubresource(state.apply_cb.get(), 0, nullptr, apply_params, 0, 0);
            ctx->OMSetBlendState(state.blend_gi_only.get(), nullptr, 0xFFFFFFFFu);
            ctx->Draw(4, 0);
         }
         if (apply_sh)
         {
            float apply_params[44];
            fillBaseApplyParams(1.f, 0.f, apply_params);
            ctx->UpdateSubresource(state.apply_cb.get(), 0, nullptr, apply_params, 0, 0);
            ctx->OMSetBlendState(state.blend_shadows_only.get(), nullptr, 0xFFFFFFFFu);
            ctx->Draw(4, 0);
         }
         ctx->PSSetShaderResources(0, 10, no_srvs10);
         ctx->OMSetRenderTargets(0, nullptr, nullptr);

         // Build character-only depth-aware dilated RTGI/Dir field (480x270) for forward character blouses, Reflector cloth, and hair
         state.chara_gi_valid = false;
         if (apply_gi && chara_env_blend && ap.tex->sh_half_depth.srv11 && ap.tex->sh_half_normal.srv11 && EnsureCharaGITargets(dev11, state))
         {
            const com_ptr<ID3D11PixelShader> ps_seed = FindPixelShader(device_data, CompileTimeStringHash("BR CharaGI Seed"));
            const com_ptr<ID3D11PixelShader> ps_dilate = FindPixelShader(device_data, CompileTimeStringHash("BR CharaGI Dilate"));
            const com_ptr<ID3D11PixelShader> ps_smooth = FindPixelShader(device_data, CompileTimeStringHash("BR CharaGI Smooth"));
            if (ps_seed && ps_dilate && ps_smooth)
            {
               const D3D11_VIEWPORT cvp = { 0.f, 0.f, float(DeviceState::kCharaGIW), float(DeviceState::kCharaGIH), 0.f, 1.f };
               ctx->RSSetViewports(1, &cvp);
               ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
               ID3D11Buffer* ccb = state.chara_gi_cb.get();
               ctx->PSSetConstantBuffers(0, 1, &ccb);

               // Pass 0: Seed from half-res DXR GI/Dir using strictly isChara pixels (tHalfNormal.z >= 0.5)
               ID3D11RenderTargetView* seed_rtvs[2] = { state.chara_gi[0].rtv.get(), state.chara_dir[0].rtv.get() };
               ID3D11ShaderResourceView* seed_srvs[4] = {
                  ap.tex->sh_gi_raw.srv11.Get(),
                  ap.tex->sh_gi_dir_raw.srv11.Get(),
                  ap.tex->sh_half_depth.srv11.Get(),
                  ap.tex->sh_half_normal.srv11.Get()
               };
               const float seed_p[4] = { float(ap.tex->half_w), float(ap.tex->half_h), float(DeviceState::kCharaGIW), float(DeviceState::kCharaGIH) };
               ctx->UpdateSubresource(ccb, 0, nullptr, seed_p, 0, 0);
               ctx->OMSetRenderTargets(2, seed_rtvs, nullptr);
               ctx->PSSetShader(ps_seed.get(), nullptr, 0);
               ctx->PSSetShaderResources(0, 4, seed_srvs);
               ctx->Draw(4, 0);
               ctx->PSSetShaderResources(0, 4, no_srvs10);

               // Passes 1..6: Contiguous power-of-2 wavefront dilate (1, 2, 4, 8, 16, 32 -> covers +/-504 4K px = full close-up blouses/hair!)
               ctx->PSSetShader(ps_dilate.get(), nullptr, 0);
               int src = 0;
               static constexpr int kDilSteps[6] = { 1, 2, 4, 8, 16, 32 };
               for (int p = 0; p < 6; p++)
               {
                  const int dst = 1 - src;
                  ID3D11RenderTargetView* d_rtvs[2] = { state.chara_gi[dst].rtv.get(), state.chara_dir[dst].rtv.get() };
                  ID3D11ShaderResourceView* d_srvs[2] = { state.chara_gi[src].srv.get(), state.chara_dir[src].srv.get() };
                  const float dil_p[4] = { float(kDilSteps[p]), float(DeviceState::kCharaGIW - 1u), float(DeviceState::kCharaGIH - 1u), float(p) };
                  ctx->UpdateSubresource(ccb, 0, nullptr, dil_p, 0, 0);
                  ctx->OMSetRenderTargets(2, d_rtvs, nullptr);
                  ctx->PSSetShaderResources(0, 2, d_srvs);
                  ctx->Draw(4, 0);
                  ctx->PSSetShaderResources(0, 2, no_srvs10);
                  src = dst;
               }
               // Passes 6..7: 2 depth-aware spatial smooth passes (2, 1 -> silky-smooth irradiance, 8 total passes instead of 11!)
               ctx->PSSetShader(ps_smooth.get(), nullptr, 0);
               static constexpr int kSmSteps[2] = { 2, 1 };
               for (int p = 0; p < 2; p++)
               {
                  const int dst = 1 - src;
                  ID3D11RenderTargetView* d_rtvs[2] = { state.chara_gi[dst].rtv.get(), state.chara_dir[dst].rtv.get() };
                  ID3D11ShaderResourceView* d_srvs[2] = { state.chara_gi[src].srv.get(), state.chara_dir[src].srv.get() };
                  const float sm_p[4] = { float(kSmSteps[p]), float(DeviceState::kCharaGIW - 1u), float(DeviceState::kCharaGIH - 1u), float(p) };
                  ctx->UpdateSubresource(ccb, 0, nullptr, sm_p, 0, 0);
                  ctx->OMSetRenderTargets(2, d_rtvs, nullptr);
                  ctx->PSSetShaderResources(0, 2, d_srvs);
                  ctx->Draw(4, 0);
                  ctx->PSSetShaderResources(0, 2, no_srvs10);
                  src = dst;
               }
               ctx->OMSetRenderTargets(0, nullptr, nullptr);
               state.chara_gi_slot = src;
               state.chara_gi_valid = true;
            }
         }
         gstack.Restore(ctx);
      }

#if DEVELOPMENT
      if (wait_ok && FrameSnapshot::IsRecording())
      {
         {
            const std::lock_guard lock(state.exec_mutex);
            state.snap_constants = ap.constants;
            state.snap_skin_verts = state.skin_so_verts;
            state.snap_hair_verts = 0;
         }
         if (ap.full_depth_written) // Not if the snapshot started after the pack: it would be the depth of another frame
            FrameSnapshot::SaveTexture2D(dev11, ctx, ap.tex->sh_depth.tex11.Get(), "dxr_depth");
         FrameSnapshot::SaveTexture2D(dev11, ctx, ap.tex->sh_half_depth.tex11.Get(), "dxr_half_depth");
         FrameSnapshot::SaveTexture2D(dev11, ctx, ap.tex->sh_half_normal.tex11.Get(), "dxr_half_normal");
         if (ap.normal_tex) FrameSnapshot::SaveTexture2D(dev11, ctx, ap.normal_tex.get(), "dxr_normal");
         if (ap.gbuf1_tex) FrameSnapshot::SaveTexture2D(dev11, ctx, ap.gbuf1_tex.get(), "dxr_gbuf1");
         if (state.skin_so_verts >= 3)
            FrameSnapshot::SaveTexture2D(dev11, ctx, ap.tex->sh_skin_clip.tex11.Get(), "dxr_skin_clip");
         if (ap.want_shadows)
            FrameSnapshot::SaveTexture2D(dev11, ctx, ap.tex->sh_shadow_raw.tex11.Get(), "dxr_shadow");
         if (ap.want_gi)
         {
            FrameSnapshot::SaveTexture2D(dev11, ctx, ap.tex->sh_gi_raw.tex11.Get(), "dxr_gi");
            FrameSnapshot::SaveTexture2D(dev11, ctx, ap.tex->sh_gi_dir_raw.tex11.Get(), "dxr_gi_dir");
            FrameSnapshot::SaveTexture2D(dev11, ctx, ap.tex->sh_gi_meta[state.exec_hist_idx & 1u].tex11.Get(), "dxr_gi_meta");
         }
      }
#endif
   }

   // Convenience single-call wrapper (backwards-compatible when Contact Shadows runs before PreLight)
   inline void OnPreLighting(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceData& device_data, DeviceState& state, AmbientOcclusion::DeviceState& ao_state, DLAA::DeviceState& dlaa_state, float jitter_x, float jitter_y)
   {
      BeginPreLighting(dev11, ctx, device_data, state, ao_state, dlaa_state, jitter_x, jitter_y, false);
      EndPreLighting(dev11, ctx, device_data, state, ao_state, dlaa_state);
   }

   // Called at ds-cllrr (0x9270319C) right after objectriver_gb wrote water depth/normals/f0 into the unified GBuffer:
   // updates half-res sh_half_depth and sh_half_normal via ONE merged quad-pack dispatch (the full-res sh_depth of a snapshot
   // stays pre-water) so DXR Reflections at rlr traces crisp 360-degree reflections across water!
   inline void OnWaterGBuffer(ID3D11DeviceContext* ctx, DeviceData& device_data, DeviceState& state, AmbientOcclusion::DeviceState& ao_state)
   {
      if (!state.seen_water_gb_this_frame) return;
      if (!state.prelight_scheduled || !state.frame_want_refl || state.refl_done_this_frame || state.water_gbuf_copied_this_frame) return;
      const std::shared_ptr<SharedTextureSet> tex = GetActiveTextures(state);
      if (!tex || !tex->sh_half_depth.uav11 || !tex->sh_half_normal.uav11) return;

      com_ptr<ID3D11ComputeShader> cs_pack_ds = FindComputeShader(device_data, CompileTimeStringHash("BR DXR Pack DepthStencil"));
      if (!cs_pack_ds) return;

      // ds-cllrr binds t6=sDepth, t8=sGBuf1, t9=sGBuf2 (unified post-water full-res GBuffer)
      com_ptr<ID3D11ShaderResourceView> wsrvs[4];
      ctx->PSGetShaderResources(6, 4, &wsrvs[0]);
      if (!wsrvs[0] || !wsrvs[3]) return;

      com_ptr<ID3D11Resource> depth_res;
      wsrvs[0]->GetResource(&depth_res);
      com_ptr<ID3D11Texture2D> depth_tex;
      if (!depth_res || FAILED(depth_res->QueryInterface(&depth_tex))) return;
      D3D11_TEXTURE2D_DESC dd = {};
      depth_tex->GetDesc(&dd);
      if (dd.Width != tex->full_w || dd.Height != tex->full_h) return;

      DrawStateStack<DrawStateStackType::Compute> cstack;
      cstack.Cache(ctx, device_data.uav_max_count);
      PackHalfResInputs(ctx, state, cs_pack_ds.get(), *tex, wsrvs[0].get(), ao_state.depth.stencil.get(), wsrvs[3].get(), wsrvs[2].get(), wsrvs[1].get());
      cstack.Restore(ctx);
      state.water_gbuf_copied_this_frame = true;

      // Capture live atmospheric extinction rate (fog.x * lum(Scat[0])) from ds-cllrr cb0 (c14=fog, c15=Scat[0])
      // so off-screen water reflection rays attenuate distant horizon terrain cleanly instead of stamping dark un-fogged blobs.
      com_ptr<ID3D11Buffer> wcb0;
      ctx->PSGetConstantBuffers(0, 1, &wcb0);
      if (wcb0)
      {
         float wcb[64] = {};
         if (ConstantWatch::Get(wcb0.get(), sizeof(wcb), wcb))
         {
            const float fog_x = wcb[56];
            const float scat_lum = wcb[60] * 0.2126f + wcb[61] * 0.7152f + wcb[62] * 0.0722f;
            if (std::isfinite(fog_x) && std::isfinite(scat_lum) && fog_x > 0.f && scat_lum < 0.f)
               state.water_fog_ext_rate = std::clamp(fog_x * scat_lum, -0.02f, 0.f);
         }
      }
   }

   // Whether OnReflections() is going to replace the game's trace pass in this frame. For passes that only prepare that
   inline bool WillReplaceReflections(const DeviceState& state)
   {
      return rt_reflections && !split_screen_ab && state.frame_want_refl && state.prelight_scheduled && !state.refl_done_this_frame &&
         IsReady(state) && state.valid_refl.load(std::memory_order_acquire);
   }

   // Called at rlr (0x30BF4818): captures newly lit sceneColor, runs DXR RT Reflections split, and writes into rlr RT!
   inline bool OnReflections(ID3D11Device* dev11, ID3D11DeviceContext* ctx, DeviceData& device_data, DeviceState& state, DLAA::DeviceState& dlaa_state, std::function<void()>* original_draw = nullptr)
   {
      if (!state.prelight_scheduled || state.refl_done_this_frame) return false;
      if (!IsReady(state)) return false;

      const std::shared_ptr<SharedTextureSet> tex = GetActiveTextures(state);
      if (!tex || !tex->sh_scene.tex11) return false;

      com_ptr<ID3D11ShaderResourceView> scene_srv;
      ctx->PSGetShaderResources(1, 1, &scene_srv);
      if (!scene_srv) return false;
      com_ptr<ID3D11Resource> scene_res;
      scene_srv->GetResource(&scene_res);

      // When RT Reflections is off but RTGI is on (and OnPostVfxScene hasn't run yet), downsample lit scene into half-res sh_prev_scene
      if (!state.frame_want_refl)
      {
         state.last_refl_record_frame = state.frame_index;
         if (state.frame_want_gi && !state.post_vfx_copied_prev_frame)
         {
            DrawStateStack<DrawStateStackType::Compute> cstack;
            cstack.Cache(ctx, device_data.uav_max_count);
            if (DownsampleToPrevScene(ctx, state, *tex, scene_srv.get()))
               state.refl_done_this_frame = true;
            cstack.Restore(ctx);
         }
         return false;
      }

      com_ptr<ID3D11RenderTargetView> rlr_rtv;
      ctx->OMGetRenderTargets(1, &rlr_rtv, nullptr);
      if (!rlr_rtv) return false;

      UINT rlr_w = tex->half_w, rlr_h = tex->half_h;
      {
         com_ptr<ID3D11Resource> rlr_res;
         rlr_rtv->GetResource(&rlr_res);
         com_ptr<ID3D11Texture2D> rlr_tex;
         if (rlr_res && SUCCEEDED(rlr_res->QueryInterface(&rlr_tex)))
         {
            D3D11_TEXTURE2D_DESC rd = {};
            rlr_tex->GetDesc(&rd);
            if (rd.Width > 0 && rd.Height > 0) { rlr_w = rd.Width; rlr_h = rd.Height; }
         }
      }

      com_ptr<ID3D11PixelShader> ps_apply_refl = FindPixelShader(device_data, CompileTimeStringHash("BR DXR Apply Refl"));
      com_ptr<ID3D11VertexShader> vs_copy;
      {
         const std::shared_lock lock(s_mutex_shader_objects);
         if (auto it = device_data.native_vertex_shaders.find(CompileTimeStringHash("Copy VS")); it != device_data.native_vertex_shaders.end())
            vs_copy = it->second;
      }
      if (!ps_apply_refl || !vs_copy) return false;

      DrawStateStack<DrawStateStackType::FullGraphics> gstack;
      DrawStateStack<DrawStateStackType::Compute> cstack;
      gstack.Cache(ctx, device_data.uav_max_count);
      cstack.Cache(ctx, device_data.uav_max_count);
      GpuProfiler::MarkD3D11(ctx, GpuProfiler::M11_DxrReflPackStart);
      ctx->OMSetRenderTargets(0, nullptr, nullptr);
      if (!SafeCopyTexture(ctx, tex->sh_scene, scene_res.get()))
      {
         gstack.Restore(ctx);
         cstack.Restore(ctx);
         return false;
      }

      // Fallback half-res sh_prev_scene populate ONLY if OnPostVfxScene didn't run on the previous frame (0 cost on steady frames!)
      if (state.frame_want_gi && !state.post_vfx_copied_prev_frame)
         DownsampleToPrevScene(ctx, state, *tex, scene_srv.get());

      // The hair that DLAA captured goes into hair_so_buf right before PackSkin, next to the draws that were captured there directly
      FlushSharedSO(ctx, state.shared_hair_so_slices, state.hair_so_buf.get());

      uint32_t packed_hair_verts = 0;
      if (state.hair_so_verts >= 3 && state.hair_so_srv)
      {
         com_ptr<ID3D11ComputeShader> cs_pack_skin = FindComputeShader(device_data, CompileTimeStringHash("BR DXR Pack Skin"));
         if (cs_pack_skin)
         {
            const UINT hp[4] = { state.hair_so_verts, 0, 0, 0 };
            ctx->UpdateSubresource(state.pack_cb.get(), 0, nullptr, hp, 0, 0);
            ID3D11Buffer* pcb = state.pack_cb.get();
            ID3D11ShaderResourceView* hsrv = state.hair_so_srv.get();
            ID3D11UnorderedAccessView* huav = tex->sh_hair_clip.uav11.Get();
            ID3D11ShaderResourceView* no_srv = nullptr;
            ID3D11UnorderedAccessView* no_uav = nullptr;
            ctx->CSSetConstantBuffers(0, 1, &pcb);
            ctx->CSSetShaderResources(0, 1, &hsrv);
            ctx->CSSetUnorderedAccessViews(0, 1, &huav, nullptr);
            ctx->CSSetShader(cs_pack_skin.get(), nullptr, 0);
            ctx->Dispatch((state.hair_so_verts + 63) / 64, 1, 1);
            ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
            ctx->CSSetShaderResources(0, 1, &no_srv);
            packed_hair_verts = state.hair_so_verts;
         }
      }
      state.refl_done_this_frame = true;
      state.last_refl_record_frame = state.frame_index;

      ReflJob job;
      job.tex = tex;
      job.constants = state.frame_constants;
      job.skin_submeshes.swap(state.recorded_skin_submeshes);
      job.hair_submeshes.swap(state.recorded_hair_submeshes);
      job.hair_verts = packed_hair_verts;
      job.hair_topo_hash = state.hair_topo_hash;
      job.frame_index = state.frame_index;
      job.water_fog_ext_rate = state.water_fog_ext_rate;

      bool scheduled = false;
      if (ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
      {
         ExecuteReflImmediate(ctx, state, job);
         ctx->Flush();
         scheduled = state.valid_refl.load(std::memory_order_acquire);
      }
      else
      {
         DeferredJob dj;
         dj.kind = DeferredJobKind::Refl;
         dj.context = ctx;
         dj.queued_at = state.presents.load(std::memory_order_relaxed);
         dj.refl = std::move(job);
         dlaa_state.splitting_thread.store(GetCurrentThreadId(), std::memory_order_release);
         scheduled = SUCCEEDED(ctx->FinishCommandList(TRUE, &dj.partial)) && dj.partial;
         dlaa_state.splitting_thread.store(0, std::memory_order_release);
         if (scheduled)
         {
            DLAA::RepairBuffers(ctx, dlaa_state);
            const std::lock_guard lock(state.jobs_mutex);
            state.deferred_jobs.push_back(std::move(dj));
            state.pending_jobs = uint32_t(state.deferred_jobs.size());
         }
      }

      // Replace game SSR once DXR Reflections has produced valid output (falls back cleanly to SSR on frame 0 or empty TLAS)
      const bool replace_ssr = scheduled && (ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE || state.valid_refl.load(std::memory_order_acquire));
      if (replace_ssr)
      {
         // In Split-Screen A/B mode, draw vanilla SSR first so the left half stays untouched vanilla SSR!
         if (split_screen_ab && original_draw)
         {
            gstack.Restore(ctx);
            cstack.Restore(ctx);
            (*original_draw)();
         }
         const float hdr_refl_ceiling = (cb_luma_global_settings.DisplayMode == DisplayModeType::HDR && cb_luma_global_settings.GameSettings.HDRHighlights > 0.f) ? 3.5f : 0.45f;
         float refl_params[44] = { 1.f / float((std::max)(rlr_w, 1u)), 1.f / float((std::max)(rlr_h, 1u)), refl_strength, split_screen_ab ? 1.f : 0.f, hdr_refl_ceiling };
         ctx->UpdateSubresource(state.apply_cb.get(), 0, nullptr, refl_params, 0, 0);
         ID3D11Buffer* acb = state.apply_cb.get();
         ID3D11RenderTargetView* rt = rlr_rtv.get();
         ID3D11ShaderResourceView* srv = tex->sh_refl_raw.srv11.Get();
         ID3D11ShaderResourceView* null_srv = nullptr;
         ID3D11SamplerState* smps[2] = { state.smp_linear.get(), state.smp_point.get() };
         const D3D11_VIEWPORT vp = { 0.f, 0.f, float(rlr_w), float(rlr_h), 0.f, 1.f };

         ctx->OMSetRenderTargets(1, &rt, nullptr);
         ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
         ctx->OMSetDepthStencilState(state.no_depth.get(), 0);
         ctx->RSSetState(state.no_cull.get());
         ctx->RSSetViewports(1, &vp);
         ctx->IASetInputLayout(nullptr);
         ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
         ctx->VSSetShader(vs_copy.get(), nullptr, 0);
         ctx->PSSetShader(ps_apply_refl.get(), nullptr, 0);
         ctx->PSSetConstantBuffers(0, 1, &acb);
         ctx->PSSetShaderResources(0, 1, &srv);
         ctx->PSSetSamplers(0, 2, smps);
         ctx->Draw(4, 0);
         ctx->PSSetShaderResources(0, 1, &null_srv);
      }

#if DEVELOPMENT
      if (scheduled && FrameSnapshot::IsRecording())
      {
         {
            const std::lock_guard lock(state.exec_mutex);
            state.snap_hair_verts = packed_hair_verts;
         }
         FrameSnapshot::SaveTexture2D(dev11, ctx, tex->sh_scene.tex11.Get(), "dxr_scene");
         FrameSnapshot::SaveTexture2D(dev11, ctx, tex->sh_refl_raw.tex11.Get(), "dxr_refl");
         if (packed_hair_verts >= 3)
            FrameSnapshot::SaveTexture2D(dev11, ctx, tex->sh_hair_clip.tex11.Get(), "dxr_hair_clip");
      }
#endif

      gstack.Restore(ctx);
      cstack.Restore(ctx);
      return replace_ssr;
   }

#if DEVELOPMENT
   // Called from FrameSnapshot::Write() to export compact dxr_scene.bin + dxr_stats.json for offline GPU replay!
   inline void WriteSnapshotExtras(const std::filesystem::path& folder, DeviceState& state)
   {
      if (!AnyEnabled() || !IsReady(state)) return;
      uint32_t mask_counts[4] = {};
      bool exported_scene = false;
      DXR::ConstantsCPU snap_cb = {};
      uint32_t snap_skin = 0, snap_hair = 0, room_sz = 0;
      {
         const std::lock_guard lock(state.exec_mutex);
         snap_cb = state.snap_constants;
         snap_skin = state.snap_skin_verts;
         snap_hair = state.snap_hair_verts;
         room_sz = uint32_t(GlobalScene().room_cache.size());
         exported_scene = GlobalScene().ExportSceneBinary(folder / "dxr_scene.bin", snap_cb, snap_skin, snap_hair, mask_counts);
      }
      auto& cs = CameraTools::Get();
      float cam_eye[3] = {}, cam_look[3] = {}, extra_elev = 0.f;
      {
         const std::lock_guard lock(cs.mutex);
         std::memcpy(cam_eye, cs.game_eye, 12);
         std::memcpy(cam_look, cs.game_look, 12);
         extra_elev = cs.orbit.extra_elev_rad;
      }
      const auto& sc = GlobalScene();
      std::ofstream js(folder / "dxr_stats.json");
      if (js)
      {
         js << "{\n"
            << "  \"exported_scene_bin\": " << (exported_scene ? "true" : "false") << ",\n"
            << "  \"rt_shadows\": " << (rt_shadows ? "true" : "false") << ",\n"
            << "  \"rt_gi\": " << (rt_gi ? "true" : "false") << ",\n"
            << "  \"rt_reflections\": " << (rt_reflections ? "true" : "false") << ",\n"
            << "  \"valid_shadows\": " << (state.valid_shadows.load() ? "true" : "false") << ",\n"
            << "  \"valid_gi\": " << (state.valid_gi.load() ? "true" : "false") << ",\n"
            << "  \"valid_refl\": " << (state.valid_refl.load() ? "true" : "false") << ",\n"
            << "  \"static_blas\": " << sc.stat_static_blas.load() << ",\n"
            << "  \"missing_blas\": " << sc.stat_missing_blas.load() << ",\n"
            << "  \"tlas_instances\": " << sc.stat_tlas_instances.load() << ",\n"
            << "  \"room_cache_size\": " << room_sz << ",\n"
            << "  \"mask_counts\": { \"m0\": " << mask_counts[0] << ", \"m1\": " << mask_counts[1] << ", \"m2\": " << mask_counts[2] << ", \"m3\": " << mask_counts[3] << " },\n"
            << "  \"skin_verts\": " << snap_skin << ",\n"
            << "  \"hair_verts\": " << snap_hair << ",\n"
            << "  \"so_overflows\": " << state.stat_so_overflows.load() << ",\n"
            << "  \"so_budgeted_draws\": " << state.stat_so_budgeted.load() << ",\n"
            << "  \"so_left_out_characters\": " << state.stat_so_left_out.load() << ",\n"
            << "  \"so_oversized_draws\": " << state.stat_so_oversized.load() << ",\n"
            << "  \"hair_so_shared_draws\": " << state.stat_hair_so_shared.load() << ",\n"
            << "  \"hair_so_early\": { \"draws\": " << DLAA::early_draws.load() << ", \"verts\": " << DLAA::early_vertices.load() << " },\n"
            << "  \"hair_so_reused_by_dlaa\": { \"draws\": " << DLAA::reused_draws.load() << ", \"verts\": " << DLAA::reused_vertices.load() << " },\n"
            << "  \"cutout_instances\": " << sc.stat_cutout_inst.load() << ",\n"
            << "  \"cutout_textures\": " << sc.stat_cutout_tex.load() << ",\n"
            << "  \"instances_without_t0\": " << sc.stat_inst_no_handle.load() << ",\n"
            << "  \"instances_without_bindless\": " << sc.stat_inst_no_tex.load() << ",\n"
            << "  \"instances_default_albedo\": " << sc.stat_inst_no_albedo.load() << ",\n"
            << "  \"tex_rejects\": " << state.stat_tex_rejects.load() << ",\n"
            << "  \"tex_reject_reason\": " << state.stat_tex_reject_reason.load() << ",\n"
            << "  \"refl_cpu_us\": " << state.stat_refl_cpu_us.load() << ",\n"
            << "  \"prelight_cpu\": {";
         auto& timers = state.prelight_timers;
         const char* separator = " ";
         for (const auto& [name, timer] : std::initializer_list<std::pair<const char*, DeviceState::CpuTimer*>>{ { "flush_us", &timers.flush }, { "alloc_wait_us", &timers.alloc_wait }, { "blas_us", &timers.blas }, { "tlas_us", &timers.tlas }, { "record_us", &timers.record }, { "exec_us", &timers.exec }, { "total_us", &timers.total } })
         {
            js << std::exchange(separator, ", ") << "\"" << name << "\": { \"avg\": " << timer->Average() << ", \"max\": " << timer->max.exchange(0, std::memory_order_relaxed) << " }";
         }
         js << " },\n"
            << "  \"captured_buffers\": " << sc.stat_captured_buffers.load() << ",\n"
            << "  \"captured_textures\": " << sc.stat_captured_textures.load() << ",\n"
            << "  \"bindless_textures\": " << sc.stat_bindless_tex.load() << ",\n"
            << "  \"tri_attrs\": " << sc.stat_tri_attrs.load() << ",\n"
            << "  \"gpu_readbacks\": " << sc.stat_gpu_readbacks.load() << ",\n"
            << "  \"tex_readbacks\": " << sc.stat_tex_readbacks.load() << ",\n"
            << "  \"sun_dir\": [" << snap_cb.litDir0[0] << ", " << snap_cb.litDir0[1] << ", " << snap_cb.litDir0[2] << "],\n"
            << "  \"eye_pos\": [" << snap_cb.vEye[0] << ", " << snap_cb.vEye[1] << ", " << snap_cb.vEye[2] << "],\n"
            << "  \"camera\": {\n"
            << "    \"eye\": [" << cam_eye[0] << ", " << cam_eye[1] << ", " << cam_eye[2] << "],\n"
            << "    \"look\": [" << cam_look[0] << ", " << cam_look[1] << ", " << cam_look[2] << "],\n"
            << "    \"extra_elev_rad\": " << extra_elev << ",\n"
            << "    \"unlock_low_angles\": " << (CameraTools::unlock_low_angles ? "true" : "false") << ",\n"
            << "    \"zoom_scale\": " << CameraTools::zoom_scale << "\n"
            << "  }\n"
            << "}\n";
      }
   }
#endif

   // Captures the finished linear HDR scene (after all glowing crystals, fragments, flowers, magic spells, and VFX)
   // via 2x2 box-downsample into half-res R11G11B10_FLOAT sh_prev_scene
   // right after DLAA::scene_hash (0xCC650FC9), AFTER both PreLight & Reflections have run.
   inline void OnPostVfxScene(ID3D11DeviceContext* ctx, DeviceState& state)
   {
      if (!state.prelight_scheduled || state.post_vfx_copied_this_frame) return;
      const std::shared_ptr<SharedTextureSet> tex = GetActiveTextures(state);
      if (!tex) return;

      if (state.frame_want_gi && tex->sh_prev_scene.uav11 && state.cs_downsample_scene)
      {
         com_ptr<ID3D11RenderTargetView> saved_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         com_ptr<ID3D11DepthStencilView> saved_dsv;
         ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &saved_rtvs[0], &saved_dsv);
         if (saved_rtvs[0])
         {
            com_ptr<ID3D11Resource> res;
            saved_rtvs[0]->GetResource(&res);
            com_ptr<ID3D11Texture2D> src_tex;
            if (res && SUCCEEDED(res->QueryInterface(&src_tex)))
            {
               D3D11_TEXTURE2D_DESC td = {};
               src_tex->GetDesc(&td);
               if (RenderScale::IsActive() && RenderScale::IsOutput(td)) // The pass enlarged the scene. This needs it as it was
               {
                  com_ptr<ID3D11ShaderResourceView> small_srv;
                  ctx->PSGetShaderResources(0, 1, &small_srv);
                  com_ptr<ID3D11Resource> small_res;
                  if (small_srv) small_srv->GetResource(&small_res);
                  com_ptr<ID3D11Texture2D> small_tex;
                  if (small_res && SUCCEEDED(small_res->QueryInterface(&small_tex)))
                  {
                     res = small_res;
                     small_tex->GetDesc(&td);
                  }
               }
               if (td.Width == tex->full_w && td.Height == tex->full_h && td.SampleDesc.Count == 1 && (td.BindFlags & D3D11_BIND_SHADER_RESOURCE))
               {
                  com_ptr<ID3D11Device> dev11;
                  ctx->GetDevice(&dev11);
                  D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
                  svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                  svd.Texture2D.MipLevels = 1;
                  if (td.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) svd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                  else if (td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) svd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                  else if (td.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) svd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                  else svd.Format = td.Format;

                  com_ptr<ID3D11ShaderResourceView> scene_srv;
                  if (dev11 && SUCCEEDED(dev11->CreateShaderResourceView(res.get(), &svd, &scene_srv)))
                  {
                     com_ptr<ID3D11ComputeShader> prev_cs;
                     com_ptr<ID3D11Buffer> prev_cb;
                     com_ptr<ID3D11ShaderResourceView> prev_srv;
                     com_ptr<ID3D11UnorderedAccessView> prev_uav;
                     ctx->CSGetShader(&prev_cs, nullptr, nullptr);
                     ctx->CSGetConstantBuffers(0, 1, &prev_cb);
                     ctx->CSGetShaderResources(0, 1, &prev_srv);
                     ctx->CSGetUnorderedAccessViews(0, 1, &prev_uav);

                     // Unbind RTVs before binding res as CS SRV (eliminates D3D11 RTV/SRV read-write hazard!)
                     ctx->OMSetRenderTargets(0, nullptr, nullptr);
                     DownsampleToPrevScene(ctx, state, *tex, scene_srv.get());

                     ID3D11Buffer* cb_raw = prev_cb.get();
                     ID3D11ShaderResourceView* srv_raw = prev_srv.get();
                     ID3D11UnorderedAccessView* uav_raw = prev_uav.get();
                     ctx->CSSetShader(prev_cs.get(), nullptr, 0);
                     ctx->CSSetConstantBuffers(0, 1, &cb_raw);
                     ctx->CSSetShaderResources(0, 1, &srv_raw);
                     ctx->CSSetUnorderedAccessViews(0, 1, &uav_raw, nullptr);

                     ID3D11RenderTargetView* rtv_ptrs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
                     for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) rtv_ptrs[i] = saved_rtvs[i].get();
                     ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv_ptrs, saved_dsv.get());
                  }
               }
            }
         }
      }
      state.post_vfx_copied_this_frame = true;
   }

   // Hooks ReShade execute_secondary_command_list (BOTH finish & execute), running BEFORE DLAA!
   // Drains ALL matching jobs for target_list in strict FIFO order (PreLightKick -> PreLightWait -> Refl)!
   inline void OnExecuteSecondaryCommandList(reshade::api::command_list* cmd_list, reshade::api::command_list* secondary_cmd_list, DeviceData& device_data, DeviceState& state, DLAA::DeviceState& dlaa_state)
   {
      if (state.pending_jobs.load(std::memory_order_acquire) == 0) return;

      com_ptr<ID3D11DeviceContext> ctx;
      if (SUCCEEDED(reinterpret_cast<ID3D11DeviceChild*>(cmd_list->get_native())->QueryInterface(&ctx)))
      {
         ID3D11CommandList* const target_list = reinterpret_cast<ID3D11CommandList*>(secondary_cmd_list->get_native());
         std::vector<DeferredJob> run_jobs;
         {
            const std::lock_guard lock(state.jobs_mutex);
            for (auto it = state.deferred_jobs.begin(); it != state.deferred_jobs.end();)
            {
               if (it->remainder.get() == target_list)
               {
                  run_jobs.push_back(std::move(*it));
                  it = state.deferred_jobs.erase(it);
               }
               else
               {
                  ++it;
               }
            }
            state.pending_jobs = uint32_t(state.deferred_jobs.size());
         }

         for (auto& j : run_jobs)
         {
            if (j.kind == DeferredJobKind::PreLightKick)
            {
               if (j.partial) ctx->ExecuteCommandList(j.partial.get(), TRUE);
               GpuProfiler::MarkD3D11(ctx.get(), GpuProfiler::M11_AfterGBuffer);
               ExecutePreLightKickImmediate(ctx.get(), state, j.pre, j.pre.wait_immediately);
               if (j.pre.wait_immediately)
                  GpuProfiler::MarkD3D11(ctx.get(), GpuProfiler::M11_AfterDxrPreLight);
            }
            else if (j.kind == DeferredJobKind::PreLightWait)
            {
               if (j.partial) ctx->ExecuteCommandList(j.partial.get(), TRUE);
               ExecutePreLightWaitImmediate(ctx.get(), state);
               GpuProfiler::MarkD3D11(ctx.get(), GpuProfiler::M11_AfterDxrPreLight);
            }
            else if (j.kind == DeferredJobKind::Refl)
            {
               if (j.partial) ctx->ExecuteCommandList(j.partial.get(), TRUE);
               GpuProfiler::MarkD3D11(ctx.get(), GpuProfiler::M11_AfterLighting);
               ExecuteReflImmediate(ctx.get(), state, j.refl);
               GpuProfiler::MarkD3D11(ctx.get(), GpuProfiler::M11_AfterDxrRefl);
               ctx->Flush(); // After the mark. Otherwise that is submitted with the rest of the frame, and the time until the CPU gets there counts as reflections
            }
         }
      }
      else
      {
         if (dlaa_state.splitting_thread.load(std::memory_order_acquire) == GetCurrentThreadId()) return;
         ID3D11DeviceContext* const def_ctx = reinterpret_cast<ID3D11DeviceContext*>(secondary_cmd_list->get_native());
         ID3D11CommandList* const rem_list = reinterpret_cast<ID3D11CommandList*>(cmd_list->get_native());
         const std::lock_guard lock(state.jobs_mutex);
         for (auto& j : state.deferred_jobs)
            if (j.context == def_ctx && !j.remainder) j.remainder = rem_list;
      }
   }

   // Drops the lists that wait for the game to execute the rest of their frame, see "DLAA::ClearPendingJobs()". From any thread. True if there were any
   inline bool ClearPendingJobs(DeviceState& state)
   {
      std::vector<DeferredJob> dropped; // Released after the lock
      const std::lock_guard lock(state.jobs_mutex);
      dropped.swap(state.deferred_jobs);
      state.pending_jobs = 0;
      return !dropped.empty();
   }

   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      const bool had_scene = state.prelight_done_this_frame;
      state.crowd.EndFrame(state.frame_constants.vEye, DXR::Scene::kMaxSkinVertices, DXR::Scene::kMaxHairVertices);
      state.stat_so_left_out = state.crowd.left_out;
      state.recorded_instances.clear();
      state.recorded_skin_submeshes.clear();
      state.recorded_hair_submeshes.clear();
      state.recorded_dedup.clear();
      state.shared_so_slices.clear();
      state.shared_hair_so_slices.clear();
      state.pending_apply.Reset();
      state.skin_so_verts = 0;
      state.hair_so_verts = 0;
      state.skin_topo_hash = 14695981039346656037ull;
      state.hair_topo_hash = 14695981039346656037ull;
      state.prelight_done_this_frame = false;
      state.prelight_scheduled = false;
      state.seen_water_gb_this_frame = false;
      state.water_gbuf_copied_this_frame = false;
      state.water_fog_ext_rate = 0.f;
      state.refl_done_this_frame = false;
      state.chara_gi_valid = false;
      if (had_scene)
      {
         state.post_vfx_copied_prev_frame = state.post_vfx_copied_this_frame;
         state.frame_index++;
      }
      state.post_vfx_copied_this_frame = false;

      CheckDxrEnableTransition(state);

      // Purge destroyed buffer/texture addresses from capture sets so reused D3D11 handles after scene switches are captured immediately!
      std::vector<uintptr_t> dead;
      GlobalScene().DrainDestroyedForRecorder(dead);
      if (!dead.empty())
      {
         const std::lock_guard lock(state.gpu_cap_mutex);
         for (uintptr_t h : dead)
         {
            state.queued_gpu_captures.erase(h);
            state.queued_tex_captures.erase(h);
         }
      }
   }

   inline void OnPresent(ID3D11Device* dev11, DeviceState& state)
   {
      const uint32_t now = ++state.presents;
      CheckDxrEnableTransition(state);
      FinishAsyncInit(dev11, state);
      StartAsyncInit(dev11, state); // On the first present with a DXR option on: usually the first of all, long before the first 3D scene, or once the user turns one on
      if (state.dev.failed && state.pipelines_loaded && !init_failed) FailInit(state); // The D3D12 device was lost after it had worked
#if DEVELOPMENT
      // F8 toggles live Split-Screen A/B (Left = Vanilla Raster, Right = DXR) when game window is focused
      {
         DWORD pid = 0;
         GetWindowThreadProcessId(GetForegroundWindow(), &pid);
         const bool f8 = (pid == GetCurrentProcessId()) && ((GetAsyncKeyState(VK_F8) & 0x8000) != 0);
         if (f8 && !state.prev_f8 && AnyEnabled())
            split_screen_ab = !split_screen_ab;
         state.prev_f8 = f8;
      }
#endif
      if (dev11)
      {
         com_ptr<ID3D11DeviceContext> imm;
         dev11->GetImmediateContext(&imm);
         if (imm) ProcessPendingGpuCaptures(imm.get(), state);
      }
      // Clear valid flags only when DXR is disabled (keeping history & valid flags alive across pause/settings menus so leaving a menu never flashes!)
      if (!AnyEnabled())
      {
         state.valid_shadows.store(false, std::memory_order_release);
         state.valid_gi.store(false, std::memory_order_release);
         state.valid_refl.store(false, std::memory_order_release);
      }
      if (state.pending_jobs.load(std::memory_order_relaxed) != 0)
      {
         const std::lock_guard lock(state.jobs_mutex);
         std::erase_if(state.deferred_jobs, [&](const DeferredJob& j) { return now - j.queued_at > 60; });
         state.pending_jobs = uint32_t(state.deferred_jobs.size());
      }
   }
}
