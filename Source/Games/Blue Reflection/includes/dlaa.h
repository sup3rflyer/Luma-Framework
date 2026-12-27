#pragma once
#include "constant_watch.h"
#include "render_scale.h"
#include <algorithm>
#include <numeric>

// DLAA: DLSS (or FSR) at the full resolution, through Luma's super resolution code. The game has neither camera jitter nor motion vectors, so both are made here, without patching a shader:
//  - Jitter: every draw of the scene's geometry gets a viewport that is moved by less than a pixel. Passes over the whole screen, shadow maps and the interface stay where they are.
//  - Motion of the world: from the depth buffer and the camera matrices of this and the last frame ("mW2P", which nearly every vertex shader of the game has).
//  - Motion of everything that moves itself: the object is drawn once more into a buffer ("stream output" of the game's own vertex shader), which then holds where each of its vertices is on the screen.
//    The same buffer of the last frame says where they came from.
//  - It runs on the first pass of the post processing: the finished linear scene, before depth of field, exposure and bloom. Everything after that reads the cleaned picture.
// Whatever is missing, the game's picture stays as it is: the jitter is only on while DLAA worked in the frame before.
// With an upscale mode ("render_scale.h") the scene is smaller, and that first pass enlarges it. Then DLSS starts from what the pass read, and replaces what it wrote.
//
// The game records its frames on a deferred context, and executes them on the immediate one, maybe on another thread. DLSS only works on the immediate context. So "Run()" cuts the list of commands in two:
//  - Everything up to the motion vectors becomes a list of its own ("DeferredJob::partial"). The rest of the frame goes on in the game's list, and already reads the output of DLSS that doesn't exist yet.
//  - When the game executes its list, "OnExecuteSecondaryCommandList()" first executes the part that was cut off, and then DLSS.
// Threads: everything in "DeviceState" belongs to the thread that records the scene ("recorder"), apart from what is marked otherwise. "OnPresent()" only touches that if the scene was drawn on the immediate context.
namespace DLAA
{
   constexpr uint32_t scene_hash = 0xCC650FC9; // "PostEffectSimHDRAndDOF", first pass: the finished scene without negative values
   constexpr uint32_t invalid = UINT32_MAX;
   constexpr UINT vertex_size = 16;
   constexpr uint32_t min_vertices = 1u << 20, max_vertices = 1u << 24; // Of one frame. 16 to 256 MB

   inline bool enabled = true;
   inline bool IsEnabled() { return enabled || RenderScale::IsActive(); } // A smaller scene always needs it
   constexpr uint32_t max_failures = 8; // In a row, then it stays off until another Super Resolution or preset is chosen
   constexpr uint32_t max_job_age = 60; // In presents. A list that wasn't executed by then never will be
   inline std::atomic<uint32_t> frames = 0, resets = 0, dropped_jobs = 0, repaired_buffers = 0, jittered_draws = 0, captured_draws = 0, moving_draws = 0, captured_vertices = 0; // Of the last frame, apart from the first four
   inline std::atomic<uint32_t> early_draws = 0, early_vertices = 0, reused_draws = 0, reused_vertices = 0; // Of the last frame. See "CaptureEarly()"

   // What the game's vertex shaders do, from their reflection data
   struct VertexShader
   {
      std::vector<std::byte> code; // For stream output
      std::string position;        // Name of the output that has the position
      uint32_t camera = invalid;   // Offset of "mW2P"
      uint32_t place = invalid, place_size = 0; // "mL2W": one matrix, or all bones
      uint32_t constants_size = 0;
      uint32_t shape_end = 0;      // From "mL2W" to here is all that the position depends on, besides "mW2P". 0 if there is more to it
      bool deforms = false;        // Moves its vertices by more than matrices (characters, wind foliage, water)
      bool char_deforms = false;   // True character/enemy skinning or cloth control points (BLENDINDICES / vCtrl / bone palette)
      bool effect = false;         // Particles and the like. They are drawn into their own layer, which DLAA never sees
   };
   inline std::shared_mutex shaders_mutex;
   inline std::unordered_map<uint32_t, VertexShader> shaders;

   // Stream-output versions of the game's vertex shaders: where each vertex is on the screen (float4, 16 bytes). One per vertex shader, for DLAA and the characters of DXR alike.
   // Belongs to the thread that records the scene
   inline std::atomic<uint32_t> so_gs_created = 0; // Since the last "TakeCreatedCaptureShaders()". Each one is a compilation in the driver
   struct CaptureShaders
   {
      std::unordered_map<uint32_t, com_ptr<ID3D11GeometryShader>> shaders; // Null if it can't be made, so that it is only tried once

      ID3D11GeometryShader* Get(ID3D11Device* device, uint32_t hash, const VertexShader& shader)
      {
         const auto [entry, added] = shaders.try_emplace(hash);
         if (added)
         {
            const D3D11_SO_DECLARATION_ENTRY output = { 0, shader.position.c_str(), 0, 0, 4, 0 };
            const UINT stride = vertex_size;
            so_gs_created.fetch_add(1, std::memory_order_relaxed);
            if (FAILED(device->CreateGeometryShaderWithStreamOutput(shader.code.data(), shader.code.size(), &output, 1, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &entry->second)))
            {
               entry->second = nullptr;
               reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: the vertices of shader 0x{:08X} can't be captured, its objects only move with the camera", hash).c_str());
            }
         }
         return entry->second.get();
      }
   };
   inline uint32_t TakeCreatedCaptureShaders() { return so_gs_created.exchange(0, std::memory_order_relaxed); }

   struct Settings // Same as in the shaders
   {
      float reproject[16];
      float size[2];
      float jitter[2];
      float infinity; // Depth of something infinitely far away, which is a bit more than 1
      float has_history;
      float has_dyn;
      float prev_infinity; // Previous frame's infinity (for disocclusion comparison across battle zNear changes)
      float prev_jitter[2];
      float output_size[2];
      float scale[2];
      float dof_scale;
      float has_faded_lines;
   };
   static_assert(sizeof(Settings) % 16 == 0, "DLAA::Settings must be 16-byte aligned");

   // Optional faded SteadyOutlines buffers so faded outlines (drawn with DepthWriteMask=ZERO) still receive exact depth & motion vectors
   struct FadedLines
   {
      ID3D11ShaderResourceView* depth = nullptr;
      ID3D11ShaderResourceView* stencil = nullptr;
      ID3D11ShaderResourceView* color = nullptr;
      UINT width = 0;
      UINT height = 0;
      bool has_stencil = false;
   };

   // All that DLSS needs for one frame. The commands of a deferred context are executed later, by then the state belongs to the next frame
   struct DeferredJob
   {
      com_ptr<ID3D11CommandList> partial;   // The frame up to here. Null on the immediate context
      com_ptr<ID3D11CommandList> remainder; // The game's list. Null until it is finished
      com_ptr<ID3D11Resource> source_color, output_color, motion_vectors, depth_buffer, bias_mask, notify_resource;
      com_ptr<ID3D11ShaderResourceView> motion_vectors_srv, depth_srv;
      UINT render_width = 0, render_height = 0, output_width = 0, output_height = 0;
      float jitter_x = 0.f, jitter_y = 0.f;
      bool reset = false;
      float fov = 0.f, near_plane = 0.f, far_plane = 0.f;
      FrameGeneration::CameraFrame camera;
      uint64_t frame_index = 0;
      ID3D11DeviceContext* context = nullptr; // That recorded it. Only to compare
      uint32_t queued_at = 0;                 // In presents
   };

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      struct Draw
      {
         uint64_t place = 0;            // Hash of the constants that place it
         float position[3] = {};
         uint32_t first = invalid, count = 0; // In the buffer of its frame. Invalid: not captured
         uint32_t next = invalid;       // With the same key
         uint32_t awake = 0;            // Frames left to capture it after it moved
         bool known = false, used = false;
      };
      struct Frame
      {
         std::vector<Draw> draws;
         std::unordered_map<uint64_t, uint32_t> by_key; // The last one of each, the others follow through "next"
         com_ptr<ID3D11Buffer> buffer;
         com_ptr<ID3D11ShaderResourceView> srv;
         uint32_t capacity = 0, size = 0;
         double camera[16] = {};
         bool has_camera = false;
         float jitter_x = 0.f, jitter_y = 0.f;
      };
      struct Move
      {
         uint32_t current, previous, count;
      };
      struct EarlyCapture
      {
         uint64_t key;          // See "HashShape()"
         uint32_t first, count; // In the buffer of this frame
         bool ambiguous;        // Two draws have the same key
      };
      Frame frame_data[2];
      std::vector<Move> moves;
      std::vector<EarlyCapture> early; // Of this frame
      uint64_t frame = 1;
      uint32_t wanted_vertices = 0;
      uint32_t matched = 0; // Draws that the last frame had as well
      CaptureShaders captures; // DXR uses them too

      com_ptr<ID3D11Resource> depth; // Of the scene in this frame
      UINT render_width = 0, render_height = 0; // Of the scene
      UINT output_width = 0, output_height = 0; // Of the finished picture. The same for DLAA
      ID3D11DepthStencilView* last_view = nullptr; // Only to compare
      bool last_view_is_scene = false, last_view_is_depth = false;
      std::atomic<bool> open = true;  // Between "BeginRecordFrame()" and "EndRecordFrame()"
      std::atomic<bool> done = false; // The scene of this frame is finished
      std::atomic<bool> scheduled = false; // The rest of this frame reads the output of DLSS, so it needs no FXAA. On a deferred context DLSS still has to run
      bool scheduled_before = false;
      bool jitter = false; // In this frame
      float jitter_x = 0.f, jitter_y = 0.f; // In pixels
      uint32_t phase = 0;
      uint32_t frame_jittered = 0, frame_captured = 0, frame_reused = 0, frame_reused_vertices = 0;

      // Recorder-thread view of the most recent stream-output capture (float4 SV_Position, stride 16)
      // so downstream passes (e.g. DXR dynamic skinning) can reuse the exact SO slice without a second capture draw.
      struct LastCapture
      {
         ID3D11Buffer* buffer = nullptr;
         uint32_t first = 0;
         uint32_t count = 0;
         uint32_t vs_hash = 0;
      } last_capture;

      com_ptr<ID3D11Resource> depth_owner;
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      com_ptr<ID3D11Texture2D> velocity, flat_depth[2], output, bias_mask, pre_dlaa, wide_lag;
      com_ptr<ID3D11RenderTargetView> velocity_rtv, flat_depth_rtv[2], bias_mask_rtv, pre_dlaa_rtv, wide_lag_rtv;
      com_ptr<ID3D11ShaderResourceView> output_srv, velocity_srv, flat_depth_srv[2], bias_mask_srv, pre_dlaa_srv, wide_lag_srv;
      com_ptr<ID3D11UnorderedAccessView> output_uav;
      UINT textures_width = 0, textures_height = 0, textures_output_width = 0, textures_output_height = 0;
      UINT wide_lag_width = 0, wide_lag_height = 0;
      bool flat_depth_valid = false;
      com_ptr<ID3D11Buffer> settings, object_settings;
      com_ptr<ID3D11BlendState> no_alpha, only_alpha, mul_alpha;
      com_ptr<ID3D11RasterizerState> both_sides;

      // A picture that is drawn with the moved depth buffer, but that DLSS doesn't see
      struct Steady
      {
         com_ptr<ID3D11Resource> owner;
         com_ptr<ID3D11ShaderResourceView> srv;
         com_ptr<ID3D11Texture2D> textures[2];
         com_ptr<ID3D11ShaderResourceView> srvs[2];
         com_ptr<ID3D11RenderTargetView> rtvs[2];
         UINT width = 0, height = 0;
         uint64_t last_frame = 0;
      };
      Steady effects_steady, focus_steady, backdrop_steady;
      // Dressing Room backdrop matte: redirects depth-tested menu backdrop (0xE2A52FDE) offscreen and composites with temporal coverage
      struct BackdropMatte
      {
         bool active = false;
         UINT width = 0, height = 0;
         UINT cov_width = 0, cov_height = 0;
         DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
         com_ptr<ID3D11Texture2D> fg_tex, bg_tex, cov_raw_tex;
         com_ptr<ID3D11ShaderResourceView> fg_srv, bg_srv, cov_raw_srv;
         com_ptr<ID3D11RenderTargetView> bg_rtv, cov_raw_rtv;
         com_ptr<ID3D11RenderTargetView> target_rtv;
         com_ptr<ID3D11Resource> target_res;
         com_ptr<ID3D11ShaderResourceView> cov_steady_srv;
         uint32_t last_used_present = 0;
      } backdrop;
      com_ptr<ID3D11RenderTargetView> effects; // Layer of this frame, if anything was drawn into it
      Settings settings_data = {}; // Of this frame
      uint32_t begun_at = 0;       // In presents

      // For all threads
      std::atomic<DWORD> recorder = 0;     // Thread that draws the scene of this frame. 0 until it starts
      std::atomic<bool> deferred = false;  // Whether it does so on a deferred context
      std::atomic<uint32_t> presents = 0;
      std::atomic<bool> last_succeeded = false; // DLSS really ran, in the last frame that was executed
      std::atomic<bool> disabled_after_failures = false;
      std::atomic<bool> reset_requested = false;
      std::atomic<int> jitter_phases = SR::GetDefaultJitterPhases();
      std::atomic<bool> finish_seen = false; // The hook tells about finished lists
      std::atomic<DWORD> splitting_thread = 0; // Thread currently executing our own FinishCommandList split
      std::atomic<uint32_t> job_count = 0;
      std::mutex jobs_mutex;
      std::vector<DeferredJob> jobs; // In the order of recording

      // Dynamic buffers that the game filled since it started a list. See "RepairBuffers()"
      struct MappedBuffer
      {
         DWORD thread;
         com_ptr<ID3D11Buffer> buffer;
         bool appended; // Without throwing away what it had
         uint32_t mapped_at; // In presents
      };
      std::mutex mapped_mutex;
      std::vector<MappedBuffer> mapped;
      std::unordered_set<const ID3D11Buffer*> appended_buffers; // All that were ever filled piece by piece. Only to compare
      std::atomic<uint64_t> appended_filter = 0;                // One bit for the hash of each of them

      // Only for the thread of the immediate context
      uint64_t history_frame = UINT64_MAX; // Last frame that DLSS has seen
      SR::Type history_type = SR::Type::None;
      uint32_t failures = 0;       // In a row
      bool ended_early = false;    // "EndRecordFrame()" was called before the present
      uint64_t configuration = 0;  // What was chosen in the menu

      Frame& Current() { return frame_data[frame & 1]; }
      Frame& Previous() { return frame_data[~frame & 1]; }
   };

   inline void RegisterShaders()
   {
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Velocity World"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "world_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Velocity Object VS"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::vertex_shader, nullptr, "object_vs" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Velocity Object PS"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "object_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DLAA Edge"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "edge_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DLAA Lag"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "lag_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR DLAA Output"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "output_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Upscale Output"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "output_ps", { { "UPSCALE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Upscale Steady Focus"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "steady_amount_ps", { { "AMOUNT", "1" }, { "UPSCALE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Upscale Backdrop Resolve"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "backdrop_resolve_ps", { { "UPSCALE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Upscale Backdrop HDR"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "backdrop_hdr_ps", { { "UPSCALE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Steady Effects"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "steady_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Steady Focus"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "steady_amount_ps", { { "AMOUNT", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Steady Focus Back"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "amount_back_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Backdrop Cov"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "backdrop_cov_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Backdrop Resolve"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "backdrop_resolve_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Backdrop HDR"), ShaderDefinition{ "Luma_BR_Velocity", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "backdrop_hdr_ps" });
   }

   // Reads the names of the constants and of the position from a compiled vertex shader
   inline void OnVertexShader(uint32_t hash, const std::byte* container, size_t size)
   {
      const auto read = [&](size_t offset) { uint32_t v = 0; if (offset + 4 <= size) std::memcpy(&v, container + offset, 4); return v; };
      const auto text = [&](size_t offset) { std::string s; while (offset < size && container[offset] != std::byte{}) s += char(container[offset++]); return s; };
      if (!container || size < 32) return;
      VertexShader shader;
      for (uint32_t i = 0, count = read(28); i < count && i < 32; i++)
      {
         const size_t chunk = read(32 + i * 4), body = chunk + 8;
         const uint32_t tag = read(chunk);
         if (tag == 0x46454452) // "RDEF"
         {
            const uint32_t buffers = read(body), first_buffer = read(body + 4);
            const size_t variable_size = read(body + 16) >> 8 & 0xFF ? ((read(body + 16) >> 8 & 0xFF) >= 5 ? 40 : 24) : 40;
            if (buffers == 0) continue;
            const size_t buffer = body + first_buffer;
            const uint32_t variables = read(buffer + 4), first_variable = read(buffer + 8);
            shader.constants_size = read(buffer + 12);
            uint32_t shape_end = 0;
            bool shape_known = true;
            for (uint32_t j = 0; j < variables && j < 256; j++)
            {
               const size_t variable = body + first_variable + j * variable_size;
               const std::string name = text(body + read(variable));
               const uint32_t offset = read(variable + 4), bytes = read(variable + 8);
               if ((read(variable + 12) & 2) == 0) continue; // Not used
               if (name == "mL2W" || name == "bSkin" || name == "vCtrl" || name == "ksgClipPlane") shape_end = (std::max)(shape_end, offset + bytes);
               else if (name == "vDepthBiasParams") shape_known = false; // Moves it towards the camera
               if (name == "mW2P") shader.camera = offset;
               else if (name == "mL2W") shader.place = offset, shader.place_size = bytes;
               else if (name == "vSPort" || name == "vDPort" || name == "zbias") shader.effect = true;
               else if (name == "vCtrl") { shader.deforms = true; shader.char_deforms = true; } // Character cloth/hair control points
               else if (name.starts_with("g_") || name.starts_with("cw") || name.starts_with("sw") || name.starts_with("wt")) { shader.deforms = true; shape_known = false; } // Wind, grass, water
            }
            shader.shape_end = shape_known ? shape_end : 0;
         }
         else if (tag == 0x4E47534F) // "OSGN"
         {
            for (uint32_t j = 0, elements = read(body); j < elements && j < 32; j++)
            {
               const size_t element = body + 8 + j * 24;
               if (read(element + 8) == 1) shader.position = text(body + read(element));
            }
         }
      }
      // 27 ktgleffect vertex shaders that lack vSPort/vDPort/zbias in their cb0: mark as effects so DLAA never jitters them
      static constexpr uint32_t extra_effect_vs[] = {
         0x05B9CB61u, 0x08AF32E0u, 0x18D13CD8u, 0x1E9BB5E8u, 0x43884F57u, 0x48B0C44Du, 0x5B5262D5u, 0x62E1A5ACu, 0x689F9AC8u,
         0x72743409u, 0x764F3D85u, 0x769C9D16u, 0x78FC7B3Au, 0x885BCC2Bu, 0x8CF7561Cu, 0x93CEF322u, 0x95CA7FFFu, 0x990A97CBu,
         0xA9A0FA39u, 0xAAED1A9Cu, 0xB3B9ADE4u, 0xB51A4E3Cu, 0xBD9729E1u, 0xC0383DBFu, 0xD1EEDD46u, 0xECBA3C25u, 0xEDAB628Eu
      };
      for (const uint32_t eh : extra_effect_vs)
         if (eh == hash) { shader.effect = true; break; }
      if (shader.camera == invalid || shader.position.empty()) return; // Not part of the scene
      if (!shader.char_deforms)
      {
         static constexpr char blend_needle[] = "BLENDINDICES";
         const char* const raw_bytes = reinterpret_cast<const char*>(container);
         if (shader.place_size > 48 || std::search(raw_bytes, raw_bytes + size, blend_needle, blend_needle + sizeof(blend_needle) - 1) != raw_bytes + size)
            shader.char_deforms = true;
      }
      shader.code.assign(container, container + size);
      const std::unique_lock lock(shaders_mutex);
      shaders.try_emplace(hash, std::move(shader));
   }

   inline uint64_t Mix(uint64_t hash, uint64_t value)
   {
      hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
      return hash ^ hash >> 29;
   }

   inline uint64_t HashBytes(const std::byte* data, size_t size)
   {
      uint64_t hash = size;
      for (size_t i = 0; i + 8 <= size; i += 8)
      {
         uint64_t value;
         std::memcpy(&value, data + i, 8);
         hash = Mix(hash, value);
      }
      return hash;
   }

   // Row major, for row vectors. False if it has no inverse
   inline bool Invert(const double (&m)[16], double (&result)[16])
   {
      double a[4][8] = {};
      for (int i = 0; i < 4; i++)
      {
         for (int j = 0; j < 4; j++) a[i][j] = m[i * 4 + j];
         a[i][4 + i] = 1.0;
      }
      for (int c = 0; c < 4; c++)
      {
         int pivot = c;
         for (int r = c + 1; r < 4; r++) if (std::abs(a[r][c]) > std::abs(a[pivot][c])) pivot = r;
         if (!(std::abs(a[pivot][c]) > 1e-300)) return false;
         std::swap(a[c], a[pivot]);
         const double scale = 1.0 / a[c][c];
         for (double& v : a[c]) v *= scale;
         for (int r = 0; r < 4; r++)
         {
            if (r == c) continue;
            const double factor = a[r][c];
            for (int j = 0; j < 8; j++) a[r][j] -= factor * a[c][j];
         }
      }
      for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) result[i * 4 + j] = a[i][4 + j];
      return true;
   }

   inline void Multiply(const double (&a)[16], const double (&b)[16], double (&result)[16])
   {
      for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++)
      {
         result[i * 4 + j] = 0.0;
         for (int k = 0; k < 4; k++) result[i * 4 + j] += a[i * 4 + k] * b[k * 4 + j];
      }
   }

   // The columns of the matrix say how the camera sees the world: x and y scale with the zoom, w is the distance along the view direction
   struct Lens
   {
      double direction[3], zoom, infinity, near_plane, far_plane;
      bool valid;
   };
   inline Lens GetLens(const double (&m)[16])
   {
      Lens lens = {};
      double length = 0.0, up = 0.0, along = 0.0;
      for (int i = 0; i < 3; i++) length += m[i * 4 + 3] * m[i * 4 + 3], up += m[i * 4 + 1] * m[i * 4 + 1], along += m[i * 4 + 2] * m[i * 4 + 3];
      if (!(length > 1e-12) || !(up > 0.0) || !std::isfinite(up + along + length)) return lens;
      lens.infinity = along / length;
      const double offset = m[14] - lens.infinity * m[15]; // z = infinity * w + offset
      if (!(lens.infinity > 1.0) || !(offset < 0.0)) return lens; // Only the usual kind: 0 is near, 1 is far
      for (int i = 0; i < 3; i++) lens.direction[i] = m[i * 4 + 3] / std::sqrt(length);
      lens.zoom = std::sqrt(up / length);
      lens.near_plane = -offset / lens.infinity;
      lens.far_plane = -offset / (lens.infinity - 1.0);
      lens.valid = true;
      return lens;
   }

   // Whether the picture jumps from one frame to the next: another zoom or direction, or most of the picture ends up somewhere else
   inline bool IsCut(const double (&camera)[16], const double (&previous)[16], const double (&reproject)[16])
   {
      const Lens now = GetLens(camera), before = GetLens(previous);
      if (!now.valid || !before.valid) return true;
      if (now.zoom > before.zoom * 1.15 || before.zoom > now.zoom * 1.15) return true;
      if (now.direction[0] * before.direction[0] + now.direction[1] * before.direction[1] + now.direction[2] * before.direction[2] < 0.97) return true; // 14 degrees
      int far_away = 0, points = 0;
      for (const double distance : { 1500.0, 6000.0 }) for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++)
      {
         const double z = (now.infinity * distance - now.infinity * now.near_plane) / distance, p[4] = { x * 0.6, y * 0.6, z, 1.0 };
         double q[4] = {};
         for (int j = 0; j < 4; j++) for (int k = 0; k < 4; k++) q[j] += p[k] * reproject[k * 4 + j];
         points++;
         if (!(q[3] > 0.0) || std::abs(q[0] / q[3] - p[0]) > 0.5 || std::abs(q[1] / q[3] - p[1]) > 0.5) far_away++;
      }
      return far_away * 2 > points;
   }

   inline bool IsWanted(const DeviceData& device_data, const DeviceState& state)
   {
      return IsEnabled() && !state.disabled_after_failures && device_data.sr_type != SR::Type::None && !device_data.sr_suppressed;
   }

   // Whether the rest of the frame that is being recorded has the output of DLSS, and needs no FXAA. False right away if it is turned off, even if no scene follows
   inline bool IsScheduled(const DeviceData& device_data, const DeviceState& state)
   {
      return state.scheduled && IsWanted(device_data, state);
   }

   // Active full-res viewport jitter during scene passes (before DLAA::Run) so deferred passes (ShadowMask, SSR, AO) unjitter accurately
   inline void CurrentJitter(const DeviceData& device_data, const DeviceState& state, float& x, float& y)
   {
      if (IsWanted(device_data, state) && state.jitter && state.open && !state.done) { x = state.jitter_x; y = state.jitter_y; }
      else { x = 0.f; y = 0.f; }
   }

   inline bool ResizeBuffer(ID3D11Device* device, DeviceState::Frame& frame, uint32_t capacity)
   {
      frame.buffer = nullptr;
      frame.srv = nullptr;
      frame.capacity = 0;
      const CD3D11_BUFFER_DESC desc(capacity * vertex_size, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE);
      const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_BUFFER, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, capacity);
      if (FAILED(device->CreateBuffer(&desc, nullptr, &frame.buffer)) || FAILED(device->CreateShaderResourceView(frame.buffer.get(), &view, &frame.srv))) return false;
      frame.capacity = capacity;
      return true;
   }

   // The same object is drawn from the same buffers in every frame
   inline uint64_t HashGeometry(ID3D11DeviceContext* context, uint32_t shader_hash, const DrawDispatchData& call)
   {
      com_ptr<ID3D11Buffer> vertices, indices;
      UINT stride, offset, index_offset = 0;
      DXGI_FORMAT index_format = DXGI_FORMAT_UNKNOWN;
      context->IAGetVertexBuffers(0, 1, &vertices, &stride, &offset);
      if (call.indexed) context->IAGetIndexBuffer(&indices, &index_format, &index_offset);
      uint64_t key = shader_hash;
      for (const uint64_t part : { reinterpret_cast<uint64_t>(vertices.get()), uint64_t(offset), reinterpret_cast<uint64_t>(indices.get()), uint64_t(index_offset), uint64_t(call.indexed ? call.index_count : call.vertex_count), uint64_t(call.indexed ? call.first_index : call.first_vertex), uint64_t(call.vertex_offset), uint64_t(call.instance_count), uint64_t(call.first_instance) }) key = Mix(key, part);
      return key;
   }

   // Adds what decides where the vertices of this draw end up: the shader that is really bound, the camera, and the matrices and control points of the object. 0 if that isn't known.
   // Two draws of a frame with the same result have the same vertices on the screen. The jitter doesn't matter, it is only in the viewport
   inline uint64_t HashShape(ID3D11DeviceContext* context, const VertexShader& shader, uint64_t geometry)
   {
      if (shader.shape_end == 0 || shader.camera == invalid || shader.place == invalid) return 0;
      com_ptr<ID3D11Buffer> constants;
      context->VSGetConstantBuffers(0, 1, &constants);
      const size_t length = constants ? ConstantWatch::GetLength(constants.get()) : 0;
      const size_t end = (std::min)({ (size_t(shader.shape_end) + 15) & ~size_t(15), ConstantWatch::size, length }); // There are more control points than that. But the first of them are enough to tell two characters apart
      std::byte data[ConstantWatch::size];
      const size_t bytes = (std::max)(end, size_t(shader.camera) + 64);
      if (end < size_t(shader.place) + 48 || !ConstantWatch::Get(constants.get(), bytes, data)) return 0;
      com_ptr<ID3D11VertexShader> bound;
      context->VSGetShader(&bound, nullptr, nullptr);
      const uint64_t key = Mix(Mix(Mix(geometry, reinterpret_cast<uint64_t>(bound.get())), HashBytes(data + shader.camera, 64)), HashBytes(data + shader.place, end - shader.place));
      return key != 0 ? key : 1;
   }

   // Draws once more into the buffer of this frame. False if it is full, or if the shader can't do that
   inline bool StreamOut(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, uint32_t shader_hash, const VertexShader& shader, uint32_t count, std::function<void()>* original_draw, uint32_t& first)
   {
      DeviceState::Frame& frame = state.Current();
      ID3D11GeometryShader* const capture = count <= frame.capacity - frame.size ? state.captures.Get(device, shader_hash, shader) : nullptr;
      com_ptr<ID3D11GeometryShader> original;
      context->GSGetShader(&original, nullptr, nullptr);
      if (!capture || original) return false;
      ID3D11Buffer* const target = frame.buffer.get();
      const UINT start = frame.size * vertex_size;
      context->GSSetShader(capture, nullptr, 0);
      context->SOSetTargets(1, &target, &start);
      (*original_draw)();
      context->SOSetTargets(0, nullptr, nullptr);
      context->GSSetShader(nullptr, nullptr, 0);
      first = frame.size;
      frame.size += count;
      return true;
   }

   // The game draws the hair, blouses and eyes of the characters twice: first into the copy of the scene that the reflections read ("rlr"), with a copy of the depth buffer, and then into the scene itself.
   // DXR needs their vertices at the first one, DLAA at the second. So DXR calls this for the first, and "Track()" uses the same vertices for the second instead of capturing them again.
   // For a list of triangles with "count" vertices. False if DLAA is off or has no room, then the caller has to capture them itself
   inline bool CaptureEarly(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, uint32_t shader_hash, const VertexShader& shader, const DrawDispatchData& call, uint32_t count, std::function<void()>* original_draw, DeviceState::LastCapture& result)
   {
      if (state.recorder != GetCurrentThreadId() || !state.open || state.done || !state.depth || !state.Current().buffer) return false; // The buffer is there once anything moved
      const uint64_t key = HashShape(context, shader, HashGeometry(context, shader_hash, call));
      if (key == 0) return false;
      uint32_t first = invalid;
      if (!StreamOut(device, context, state, shader_hash, shader, count, original_draw, first)) return false;
      state.wanted_vertices += count;
      bool ambiguous = false;
      for (DeviceState::EarlyCapture& other : state.early) if (other.key == key) other.ambiguous = ambiguous = true;
      state.early.push_back({ key, first, count, ambiguous });
      result = { state.Current().buffer.get(), first, count, shader_hash };
      return true;
   }

   // What "CaptureEarly()" already has of this draw. Null if nothing
   inline const DeviceState::EarlyCapture* FindEarly(ID3D11DeviceContext* context, const DeviceState& state, const VertexShader& shader, uint64_t geometry, uint32_t count)
   {
      if (state.early.empty()) return nullptr;
      const uint64_t key = HashShape(context, shader, geometry);
      if (key == 0) return nullptr;
      const auto found = std::find_if(state.early.begin(), state.early.end(), [&](const DeviceState::EarlyCapture& other) { return other.key == key; });
      return found != state.early.end() && !found->ambiguous && found->count == count ? &*found : nullptr;
   }

   // A draw that writes the depth of the scene: finds out whether the object moved, and if so saves where its vertices are
   inline void Track(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, uint32_t shader_hash, const VertexShader& shader, const DrawDispatchData& call, std::function<void()>* original_draw)
   {
      state.last_capture = {};
      com_ptr<ID3D11DepthStencilState> depth;
      context->OMGetDepthStencilState(&depth, nullptr);
      if (depth)
      {
         D3D11_DEPTH_STENCIL_DESC desc;
         depth->GetDesc(&desc);
         if (!desc.DepthEnable || desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO) return;
      }
      DeviceState::Frame& frame = state.Current();
      DeviceState::Frame& previous = state.Previous();
      com_ptr<ID3D11Buffer> constants;
      context->VSGetConstantBuffers(0, 1, &constants);
      std::byte data[ConstantWatch::size];
      const size_t length = constants ? ConstantWatch::GetLength(constants.get()) : 0;
      const size_t wanted = (std::min)(size_t((std::max)(shader.camera + 64, shader.place != invalid ? shader.place + shader.place_size : 0)), (std::min)(ConstantWatch::size, length)); // Shaders can declare more bones than the buffer has
      DeviceState::Draw draw;
      draw.known = shader.camera + 64 <= wanted && ConstantWatch::Get(constants.get(), wanted, data);
      if (draw.known)
      {
         if (!frame.has_camera)
         {
            float matrix[16];
            std::memcpy(matrix, data + shader.camera, sizeof(matrix));
            std::copy(std::begin(matrix), std::end(matrix), frame.camera);
            frame.has_camera = GetLens(frame.camera).valid;
         }
         if (shader.place != invalid && shader.place + 48 <= wanted)
         {
            draw.place = HashBytes(data + shader.place, wanted - shader.place);
            for (int i = 0; i < 3; i++) std::memcpy(&draw.position[i], data + shader.place + i * 16 + 12, 4);
         }
      }

      const uint64_t key = HashGeometry(context, shader_hash, call);
      DeviceState::Draw* before = nullptr; // Its counterpart in the last frame: the nearest one that isn't taken yet
      float nearest = FLT_MAX;
      if (const auto entry = previous.by_key.find(key); entry != previous.by_key.end())
      {
         for (uint32_t i = entry->second; i != invalid; i = previous.draws[i].next)
         {
            DeviceState::Draw& other = previous.draws[i];
            const float x = other.position[0] - draw.position[0], y = other.position[1] - draw.position[1], z = other.position[2] - draw.position[2], distance = x * x + y * y + z * z;
            if (!other.used && (!before || distance <= nearest)) before = &other, nearest = distance; // Later ones come first in the list
         }
      }
      const auto [entry, added] = frame.by_key.try_emplace(key, invalid);
      uint32_t existing = invalid; // Some objects are drawn several times at the same place, for depth and colour
      for (uint32_t i = entry->second; i != invalid && draw.known && existing == invalid; i = frame.draws[i].next)
      {
         if (frame.draws[i].known && frame.draws[i].place == draw.place) existing = i;
      }
      if (existing != invalid)
      {
         const DeviceState::Draw& prev_draw = frame.draws[existing];
         if (prev_draw.first != invalid && prev_draw.count != 0 && frame.buffer)
            state.last_capture = { frame.buffer.get(), prev_draw.first, prev_draw.count, shader_hash };
         return;
      }
      if (before) before->used = true, state.matched++;

      const bool is_grass_billboard =
         shader_hash == 0x10BD3092u || shader_hash == 0x22F419DBu || shader_hash == 0x79E5D73Bu ||
         shader_hash == 0x72E6CD4Cu || shader_hash == 0x7982EFE8u || shader_hash == 0xB5F524E8u || shader_hash == 0x6AA7BE50u;
      const bool hidden_bones = shader.place_size > 48 && length > ConstantWatch::size; // More than the copy of the constants has, so nobody knows if they moved
      const bool moved = !is_grass_billboard && call.instance_count <= 1 && (shader.deforms || hidden_bones || (before && draw.known && before->known && before->place != draw.place));
      draw.awake = moved ? 30 : before && before->awake ? before->awake - 1 : 0;
      if (draw.awake != 0 && !call.indirect)
      {
         D3D11_PRIMITIVE_TOPOLOGY topology;
         context->IAGetPrimitiveTopology(&topology);
         const uint32_t elements = call.indexed ? call.index_count : call.vertex_count;
         if (topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) draw.count = elements / 3 * 3;
         else if (topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) draw.count = elements > 2 ? (elements - 2) * 3 : 0; // Fewer if the strip is cut. What is left over fails the depth test
         draw.count *= (std::max)(call.instance_count, 1u);
         if (draw.count != 0 && draw.count <= max_vertices)
         {
            if (const DeviceState::EarlyCapture* const early = FindEarly(context, state, shader, key, draw.count))
            {
               draw.first = early->first;
               state.frame_reused++;
               state.frame_reused_vertices += draw.count;
            }
            else
            {
               state.wanted_vertices += draw.count;
               if (frame.size == 0 && frame.capacity == 0) ResizeBuffer(device, frame, min_vertices);
               StreamOut(device, context, state, shader_hash, shader, draw.count, original_draw, draw.first);
            }
            if (draw.first != invalid)
            {
               state.frame_captured++;
               state.last_capture = { frame.buffer.get(), draw.first, draw.count, shader_hash };
               if (before && before->first != invalid && before->count == draw.count) state.moves.push_back({ draw.first, before->first, draw.count });
            }
         }
      }
      draw.next = entry->second;
      entry->second = uint32_t(frame.draws.size());
      frame.draws.push_back(draw);
   }

   inline void ReleaseWorkingTextures(DeviceState& state)
   {
      state.textures_width = state.textures_height = 0;
      state.textures_output_width = state.textures_output_height = 0;
      state.flat_depth_valid = false;
      state.depth_owner = nullptr;
      state.depth_srv = nullptr;
      state.velocity = state.flat_depth[0] = state.flat_depth[1] = state.output = state.bias_mask = state.pre_dlaa = state.wide_lag = nullptr;
      state.velocity_rtv = state.flat_depth_rtv[0] = state.flat_depth_rtv[1] = state.bias_mask_rtv = state.pre_dlaa_rtv = state.wide_lag_rtv = nullptr;
      state.output_srv = state.velocity_srv = state.flat_depth_srv[0] = state.flat_depth_srv[1] = state.bias_mask_srv = state.pre_dlaa_srv = state.wide_lag_srv = nullptr;
      state.output_uav = nullptr;
   }

   inline void ReleaseBackdropTextures(DeviceState& state)
   {
      state.backdrop = {};
      state.backdrop_steady = {};
   }

   // Forgets the frame that was recorded, and gets ready for the next one. Does nothing if that is the case already. On the thread that records the scene
   inline void BeginRecordFrame(ID3D11Device* device, const DeviceData& device_data, DeviceState& state)
   {
      if (state.open) return;
      const bool wanted = IsWanted(device_data, state);
      state.jitter = wanted && state.scheduled_before && state.last_succeeded;
      if (state.jitter)
      {
         state.phase = (state.phase + 1) % uint32_t((std::max)(state.jitter_phases.load(), 1));
         state.jitter_x = std::round(SR::HaltonSequence(state.phase, 2) * 254.f) / 256.f; // The steps of a viewport. Less than half a pixel, or the edges of the screen are missing
         state.jitter_y = std::round(SR::HaltonSequence(state.phase, 3) * 254.f) / 256.f;
      }
      state.scheduled = false;
      state.depth = nullptr;
      state.effects = nullptr;
      state.last_view = nullptr;
      state.last_view_is_scene = state.last_view_is_depth = false;
      state.last_capture = {};
      state.frame_jittered = state.frame_captured = state.frame_reused = state.frame_reused_vertices = state.matched = 0;
      state.moves.clear();
      state.early.clear();

      state.frame++;
      DeviceState::Frame& next = state.Current();
      next.draws.clear();
      next.by_key.clear();
      next.size = 0;
      next.has_camera = false;
      next.jitter_x = next.jitter_y = 0.f;
      if (state.wanted_vertices > next.capacity) ResizeBuffer(device, next, (std::min)(state.wanted_vertices + state.wanted_vertices / 2, max_vertices));
      state.wanted_vertices = 0;
      if (!wanted)
      {
         state.frame_data[0] = state.frame_data[1] = {};
         state.effects_steady = state.focus_steady = {};
         ReleaseWorkingTextures(state);
         ReleaseBackdropTextures(state);
      }
      else if ((state.backdrop.fg_tex || state.backdrop_steady.textures[0]) && !state.backdrop.active)
      {
         const uint32_t now_p = state.presents.load(std::memory_order_relaxed);
         if (now_p - state.backdrop.last_used_present > 180u)
            ReleaseBackdropTextures(state);
      }
      state.begun_at = state.presents;
      state.done = false;
      state.open = true;
   }

   // The frame is finished: nothing after this belongs to it. Does nothing if it had no scene, so it can be called for anything that could be the last draw of a frame
   inline void CloseFrame(DeviceState& state)
   {
      if (!state.open) return;
      jittered_draws = state.frame_jittered;
      captured_draws = state.frame_captured;
      moving_draws = uint32_t(state.moves.size());
      captured_vertices = state.Current().size;
      early_draws = uint32_t(state.early.size());
      early_vertices = std::accumulate(state.early.begin(), state.early.end(), 0u, [](uint32_t sum, const DeviceState::EarlyCapture& early) { return sum + early.count; });
      reused_draws = state.frame_reused;
      reused_vertices = state.frame_reused_vertices;
      state.scheduled_before = state.scheduled;
      state.last_capture = {};
      state.open = false;
      state.recorder = 0;
   }

   // After the game's last draw, on the context that records it. Call "BeginRecordFrame()" right after it, or "OnCopyToScreen()" for both.
   // Without them the next scene ends the frame before it. But until then "scheduled" stays, also in frames without a scene
   inline void EndRecordFrame(const DeviceData& device_data, DeviceState& state)
   {
      const DWORD recorder = state.recorder;
      if (recorder != 0 && recorder != GetCurrentThreadId()) return; // Another thread is still busy with the scene
      if (!state.depth && !state.done && IsWanted(device_data, state)) return; // Without it, the next frame gives back the memory
      CloseFrame(state);
      if (!state.deferred) state.ended_early = true; // Then this is the thread that presents
   }

   // For every draw with 0xBB055A34, before or after it. The game uses it for other things too, only the one to the screen ends the frame
   inline void OnCopyToScreen(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state)
   {
      com_ptr<ID3D11RenderTargetView> target;
      context->OMGetRenderTargets(1, &target, nullptr);
      if (!target) return;
      com_ptr<ID3D11Resource> resource;
      target->GetResource(&resource);
      {
         const std::shared_lock lock(device_data.mutex);
         if (!device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(resource.get()))) return;
      }
      EndRecordFrame(device_data, state);
      BeginRecordFrame(device, device_data, state);
   }

   // Around every draw of the game: moves the geometry of the scene by the jitter of this frame
   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, uint32_t vertex_shader_hash, const DrawDispatchData& call, std::function<void()>* original_draw)
      {
         const DWORD thread = GetCurrentThreadId();
         DWORD recorder = state.recorder;
         if (recorder == thread)
         {
            state.last_capture = {};
            capture_state = &state;
         }
         if (!original_draw || !IsWanted(device_data, state)) return;
         const bool over = state.done || !state.open || state.presents - state.begun_at > 3; // Nobody said that the frame ended, but the next scene can start
         if (!over && recorder != 0 && recorder != thread) return; // Shadow maps and the like, while another thread draws the scene
         if (over && new_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) return; // There the frame ends with the present
         const VertexShader* shader;
         {
            const std::shared_lock lock(shaders_mutex);
            const auto found = shaders.find(vertex_shader_hash);
            if (found == shaders.end()) return;
            shader = &found->second; // Stays where it is, and nothing changes it
         }
         const bool waiting = over || recorder == 0; // For the first draw of a scene
         // Fast-exit for effect/particle draws (1,700+ ktgleffect calls/frame in The Common) once state.effects is captured:
         // avoids ~12,000+ redundant OMGetRenderTargets + RSGetViewports deferred-context COM calls per frame!
         if (shader->effect && !waiting && state.effects) return;
         com_array<ID3D11RenderTargetView, 4> rtvs;
         com_ptr<ID3D11DepthStencilView> view;
         new_context->OMGetRenderTargets(4, &rtvs[0], &view);
         if (!view || (waiting && !rtvs[3])) return;
         viewport_count = UINT(std::size(viewports));
         new_context->RSGetViewports(&viewport_count, viewports);
         const auto IsWhole = [&](UINT width, UINT height) { return viewport_count == 1 && viewports[0].TopLeftX == 0.f && viewports[0].TopLeftY == 0.f && viewports[0].Width == float(width) && viewports[0].Height == float(height); };
         if (waiting || view.get() != state.last_view)
         {
            com_ptr<ID3D11Resource> resource;
            view->GetResource(&resource);
            com_ptr<ID3D11Texture2D> texture;
            D3D11_TEXTURE2D_DESC desc = {};
            if (SUCCEEDED(resource->QueryInterface(&texture))) texture->GetDesc(&desc);
            if (waiting)
            {
               if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || !IsWhole(desc.Width, desc.Height)) return;
               // The GBuffer is the first thing that is drawn. From here on, the state belongs to this thread
               if (!state.recorder.compare_exchange_strong(recorder, thread)) return;
               if (over) CloseFrame(state);
               BeginRecordFrame(device, device_data, state);
               state.recorder = thread;
               capture_state = &state;
               state.deferred = new_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE;
               state.depth = resource;
               state.render_width = desc.Width;
               state.render_height = desc.Height;
            }
            state.last_view = view.get();
            state.last_view_is_depth = resource.get() == state.depth.get();
            state.last_view_is_scene = desc.Width == state.render_width && desc.Height == state.render_height && desc.SampleDesc.Count == 1; // Reflections are drawn with a copy of the depth buffer
         }
         if (shader->effect)
         {
            if (state.last_view_is_depth && rtvs[0] && !state.effects) state.effects = rtvs[0];
            return;
         }
         if (!state.last_view_is_scene || !IsWhole(state.render_width, state.render_height)) return;
         if (state.last_view_is_depth) capture = [=, &state, &call] { Track(device, new_context, state, vertex_shader_hash, *shader, call, original_draw); };
         if (!state.jitter) return;
         D3D11_VIEWPORT moved = viewports[0];
         moved.TopLeftX = state.jitter_x;
         moved.TopLeftY = state.jitter_y;
         new_context->RSSetViewports(1, &moved);
         context = new_context;
         state.frame_jittered++;
      }
      ~Scope()
      {
         if (context) context->RSSetViewports(viewport_count, viewports);
      }
      Scope(const Scope&) = delete;

      // Once the vertex shader that really draws is set: some outlines get wider
      void Capture() const
      {
         if (capture_state) capture_state->last_capture = {};
         if (capture) capture();
      }

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change
      DeviceState* capture_state = nullptr;   // Non-null only on the active recorder thread
      std::function<void()> capture;
      D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
      UINT viewport_count = 0;
   };

   inline bool HasTextures(const DeviceState& state)
   {
      return state.velocity != nullptr && state.textures_width == state.render_width && state.textures_height == state.render_height && state.textures_output_width == state.output_width && state.textures_output_height == state.output_height;
   }

   inline bool CreateResources(ID3D11Device* device, DeviceState& state)
   {
      if (!state.settings)
      {
         state.no_alpha = nullptr;
         state.only_alpha = nullptr;
         state.mul_alpha = nullptr;
         state.both_sides = nullptr;
         state.object_settings = nullptr;
         state.settings = nullptr;
         const CD3D11_BUFFER_DESC settings(sizeof(Settings), D3D11_BIND_CONSTANT_BUFFER), object(16, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
         CD3D11_BLEND_DESC blend{ CD3D11_DEFAULT() };
         blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL & ~D3D11_COLOR_WRITE_ENABLE_ALPHA;
         if (FAILED(device->CreateBlendState(&blend, &state.no_alpha))) return false;
         blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
         CD3D11_BLEND_DESC mul_blend{ CD3D11_DEFAULT() };
         mul_blend.RenderTarget[0] = { TRUE, D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE };
         CD3D11_RASTERIZER_DESC raster{ CD3D11_DEFAULT() };
         raster.CullMode = D3D11_CULL_NONE;
         if (FAILED(device->CreateBlendState(&blend, &state.only_alpha)) || FAILED(device->CreateBlendState(&mul_blend, &state.mul_alpha)) || FAILED(device->CreateRasterizerState(&raster, &state.both_sides)) || FAILED(device->CreateBuffer(&object, nullptr, &state.object_settings)) || FAILED(device->CreateBuffer(&settings, nullptr, &state.settings))) return false;
      }
      if (state.depth_owner.get() != state.depth.get() || !state.depth_srv)
      {
         state.depth_owner = state.depth;
         state.depth_srv = nullptr;
         com_ptr<ID3D11Texture2D> texture;
         D3D11_TEXTURE2D_DESC desc;
         if (FAILED(state.depth->QueryInterface(&texture))) return false;
         texture->GetDesc(&desc);
         const DXGI_FORMAT format = desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : desc.Format == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_R32_FLOAT : desc.Format == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : DXGI_FORMAT_UNKNOWN;
         if (format == DXGI_FORMAT_UNKNOWN || (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) return false;
         const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2D, format, 0, 1);
         if (FAILED(device->CreateShaderResourceView(state.depth.get(), &view, &state.depth_srv))) return false;
      }
      if (!HasTextures(state))
      {
         state.textures_width = state.textures_height = 0;
         state.flat_depth_valid = false;
         state.velocity = state.flat_depth[0] = state.flat_depth[1] = state.output = state.bias_mask = state.pre_dlaa = state.wide_lag = nullptr;
         state.velocity_rtv = state.flat_depth_rtv[0] = state.flat_depth_rtv[1] = state.bias_mask_rtv = state.pre_dlaa_rtv = state.wide_lag_rtv = nullptr;
         state.output_srv = state.velocity_srv = state.flat_depth_srv[0] = state.flat_depth_srv[1] = state.bias_mask_srv = state.pre_dlaa_srv = state.wide_lag_srv = nullptr;
         state.output_uav = nullptr;
         const UINT lag_w = (std::max)(1u, (state.output_width + 7u) / 8u);
         const UINT lag_h = (std::max)(1u, (state.output_height + 7u) / 8u);
         const CD3D11_TEXTURE2D_DESC velocity(DXGI_FORMAT_R16G16_FLOAT, state.render_width, state.render_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         const CD3D11_TEXTURE2D_DESC depth(DXGI_FORMAT_R32_FLOAT, state.render_width, state.render_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         const CD3D11_TEXTURE2D_DESC bmask(DXGI_FORMAT_R8_UNORM, state.render_width, state.render_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         const CD3D11_TEXTURE2D_DESC pre(DXGI_FORMAT_R16G16B16A16_FLOAT, state.render_width, state.render_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         const CD3D11_TEXTURE2D_DESC output(DXGI_FORMAT_R16G16B16A16_FLOAT, state.output_width, state.output_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET);
         const CD3D11_TEXTURE2D_DESC wlag(DXGI_FORMAT_R16G16B16A16_FLOAT, lag_w, lag_h, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         if (FAILED(device->CreateTexture2D(&velocity, nullptr, &state.velocity)) || FAILED(device->CreateRenderTargetView(state.velocity.get(), nullptr, &state.velocity_rtv))
            || FAILED(device->CreateShaderResourceView(state.velocity.get(), nullptr, &state.velocity_srv))
            || FAILED(device->CreateTexture2D(&depth, nullptr, &state.flat_depth[0])) || FAILED(device->CreateShaderResourceView(state.flat_depth[0].get(), nullptr, &state.flat_depth_srv[0])) || FAILED(device->CreateRenderTargetView(state.flat_depth[0].get(), nullptr, &state.flat_depth_rtv[0]))
            || FAILED(device->CreateTexture2D(&depth, nullptr, &state.flat_depth[1])) || FAILED(device->CreateShaderResourceView(state.flat_depth[1].get(), nullptr, &state.flat_depth_srv[1])) || FAILED(device->CreateRenderTargetView(state.flat_depth[1].get(), nullptr, &state.flat_depth_rtv[1]))
            || FAILED(device->CreateTexture2D(&bmask, nullptr, &state.bias_mask)) || FAILED(device->CreateShaderResourceView(state.bias_mask.get(), nullptr, &state.bias_mask_srv)) || FAILED(device->CreateRenderTargetView(state.bias_mask.get(), nullptr, &state.bias_mask_rtv))
            || FAILED(device->CreateTexture2D(&pre, nullptr, &state.pre_dlaa)) || FAILED(device->CreateShaderResourceView(state.pre_dlaa.get(), nullptr, &state.pre_dlaa_srv)) || FAILED(device->CreateRenderTargetView(state.pre_dlaa.get(), nullptr, &state.pre_dlaa_rtv))
            || FAILED(device->CreateTexture2D(&output, nullptr, &state.output)) || FAILED(device->CreateShaderResourceView(state.output.get(), nullptr, &state.output_srv)) || FAILED(device->CreateUnorderedAccessView(state.output.get(), nullptr, &state.output_uav))
            || FAILED(device->CreateTexture2D(&wlag, nullptr, &state.wide_lag)) || FAILED(device->CreateShaderResourceView(state.wide_lag.get(), nullptr, &state.wide_lag_srv)) || FAILED(device->CreateRenderTargetView(state.wide_lag.get(), nullptr, &state.wide_lag_rtv))) return false;
         state.textures_width = state.render_width;
         state.textures_height = state.render_height;
         state.textures_output_width = state.output_width;
         state.textures_output_height = state.output_height;
         state.wide_lag_width = lag_w;
         state.wide_lag_height = lag_h;
      }
      return true;
   }

   inline bool HasSize(ID3D11ShaderResourceView* view, UINT width, UINT height)
   {
      com_ptr<ID3D11Resource> resource;
      if (view) view->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      D3D11_TEXTURE2D_DESC desc = {};
      if (resource && SUCCEEDED(resource->QueryInterface(&texture))) texture->GetDesc(&desc);
      return desc.Width == width && desc.Height == height;
   }

   // "DrawStateStack" leaves it out
   struct KeepGeometryShader
   {
      explicit KeepGeometryShader(ID3D11DeviceContext* new_context) : context(new_context) { context->GSGetShader(&shader, nullptr, nullptr); }
      ~KeepGeometryShader() { context->GSSetShader(shader.get(), nullptr, 0); }
      KeepGeometryShader(const KeepGeometryShader&) = delete;
      ID3D11DeviceContext* context;
      com_ptr<ID3D11GeometryShader> shader;
   };

   // Where every pixel was in the last frame, in pixels relative to where it is now. Also produces the full-res bias/clamp mask. Changes the graphics state
   inline void DrawVelocity(ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, const Settings& settings, ID3D11VertexShader* fullscreen_vs, ID3D11PixelShader* world_ps, ID3D11VertexShader* object_vs, ID3D11PixelShader* object_ps, ID3D11ShaderResourceView* dxr_dyn_srv = nullptr, const FadedLines& faded_lines = {})
   {
      const int cur_d = int(state.frame & 1u);
      const int prev_d = 1 - cur_d;
      const bool bind_faded = faded_lines.depth && faded_lines.color && faded_lines.width == state.render_width && faded_lines.height == state.render_height;
      Settings ws = settings;
      if (!state.flat_depth_valid) ws.has_history = 0.f;
      ws.has_dyn = (dxr_dyn_srv != nullptr) ? 1.f : 0.f;
      ws.has_faded_lines = !bind_faded ? 0.f : (faded_lines.has_stencil && faded_lines.stencil ? 2.f : 1.f);
      context->UpdateSubresource(state.settings.get(), 0, nullptr, &ws, 0, 0);
      ID3D11RenderTargetView* const targets[3] = { state.velocity_rtv.get(), state.flat_depth_rtv[cur_d].get(), state.bias_mask_rtv.get() };
      ID3D11ShaderResourceView* ps_srvs[11] = {
         state.depth_srv.get(), nullptr, nullptr, nullptr, state.flat_depth_srv[prev_d].get(), dxr_dyn_srv,
         nullptr, nullptr,
         bind_faded ? faded_lines.depth : nullptr,
         (bind_faded && faded_lines.has_stencil) ? faded_lines.stencil : nullptr,
         bind_faded ? faded_lines.color : nullptr
      };
      ID3D11ShaderResourceView* const no_ps_srvs[7] = {};
      ID3D11SamplerState* const sampler = device_data.sampler_state_linear.get();
      ID3D11Buffer* const buffers[2] = { state.settings.get(), state.object_settings.get() };
      D3D11_VIEWPORT viewport = { 0.f, 0.f, float(state.render_width), float(state.render_height), 0.f, 1.f };
      context->OMSetRenderTargets(3, targets, nullptr);
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      context->OMSetDepthStencilState(device_data.default_depth_stencil_state.get(), 0);
      context->RSSetViewports(1, &viewport);
      context->RSSetState(state.both_sides.get());
      context->IASetInputLayout(nullptr);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      context->PSSetShaderResources(0, 11, ps_srvs);
      context->PSSetSamplers(0, 1, &sampler);
      context->PSSetConstantBuffers(0, 2, buffers);
      context->GSSetShader(nullptr, nullptr, 0);
      context->VSSetShader(fullscreen_vs, nullptr, 0);
      context->PSSetShader(world_ps, nullptr, 0);
      context->Draw(4, 0);
      state.flat_depth_valid = true;
      if (state.moves.empty())
      {
         context->PSSetShaderResources(4, 7, no_ps_srvs);
         return;
      }

      // Keep t4 (prev_flat_depth), t5 (dxr_dyn_srv), and t8..t10 (faded outline buffers) bound through the object loop
      // so moving characters & their faded outlines compute exact motion vectors and disocclusion!
      viewport.TopLeftX = state.jitter ? state.jitter_x : 0.f; // Same as the draws that made the depth buffer
      viewport.TopLeftY = state.jitter ? state.jitter_y : 0.f;
      com_ptr<ID3D11ShaderResourceView> originals[2];
      context->VSGetShaderResources(0, 2, &originals[0]);
      ID3D11ShaderResourceView* views[2] = { state.Current().srv.get(), state.Previous().srv.get() };
      ID3D11RenderTargetView* const obj_targets[2] = { state.velocity_rtv.get(), state.bias_mask_rtv.get() };
      context->RSSetViewports(1, &viewport);
      context->OMSetRenderTargets(2, obj_targets, nullptr);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->VSSetShaderResources(0, 2, views);
      context->VSSetConstantBuffers(1, 1, &buffers[1]);
      context->VSSetShader(object_vs, nullptr, 0);
      context->PSSetShader(object_ps, nullptr, 0);
      for (const DeviceState::Move& move : state.moves)
      {
         D3D11_MAPPED_SUBRESOURCE mapped;
         if (FAILED(context->Map(state.object_settings.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) break;
         const uint32_t values[4] = { move.current, move.previous };
         std::memcpy(mapped.pData, values, sizeof(values));
         context->Unmap(state.object_settings.get(), 0);
         context->Draw(move.count, 0);
      }
      for (int i = 0; i < 2; i++) views[i] = originals[i].get();
      context->VSSetShaderResources(0, 2, views);
      context->PSSetShaderResources(4, 7, no_ps_srvs);
      context->OMSetRenderTargets(0, nullptr, nullptr);
   }

   // Takes the wobble of the jitter out of the edges of a picture, see the shader. It has the size of the scene, or with "focus" also the one of the finished picture. Changes the graphics state
   inline void DrawSteady(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, DeviceState::Steady& steady, ID3D11RenderTargetView* target, bool focus, float dof_size = 0.f)
   {
      com_ptr<ID3D11Resource> resource;
      target->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      D3D11_TEXTURE2D_DESC desc = {};
      if (SUCCEEDED(resource->QueryInterface(&texture))) texture->GetDesc(&desc);
      const bool same_size = desc.Width == state.render_width && desc.Height == state.render_height;
      if (!same_size && !(focus && desc.Width == state.output_width && desc.Height == state.output_height)) return;
      const com_ptr<ID3D11VertexShader> fullscreen_vs = FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
      const com_ptr<ID3D11PixelShader> steady_ps = FindPixelShader(device_data, !focus ? CompileTimeStringHash("BR Steady Effects") : same_size ? CompileTimeStringHash("BR Steady Focus") : CompileTimeStringHash("BR Upscale Steady Focus"));
      const com_ptr<ID3D11PixelShader> back_ps = FindPixelShader(device_data, CompileTimeStringHash("BR Steady Focus Back"));
      if (!fullscreen_vs || !steady_ps || !back_ps) return;
      if (steady.owner.get() != resource.get() || steady.width != desc.Width || steady.height != desc.Height)
      {
         steady = {};
         if (desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1 || (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS) || (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) return;
         const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 1);
         if (FAILED(device->CreateShaderResourceView(resource.get(), &view, &steady.srv))) return;
         const CD3D11_TEXTURE2D_DESC history(focus ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, desc.Width, desc.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         for (int i = 0; i < 2; i++)
         {
            if (FAILED(device->CreateTexture2D(&history, nullptr, &steady.textures[i])) || FAILED(device->CreateShaderResourceView(steady.textures[i].get(), nullptr, &steady.srvs[i])) || FAILED(device->CreateRenderTargetView(steady.textures[i].get(), nullptr, &steady.rtvs[i]))) return;
         }
         steady.owner = resource;
         steady.width = desc.Width;
         steady.height = desc.Height;
      }
      const int now = state.frame & 1;
      Settings settings = state.settings_data;
      settings.dof_scale = (focus && dof_size > 0.f) ? (std::max)(float(desc.Height) / 1080.f * dof_size, 0.01f) : 0.f;
      if (steady.last_frame + 1 != state.frame) settings.has_history = 0.f;
      steady.last_frame = state.frame;
      context->UpdateSubresource(state.settings.get(), 0, nullptr, &settings, 0, 0);
      ID3D11Buffer* const buffer = state.settings.get();
      ID3D11ShaderResourceView* const views[4] = { steady.srv.get(), steady.srvs[1 - now].get(), state.flat_depth_srv[now].get(), state.velocity_srv.get() };
      ID3D11ShaderResourceView* const no_views[4] = {};
      ID3D11SamplerState* const sampler = device_data.sampler_state_linear.get();
      ID3D11RenderTargetView* const history_target = steady.rtvs[now].get();
      const D3D11_VIEWPORT viewport = { 0.f, 0.f, float(steady.width), float(steady.height), 0.f, 1.f };
      context->OMSetRenderTargets(1, &history_target, nullptr);
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      context->OMSetDepthStencilState(device_data.default_depth_stencil_state.get(), 0);
      context->RSSetViewports(1, &viewport);
      context->RSSetState(state.both_sides.get());
      context->IASetInputLayout(nullptr);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      context->GSSetShader(nullptr, nullptr, 0);
      context->PSSetShaderResources(0, 4, views);
      context->PSSetSamplers(0, 1, &sampler);
      context->PSSetConstantBuffers(0, 1, &buffer);
      context->VSSetShader(fullscreen_vs.get(), nullptr, 0);
      context->PSSetShader(steady_ps.get(), nullptr, 0);
      context->Draw(4, 0);
      context->PSSetShaderResources(0, 4, no_views);
      if (focus)
      {
         context->OMSetRenderTargets(1, &target, nullptr);
         context->OMSetBlendState(state.only_alpha.get(), nullptr, 0xFFFFFFFF);
         ID3D11ShaderResourceView* const view = steady.srvs[now].get();
         context->PSSetShaderResources(1, 1, &view);
         context->PSSetShader(back_ps.get(), nullptr, 0);
         context->Draw(4, 0);
         context->PSSetShaderResources(0, 4, no_views);
      }
      else
      {
         context->OMSetRenderTargets(0, nullptr, nullptr);
         context->CopyResource(resource.get(), steady.textures[now].get());
      }
   }

   // After the pass that finds out how much every pixel is out of focus, from the moved depth buffer
   inline void SteadyFocus(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, float dof_size = 1.f)
   {
      if (!IsScheduled(device_data, state) || state.recorder != GetCurrentThreadId()) return;
      com_ptr<ID3D11RenderTargetView> target;
      context->OMGetRenderTargets(1, &target, nullptr);
      if (!target) return;
      const KeepGeometryShader geometry_shader(context);
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      graphics_state.Cache(context, device_data.uav_max_count);
      DrawSteady(device, context, device_data, state, state.focus_steady, target.get(), true, dof_size);
      graphics_state.Restore(context);
   }

   // So that nothing DLSS reads or writes is bound somewhere. All of this is part of what "DrawStateStack" keeps
   inline void Unbind(ID3D11DeviceContext* context, const DeviceData& device_data)
   {
      ID3D11ShaderResourceView* const no_views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
      ID3D11UnorderedAccessView* const no_writes[D3D11_1_UAV_SLOT_COUNT] = {};
      context->OMSetRenderTargets(0, nullptr, nullptr);
      context->PSSetShaderResources(0, UINT(std::size(no_views)), no_views);
      context->CSSetShaderResources(0, UINT(std::size(no_views)), no_views);
      context->CSSetUnorderedAccessViews(0, device_data.uav_max_count, no_writes, nullptr);
   }

   // Feed this every buffer that the game maps. The hook of ReShade doesn't tell the context, null is fine then: what counts is the thread
   inline void OnMapBuffer(ID3D11DeviceContext* context, ID3D11Resource* resource, D3D11_MAP map_type, DeviceState& state)
   {
      const bool append = map_type == D3D11_MAP_WRITE_NO_OVERWRITE;
      if (!append && map_type != D3D11_MAP_WRITE_DISCARD) return;
      auto* const buffer = static_cast<ID3D11Buffer*>(resource);
      const uint64_t bit = 1ull << ((reinterpret_cast<uint64_t>(buffer) >> 4) * 0x9E3779B97F4A7C15ull >> 58);
      if (!append && (state.appended_filter.load(std::memory_order_relaxed) & bit) == 0) return; // Constants, nearly always
      if (context && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
      const DWORD thread = GetCurrentThreadId();
      const std::lock_guard lock(state.mapped_mutex);
      for (DeviceState::MappedBuffer& item : state.mapped)
      {
         if (item.thread != thread || item.buffer.get() != buffer) continue;
         item.appended |= append;
         return;
      }
      if (append)
      {
         D3D11_BUFFER_DESC desc;
         buffer->GetDesc(&desc);
         if (desc.Usage != D3D11_USAGE_DYNAMIC) return; // ReShade has the same flag for "D3D11_MAP_WRITE"
         if (state.appended_buffers.size() >= 256) state.appended_buffers.clear(), state.appended_filter = 0;
         state.appended_buffers.insert(buffer);
         state.appended_filter |= bit;
      }
      else if (!state.appended_buffers.contains(buffer)) return;
      state.mapped.push_back({ thread, buffer, append, state.presents });
   }

   // For "reshade::addon_event::map_buffer_region"
   inline void OnMapBufferRegion(reshade::api::resource resource, reshade::api::map_access access, DeviceState& state)
   {
      if (access == reshade::api::map_access::write_only) OnMapBuffer(nullptr, reinterpret_cast<ID3D11Resource*>(resource.handle), D3D11_MAP_WRITE_NO_OVERWRITE, state);
      else if (access == reshade::api::map_access::write_discard) OnMapBuffer(nullptr, reinterpret_cast<ID3D11Resource*>(resource.handle), D3D11_MAP_WRITE_DISCARD, state);
   }

   // In every list of commands, the first time that a buffer is mapped has to throw away what it has. The game doesn't know that a new list has started, and goes on filling its buffers: that would fail.
   // What it wrote into them before the cut is gone for draws after the cut. Games fill and draw piece by piece, so there should be none
   inline void RepairBuffers(ID3D11DeviceContext* context, DeviceState& state)
   {
      const DWORD thread = GetCurrentThreadId();
      const std::lock_guard lock(state.mapped_mutex);
      for (const DeviceState::MappedBuffer& item : state.mapped)
      {
         if (item.thread != thread) continue;
         D3D11_BUFFER_DESC desc;
         item.buffer->GetDesc(&desc);
         if (!item.appended && (desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)) == 0) continue; // Thrown away in this list, but appended to in others: the next piece could follow. Never for constants, they stay valid
         D3D11_MAPPED_SUBRESOURCE mapped;
         if (FAILED(context->Map(item.buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) continue;
         context->Unmap(item.buffer.get(), 0);
         repaired_buffers++;
      }
   }

   // Runs DLSS on the immediate context. Changes the state
   inline bool Upscale(ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, const DeferredJob& job)
   {
      SR::InstanceData* const instance = device_data.GetSRInstanceData();
      const bool reset = job.reset || state.history_frame + 1 != job.frame_index || state.history_type != device_data.sr_type; // Something in between can have gone wrong after this was recorded
      bool success = instance && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
      if (success)
      {
         SR::SettingsData settings;
         settings.output_width = job.output_width;
         settings.output_height = job.output_height;
         settings.render_width = job.render_width;
         settings.render_height = job.render_height;
         settings.hdr = true;
         settings.auto_exposure = false; // The game's own exposure is always 0.9 or 1.2, so the scene already is about as bright as the picture. Automatic exposure was never better in tests, and worse in dark scenes
         settings.render_preset = dlss_render_preset;
         // FSR 4 refuses to run ("ffxDispatch" error 6) without either automatic exposure or a texture with the exposure. DLSS and FSR 3 take none as 1. Core drops the texture when None is picked
         if (device_data.sr_type == SR::Type::FSR_4 && !device_data.sr_exposure)
         {
            com_ptr<ID3D11Device> device;
            context->GetDevice(&device);
            const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE);
            const D3D11_SUBRESOURCE_DATA data = { &device_data.sr_exposure_texture_value, sizeof(float), 0 };
            success = SUCCEEDED(device->CreateTexture2D(&desc, &data, &device_data.sr_exposure));
         }
         auto& implementation = sr_implementations[device_data.sr_type];
         success = success && implementation->UpdateSettings(instance, context, settings);
         if (success)
         {
            SR::SuperResolutionImpl::DrawData draw_data;
            draw_data.reset = reset;
            draw_data.source_color = job.source_color.get();
            draw_data.output_color = job.output_color.get();
            draw_data.motion_vectors = job.motion_vectors.get();
            draw_data.depth_buffer = job.depth_buffer.get();
            draw_data.bias_mask = job.bias_mask.get();
            if (device_data.sr_type == SR::Type::FSR_4) draw_data.exposure = device_data.sr_exposure.get();
            draw_data.render_width = job.render_width;
            draw_data.render_height = job.render_height;
            draw_data.jitter_x = job.jitter_x;
            draw_data.jitter_y = job.jitter_y;
            draw_data.vert_fov = job.fov;
            draw_data.near_plane = job.near_plane;
            draw_data.far_plane = job.far_plane;
            draw_data.frame_index = job.frame_index;
            success = implementation->Draw(instance, context, draw_data);
            if (success) state.jitter_phases = implementation->GetJitterPhases(instance);
         }
      }
      if (success)
      {
         state.history_frame = job.frame_index;
         state.history_type = device_data.sr_type;
         state.failures = 0;
         device_data.has_drawn_sr = device_data.taa_detected = true; // For the sign in the menu
         frames++;
         if (reset) resets++;
         FrameGeneration::SetScene({ job.motion_vectors, job.depth_buffer, job.motion_vectors_srv, job.depth_srv, job.render_width, job.render_height, job.jitter_x, job.jitter_y, job.fov, job.near_plane, job.far_plane, job.frame_index, reset, job.camera,
            FindComputeShader(device_data, CompileTimeStringHash("BR Frame Generation Interface")),
            FindComputeShader(device_data, CompileTimeStringHash("BR Frame Generation Encode PQ")),
            FindComputeShader(device_data, CompileTimeStringHash("BR Frame Generation Decode PQ")),
            FindComputeShader(device_data, CompileTimeStringHash("BR Frame Generation Dilate")) });
      }
      else
      {
         state.history_frame = UINT64_MAX;
         if (IsWanted(device_data, state) && ++state.failures >= max_failures) // Not if it was turned off after the frame was recorded
         {
            state.disabled_after_failures = true;
            reshade::log::message(reshade::log::level::warning, "Blue Reflection: Super Resolution failed too often, DLAA stays off until another one is chosen");
         }
      }
      state.last_succeeded = success;
#if DEVELOPMENT
      if (success && FrameSnapshot::IsRecording() && job.output_color)
      {
         com_ptr<ID3D11Device> dev;
         context->GetDevice(&dev);
         com_ptr<ID3D11Texture2D> out_tex;
         if (dev && SUCCEEDED(job.output_color->QueryInterface(&out_tex)))
            FrameSnapshot::SaveTexture2D(dev.get(), context, out_tex.get(), "dlaa_output");
      }
      ID3D11Resource* const notify = job.notify_resource ? job.notify_resource.get() : job.source_color.get();
      static constexpr GUID velocity_guid = { 0x6c1f5c2e, 0x0f6b, 0x4b57, { 0x9a, 0x41, 0x3e, 0x2d, 0x8b, 0x70, 0x55, 0x1a } }; // For the tests
      if (notify) notify->SetPrivateDataInterface(velocity_guid, success ? job.motion_vectors.get() : nullptr);
      static constexpr GUID info_guid = { 0x6c1f5c2e, 0x0f6b, 0x4b57, { 0x9a, 0x41, 0x3e, 0x2d, 0x8b, 0x70, 0x55, 0x1b } };
      const float info[4] = { job.jitter_x, job.jitter_y, reset ? 1.f : 0.f, success ? 1.f : 0.f };
      if (notify) notify->SetPrivateData(info_guid, sizeof(info), info);
#endif
      return success;
   }

   // Right after the first pass of the post processing. Its target has the finished scene, and gets the cleaned one. On a deferred context the cleaned one is made later, but what follows can already use it
   inline bool Run(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, ID3D11ShaderResourceView* dxr_dyn_srv = nullptr, const FadedLines& faded_lines = {})
   {
      const DWORD recorder = state.recorder;
      if (state.done || (recorder != 0 && recorder != GetCurrentThreadId())) return false;
      state.done = true;
      if (recorder == 0 || !IsWanted(device_data, state) || !state.depth || !state.Current().has_camera) return false;
      com_ptr<ID3D11RenderTargetView> target;
      context->OMGetRenderTargets(1, &target, nullptr);
      if (!device_data.GetSRInstanceData() || !target) return false;
      com_ptr<ID3D11Resource> scene;
      target->GetResource(&scene);
      com_ptr<ID3D11Texture2D> texture;
      D3D11_TEXTURE2D_DESC desc = {};
      if (SUCCEEDED(scene->QueryInterface(&texture))) texture->GetDesc(&desc);
      if (desc.SampleDesc.Count != 1 || (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS) || (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) return false;
      com_ptr<ID3D11ShaderResourceView> unfinished; // What the game's pass read
      context->PSGetShaderResources(0, 1, &unfinished);
      const bool has_unfinished = HasSize(unfinished.get(), state.render_width, state.render_height);
      const bool native = desc.Width == state.render_width && desc.Height == state.render_height;
      if (!native) // The rest of the frame is larger than the scene: the pass enlarged it, DLSS needs it as it was
      {
         const bool larger = desc.Width > state.render_width && desc.Height > state.render_height && RenderScale::IsOutput(desc);
         if (!RenderScale::IsActive() || !larger || !has_unfinished) return false;
      }
      const com_ptr<ID3D11VertexShader> fullscreen_vs = FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
      const com_ptr<ID3D11VertexShader> object_vs = FindVertexShader(device_data, CompileTimeStringHash("BR Velocity Object VS"));
      const com_ptr<ID3D11PixelShader> world_ps = FindPixelShader(device_data, CompileTimeStringHash("BR Velocity World"));
      const com_ptr<ID3D11PixelShader> object_ps = FindPixelShader(device_data, CompileTimeStringHash("BR Velocity Object PS"));
      const com_ptr<ID3D11PixelShader> edge_ps = FindPixelShader(device_data, CompileTimeStringHash("BR DLAA Edge"));
      const com_ptr<ID3D11PixelShader> lag_ps = FindPixelShader(device_data, CompileTimeStringHash("BR DLAA Lag"));
      const com_ptr<ID3D11PixelShader> output_ps = FindPixelShader(device_data, native ? CompileTimeStringHash("BR DLAA Output") : CompileTimeStringHash("BR Upscale Output"));
      state.output_width = desc.Width;
      state.output_height = desc.Height;
      const bool resized = !HasTextures(state);
      if (!fullscreen_vs || !object_vs || !world_ps || !object_ps || !edge_ps || !lag_ps || !output_ps || !CreateResources(device, state)) return false; // Still compiling, or a depth buffer that can't be read

      DeviceState::Frame& current = state.Current();
      const DeviceState::Frame& previous = state.Previous();
      const Lens lens = GetLens(current.camera);
      const bool requested = state.reset_requested.exchange(false) | device_data.force_reset_sr.exchange(false);
      bool reset = resized || !state.scheduled_before || requested || !previous.has_camera;
      double inverse[16], reproject[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
      if (!reset)
      {
         if (!Invert(current.camera, inverse))
         {
            reset = true;
         }
         else
         {
            Multiply(inverse, previous.camera, reproject);
            // Another scene also has other objects
            const size_t draws = (std::min)(current.draws.size(), previous.draws.size());
            reset = IsCut(current.camera, previous.camera, reproject) || (draws >= 20 && state.matched * 4 < draws);
         }
      }
      if (reset) DepthOfField::NotifyCameraCut();
      Settings settings = {};
      for (int i = 0; i < 16; i++) settings.reproject[i] = float(reproject[i]);
      settings.size[0] = float(state.render_width);
      settings.size[1] = float(state.render_height);
      settings.output_size[0] = float(state.output_width);
      settings.output_size[1] = float(state.output_height);
      settings.scale[0] = settings.size[0] / settings.output_size[0];
      settings.scale[1] = settings.size[1] / settings.output_size[1];
      settings.jitter[0] = state.jitter ? state.jitter_x : 0.f;
      settings.jitter[1] = state.jitter ? state.jitter_y : 0.f;
      current.jitter_x = settings.jitter[0];
      current.jitter_y = settings.jitter[1];
      settings.prev_jitter[0] = previous.jitter_x;
      settings.prev_jitter[1] = previous.jitter_y;
      const Lens prev_lens = (!reset && previous.has_camera) ? GetLens(previous.camera) : lens;
      settings.infinity = float(lens.infinity);
      settings.prev_infinity = float(prev_lens.valid ? prev_lens.infinity : lens.infinity);
      settings.has_history = reset ? 0.f : 1.f;
      state.settings_data = settings;
      if (reset) state.moves.clear();

      const KeepGeometryShader geometry_shader(context);
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(context, device_data.uav_max_count);
      compute_state.Cache(context, device_data.uav_max_count);
      GpuProfiler::MarkD3D11(context, GpuProfiler::M11_DlaaVelStart);
      DrawVelocity(context, device_data, state, settings, fullscreen_vs.get(), world_ps.get(), object_vs.get(), object_ps.get(), dxr_dyn_srv, faded_lines);
      if (native && (settings.jitter[0] < 0.f || settings.jitter[1] < 0.f) && has_unfinished)
      {
         ID3D11ShaderResourceView* const view = unfinished.get();
         ID3D11RenderTargetView* const rtv = target.get();
         const D3D11_VIEWPORT whole = { 0.f, 0.f, settings.size[0], settings.size[1], 0.f, 1.f }, sides[2] = { { settings.size[0] - 1.f, 0.f, 1.f, settings.size[1], 0.f, 1.f }, { 0.f, settings.size[1] - 1.f, settings.size[0], 1.f, 0.f, 1.f } };
         context->OMSetRenderTargets(1, &rtv, nullptr);
         context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
         context->PSSetShaderResources(0, 1, &view);
         context->VSSetShader(fullscreen_vs.get(), nullptr, 0);
         context->PSSetShader(edge_ps.get(), nullptr, 0);
         for (int i = 0; i < 2; i++)
         {
            if (settings.jitter[i] >= 0.f) continue;
            context->RSSetViewports(1, &sides[i]);
            context->Draw(4, 0);
         }
         context->RSSetViewports(1, &whole);
      }
      if (!native) // What the game's pass does, but in the size of the scene
      {
         ID3D11ShaderResourceView* const view = unfinished.get();
         ID3D11RenderTargetView* const rtv = state.pre_dlaa_rtv.get();
         const D3D11_VIEWPORT whole = { 0.f, 0.f, settings.size[0], settings.size[1], 0.f, 1.f };
         context->OMSetRenderTargets(1, &rtv, nullptr);
         context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
         context->RSSetViewports(1, &whole);
         context->PSSetShaderResources(0, 1, &view);
         context->VSSetShader(fullscreen_vs.get(), nullptr, 0);
         context->PSSetShader(edge_ps.get(), nullptr, 0);
         context->Draw(4, 0);
      }
      Unbind(context, device_data);

      com_ptr<ID3D11Resource> raw_source;
      if (native) raw_source = scene;
      else unfinished->GetResource(&raw_source);
      if (native && raw_source && state.pre_dlaa)
         context->CopyResource(state.pre_dlaa.get(), raw_source.get());

      const int cur_d = int(state.frame & 1u);
      DeferredJob job;
      job.source_color = state.pre_dlaa ? com_ptr<ID3D11Resource>(state.pre_dlaa.get()) : raw_source;
      job.notify_resource = raw_source;
      job.output_color = state.output.get();
      job.motion_vectors = state.velocity.get();
      job.depth_buffer = state.flat_depth[cur_d].get();
      job.motion_vectors_srv = state.velocity_srv.get();
      job.depth_srv = state.flat_depth_srv[cur_d].get();
      job.bias_mask = state.bias_mask.get();
      job.render_width = state.render_width;
      job.render_height = state.render_height;
      job.output_width = state.output_width;
      job.output_height = state.output_height;
      job.jitter_x = settings.jitter[0];
      job.jitter_y = settings.jitter[1];
      job.reset = reset;
      job.fov = float(2.0 * std::atan(1.0 / lens.zoom));
      job.near_plane = float(lens.near_plane);
      job.far_plane = float(lens.far_plane);
      job.camera = FrameGeneration::DeriveCameraFrame(current.camera, reproject, !reset, job.near_plane, job.far_plane, job.fov, float(state.output_width) / float((std::max)(state.output_height, 1u)));
      job.frame_index = state.frame;
      job.context = context;
      job.queued_at = state.presents;
#if DEVELOPMENT
      if (FrameSnapshot::IsRecording())
      {
         com_ptr<ID3D11Texture2D> src_tex;
         if (job.source_color && SUCCEEDED(job.source_color->QueryInterface(&src_tex)))
            FrameSnapshot::SaveTexture2D(device, context, src_tex.get(), "dlaa_input");
         if (state.velocity)
            FrameSnapshot::SaveTexture2D(device, context, state.velocity.get(), "dlaa_velocity");
      }
#endif
      bool scheduled;
      if (context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) scheduled = Upscale(context, device_data, state, job);
      else
      {
         state.splitting_thread.store(GetCurrentThreadId(), std::memory_order_release);
         scheduled = SUCCEEDED(context->FinishCommandList(TRUE, &job.partial)) && job.partial; // The state stays as it is
         state.splitting_thread.store(0, std::memory_order_release);
         if (scheduled)
         {
            RepairBuffers(context, state);
            const std::lock_guard lock(state.jobs_mutex);
            state.jobs.push_back(std::move(job));
            state.job_count = uint32_t(state.jobs.size());
         }
      }
      if (scheduled)
      {
         // lag_ps averages (DLAA - pre_dlaa) over 8x8 pixels so output_ps removes smooth fog lag without putting jitter flicker back into foliage/textured edges.
         // output_ps writes DLAA output into target without what lags behind in it: strictly where something moves (t3=velocity) or was just uncovered (t6=bias_mask),
         // while what stands still keeps the output as it is. t1=pre_dlaa, t7=wide_lag.
         {
            ID3D11Buffer* const cb0 = state.settings.get();
            ID3D11SamplerState* const linear = device_data.sampler_state_linear.get();
            ID3D11ShaderResourceView* const lag_srvs[2] = { state.output_srv.get(), state.pre_dlaa_srv.get() };
            ID3D11ShaderResourceView* const no_srvs[8] = {};
            ID3D11RenderTargetView* const lag_rtv = state.wide_lag_rtv.get();
            const D3D11_VIEWPORT lag_vp = { 0.f, 0.f, float(state.wide_lag_width), float(state.wide_lag_height), 0.f, 1.f };
            context->OMSetRenderTargets(1, &lag_rtv, nullptr);
            context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            context->OMSetDepthStencilState(device_data.default_depth_stencil_state.get(), 0);
            context->RSSetViewports(1, &lag_vp);
            context->RSSetState(state.both_sides.get());
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            context->GSSetShader(nullptr, nullptr, 0);
            context->VSSetShader(fullscreen_vs.get(), nullptr, 0);
            context->PSSetConstantBuffers(0, 1, &cb0);
            context->PSSetSamplers(0, 1, &linear);
            context->PSSetShader(lag_ps.get(), nullptr, 0);
            context->PSSetShaderResources(0, 2, lag_srvs);
            context->Draw(4, 0);
            context->PSSetShaderResources(0, 2, no_srvs);

            ID3D11RenderTargetView* const out_rtv = target.get();
            ID3D11ShaderResourceView* const out_srvs[8] = { state.output_srv.get(), state.pre_dlaa_srv.get(), nullptr, state.velocity_srv.get(), nullptr, nullptr, state.bias_mask_srv.get(), state.wide_lag_srv.get() };
            const D3D11_VIEWPORT out_vp = { 0.f, 0.f, float(state.output_width), float(state.output_height), 0.f, 1.f };
            context->OMSetRenderTargets(1, &out_rtv, nullptr);
            context->OMSetBlendState(state.no_alpha.get(), nullptr, 0xFFFFFFFF);
            context->RSSetViewports(1, &out_vp);
            context->PSSetShader(output_ps.get(), nullptr, 0);
            context->PSSetShaderResources(0, 8, out_srvs);
            context->Draw(4, 0);
            context->PSSetShaderResources(0, 8, no_srvs);
         }
         if (state.effects) DrawSteady(device, context, device_data, state, state.effects_steady, state.effects.get(), false);
         GpuProfiler::MarkD3D11(context, GpuProfiler::M11_PostFxStart);
      }
      graphics_state.Restore(context);
      compute_state.Restore(context);
      state.scheduled = scheduled;
      return scheduled;
   }

   // Dressing Room backdrop matte: redirects depth-tested post-composite menu backdrop draws (0xE2A52FDE, depth read-only, far Z)
   // offscreen so they don't overwrite DLAA's anti-aliased character silhouette with a binary jittered depth edge!
   inline void ResolveBackdropMatte(ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, ID3D11RenderTargetView* hdr_sidecar_rtv = nullptr)
   {
      auto& bm = state.backdrop;
      if (!bm.active) return;
      bm.active = false;
      const auto clear_targets = [&]()
      {
         bm.target_rtv = nullptr;
         bm.target_res = nullptr;
      };
      if (!bm.target_rtv || !bm.fg_srv || !bm.bg_srv || !bm.cov_steady_srv)
      {
         clear_targets();
         return;
      }
      const com_ptr<ID3D11VertexShader> fullscreen_vs = FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
      const bool same_size = bm.width == state.render_width && bm.height == state.render_height;
      const com_ptr<ID3D11PixelShader> resolve_ps = FindPixelShader(device_data, same_size ? CompileTimeStringHash("BR Backdrop Resolve") : CompileTimeStringHash("BR Upscale Backdrop Resolve"));
      const com_ptr<ID3D11PixelShader> hdr_ps = FindPixelShader(device_data, same_size ? CompileTimeStringHash("BR Backdrop HDR") : CompileTimeStringHash("BR Upscale Backdrop HDR"));
      if (!fullscreen_vs || !resolve_ps)
      {
         clear_targets();
         return;
      }
      const KeepGeometryShader geometry_shader(context);
      DrawStateStack<DrawStateStackType::FullGraphics> gstack;
      gstack.Cache(context, device_data.uav_max_count);
      ID3D11RenderTargetView* const rtv = bm.target_rtv.get();
      ID3D11ShaderResourceView* const srvs[7] = { bm.fg_srv.get(), bm.bg_srv.get(), nullptr, nullptr, nullptr, nullptr, bm.cov_steady_srv.get() };
      ID3D11ShaderResourceView* const no_srvs[7] = {};
      const D3D11_VIEWPORT vp = { 0.f, 0.f, float(bm.width), float(bm.height), 0.f, 1.f };
      context->OMSetRenderTargets(1, &rtv, nullptr);
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      context->OMSetDepthStencilState(device_data.default_depth_stencil_state.get(), 0);
      context->RSSetViewports(1, &vp);
      context->RSSetState(state.both_sides.get());
      context->IASetInputLayout(nullptr);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      context->GSSetShader(nullptr, nullptr, 0);
      context->VSSetShader(fullscreen_vs.get(), nullptr, 0);
      context->PSSetShader(resolve_ps.get(), nullptr, 0);
      ID3D11SamplerState* const sampler = device_data.sampler_state_linear.get();
      context->PSSetSamplers(0, 1, &sampler);
      context->PSSetShaderResources(0, 7, srvs);
      context->Draw(4, 0);
      if (hdr_sidecar_rtv && hdr_ps && state.mul_alpha)
      {
         context->OMSetRenderTargets(1, &hdr_sidecar_rtv, nullptr);
         context->OMSetBlendState(state.mul_alpha.get(), nullptr, 0xFFFFFFFF);
         context->PSSetShader(hdr_ps.get(), nullptr, 0);
         context->Draw(4, 0);
      }
      context->PSSetShaderResources(0, 7, no_srvs);
      gstack.Restore(context);
      clear_targets();
   }

   inline bool IsFarBackdropQuad(ID3D11DeviceContext* context)
   {
      com_ptr<ID3D11Buffer> vs_cb0;
      context->VSGetConstantBuffers(0, 1, &vs_cb0);
      float cb[36] = {}; // cDiff (0..3), cAmb (4..7), mW2P (8..23, offset 32), mL2W[3] (24..35, offset 96)
      if (!vs_cb0 || !ConstantWatch::Get(vs_cb0.get(), sizeof(cb), cb)) return false;
      const float* const mW2P = cb + 8;
      const float* const mL2W = cb + 24;
      const auto project_z = [&](float lx, float ly, float& out_z) -> bool
      {
         const float wx = mL2W[0] * lx + mL2W[1] * ly + mL2W[3];
         const float wy = mL2W[4] * lx + mL2W[5] * ly + mL2W[7];
         const float wz = mL2W[8] * lx + mL2W[9] * ly + mL2W[11];
         const float cz = wx * mW2P[2] + wy * mW2P[6] + wz * mW2P[10] + mW2P[14];
         const float cw = wx * mW2P[3] + wy * mW2P[7] + wz * mW2P[11] + mW2P[15];
         if (!std::isfinite(cw) || std::fabs(cw) < 1e-6f) return false;
         out_z = cz / cw;
         return std::isfinite(out_z);
      };
      float z0 = 0.f, z1 = 0.f, z2 = 0.f;
      if (!project_z(0.f, 0.f, z0) || !project_z(1.f, 0.f, z1) || !project_z(0.f, 1.f, z2)) return false;
      // Standard D3D11 [0..1] depth where 0 = near and 1 = far; only redirect far backdrop quads (z >= 0.99)
      return z0 >= 0.99f && z1 >= 0.99f && z2 >= 0.99f;
   }

   // "enlarged_depth": what is bound instead of the scene's depth buffer if the scene is smaller
   inline bool HandleBackdropMatte(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, const ID3D11Resource* enlarged_depth, uint32_t shader_hash, bool post_composite_drawn, std::function<void()>* original_draw, ID3D11RenderTargetView* hdr_sidecar_rtv = nullptr, const FadedLines& faded_lines = {})
   {
      constexpr uint32_t dressing_backdrop_hash = 0xE2A52FDEu;
      bool matches = false;
      com_ptr<ID3D11RenderTargetView> cur_rtv;
      com_ptr<ID3D11DepthStencilView> cur_dsv;
      com_ptr<ID3D11DepthStencilState> cur_dss;
      UINT cur_sref = 0;
      if (post_composite_drawn && shader_hash == dressing_backdrop_hash && IsScheduled(device_data, state) && state.depth && state.depth_srv && original_draw)
      {
         context->OMGetRenderTargets(1, &cur_rtv, &cur_dsv);
         if (cur_rtv && cur_dsv)
         {
            com_ptr<ID3D11Resource> dsv_res;
            cur_dsv->GetResource(&dsv_res);
            if (dsv_res.get() == state.depth.get() || (enlarged_depth && dsv_res.get() == enlarged_depth))
            {
               context->OMGetDepthStencilState(&cur_dss, &cur_sref);
               D3D11_DEPTH_STENCIL_DESC ddesc = { TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS };
               if (cur_dss) cur_dss->GetDesc(&ddesc);
               if (ddesc.DepthEnable && ddesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO && IsFarBackdropQuad(context))
                  matches = true;
            }
         }
      }

      if (!matches)
      {
         if (state.backdrop.active) ResolveBackdropMatte(context, device_data, state, hdr_sidecar_rtv);
         return false;
      }

      auto& bm = state.backdrop;
      if (bm.active && bm.target_rtv.get() != cur_rtv.get())
         ResolveBackdropMatte(context, device_data, state, hdr_sidecar_rtv);

      if (!bm.active)
      {
         // Pre-validate all shaders & resources required by coverage stabilization and ResolveBackdropMatte BEFORE redirecting any draw
         const com_ptr<ID3D11VertexShader> fullscreen_vs = FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
         const com_ptr<ID3D11PixelShader> cov_ps = FindPixelShader(device_data, CompileTimeStringHash("BR Backdrop Cov"));
         const com_ptr<ID3D11PixelShader> resolve_ps = FindPixelShader(device_data, CompileTimeStringHash("BR Backdrop Resolve"));
         const com_ptr<ID3D11PixelShader> steady_focus_ps = FindPixelShader(device_data, CompileTimeStringHash("BR Steady Focus"));
         const com_ptr<ID3D11PixelShader> steady_back_ps = FindPixelShader(device_data, CompileTimeStringHash("BR Steady Focus Back"));
         if (!fullscreen_vs || !cov_ps || !resolve_ps || !steady_focus_ps || !steady_back_ps
            || !state.settings || !state.flat_depth_srv[state.frame & 1u] || !state.velocity_srv || !state.only_alpha || !state.both_sides)
            return false;

         com_ptr<ID3D11Resource> rt_res;
         cur_rtv->GetResource(&rt_res);
         com_ptr<ID3D11Texture2D> rt_tex;
         D3D11_TEXTURE2D_DESC td = {};
         if (!rt_res || FAILED(rt_res->QueryInterface(&rt_tex))) return false;
         rt_tex->GetDesc(&td);
         if (td.Width != state.output_width || td.Height != state.output_height || td.SampleDesc.Count != 1) return false;

         if (bm.width != td.Width || bm.height != td.Height || bm.cov_width != state.render_width || bm.cov_height != state.render_height || bm.format != td.Format || !bm.fg_tex || !bm.bg_tex || !bm.cov_raw_tex)
         {
            bm = {};
            const CD3D11_TEXTURE2D_DESC fg_desc(td.Format, td.Width, td.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE);
            const CD3D11_TEXTURE2D_DESC bg_desc(td.Format, td.Width, td.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
            const CD3D11_TEXTURE2D_DESC cov_desc(DXGI_FORMAT_R16G16B16A16_FLOAT, state.render_width, state.render_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
            if (FAILED(device->CreateTexture2D(&fg_desc, nullptr, &bm.fg_tex)) || FAILED(device->CreateShaderResourceView(bm.fg_tex.get(), nullptr, &bm.fg_srv))
               || FAILED(device->CreateTexture2D(&bg_desc, nullptr, &bm.bg_tex)) || FAILED(device->CreateShaderResourceView(bm.bg_tex.get(), nullptr, &bm.bg_srv)) || FAILED(device->CreateRenderTargetView(bm.bg_tex.get(), nullptr, &bm.bg_rtv))
               || FAILED(device->CreateTexture2D(&cov_desc, nullptr, &bm.cov_raw_tex)) || FAILED(device->CreateShaderResourceView(bm.cov_raw_tex.get(), nullptr, &bm.cov_raw_srv)) || FAILED(device->CreateRenderTargetView(bm.cov_raw_tex.get(), nullptr, &bm.cov_raw_rtv)))
               return false;
            bm.width = td.Width; bm.height = td.Height; bm.cov_width = state.render_width; bm.cov_height = state.render_height; bm.format = td.Format;
         }

         context->CopyResource(bm.fg_tex.get(), rt_res.get());
         context->CopyResource(bm.bg_tex.get(), rt_res.get());

         // Build raw coverage alpha (including depthless faded SteadyOutlines) in cov_raw_tex and temporally stabilize against DLAA jitter using DrawSteady!
         {
            const KeepGeometryShader gs_keep(context);
            DrawStateStack<DrawStateStackType::FullGraphics> gstack;
            gstack.Cache(context, device_data.uav_max_count);
            const bool bind_faded = faded_lines.depth && faded_lines.color && faded_lines.width == state.render_width && faded_lines.height == state.render_height;
            Settings cs = state.settings_data;
            cs.has_faded_lines = !bind_faded ? 0.f : (faded_lines.has_stencil && faded_lines.stencil ? 2.f : 1.f);
            context->UpdateSubresource(state.settings.get(), 0, nullptr, &cs, 0, 0);
            ID3D11RenderTargetView* const cov_rtv = bm.cov_raw_rtv.get();
            ID3D11ShaderResourceView* const cov_srvs[11] = {
               state.depth_srv.get(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
               bind_faded ? faded_lines.depth : nullptr,
               (bind_faded && faded_lines.has_stencil) ? faded_lines.stencil : nullptr,
               bind_faded ? faded_lines.color : nullptr
            };
            ID3D11ShaderResourceView* const no_srvs[11] = {};
            ID3D11Buffer* const sbuf = state.settings.get();
            const D3D11_VIEWPORT vp = { 0.f, 0.f, float(state.render_width), float(state.render_height), 0.f, 1.f };
            context->OMSetRenderTargets(1, &cov_rtv, nullptr);
            context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            context->OMSetDepthStencilState(device_data.default_depth_stencil_state.get(), 0);
            context->RSSetViewports(1, &vp);
            context->RSSetState(state.both_sides.get());
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            context->GSSetShader(nullptr, nullptr, 0);
            context->VSSetShader(fullscreen_vs.get(), nullptr, 0);
            context->PSSetShader(cov_ps.get(), nullptr, 0);
            context->PSSetConstantBuffers(0, 1, &sbuf);
            context->PSSetShaderResources(0, 11, cov_srvs);
            context->Draw(4, 0);
            context->PSSetShaderResources(0, 11, no_srvs);
            DrawSteady(device, context, device_data, state, state.backdrop_steady, cov_rtv, true);
            bm.cov_steady_srv = state.backdrop_steady.srvs[state.frame & 1u];
            gstack.Restore(context);
         }
         if (!bm.cov_steady_srv || !bm.fg_srv || !bm.bg_srv || !bm.bg_rtv) return false;
         bm.target_rtv = cur_rtv;
         bm.target_res = rt_res;
         bm.active = true;
      }

      bm.last_used_present = state.presents.load(std::memory_order_relaxed);
      // Redirect backdrop draw into bg_rtv with depth testing OFF
      ID3D11RenderTargetView* const bg_rtv = bm.bg_rtv.get();
      context->OMSetRenderTargets(1, &bg_rtv, nullptr);
      context->OMSetDepthStencilState(device_data.default_depth_stencil_state.get(), 0);
      (*original_draw)();
      ID3D11RenderTargetView* const orig_rtv = cur_rtv.get();
      context->OMSetRenderTargets(1, &orig_rtv, cur_dsv.get());
      context->OMSetDepthStencilState(cur_dss.get(), cur_sref);
      return true;
   }

   // The game finished a list of commands. On the thread that recorded it, before anybody can execute it
   inline void OnFinishCommandList(ID3D11DeviceContext* deferred_context, ID3D11CommandList* remainder_list, DeviceState& state)
   {
      const DWORD thread = GetCurrentThreadId();
      if (state.splitting_thread.load(std::memory_order_acquire) == thread) return; // Our own partial split: keep state.mapped intact for RepairBuffers!
      state.finish_seen = true;
      {
         const std::lock_guard lock(state.mapped_mutex);
         std::erase_if(state.mapped, [thread](const DeviceState::MappedBuffer& item) { return item.thread == thread; });
      }
      if (state.job_count == 0) return;
      const std::lock_guard lock(state.jobs_mutex);
      for (DeferredJob& job : state.jobs)
      {
         if (job.context == deferred_context && !job.remainder) job.remainder = remainder_list;
      }
   }

   // When DLSS failed for a smaller scene, but the rest of the frame already reads its output. Changes the graphics state
   inline void Enlarge(ID3D11DeviceContext* context, DeviceData& device_data, const DeferredJob& job)
   {
      const com_ptr<ID3D11VertexShader> vs = FindVertexShader(device_data, CompileTimeStringHash("Scale VS"));
      const com_ptr<ID3D11PixelShader> ps = FindPixelShader(device_data, CompileTimeStringHash("Scale PS"));
      com_ptr<ID3D11Device> device;
      context->GetDevice(&device);
      com_ptr<ID3D11ShaderResourceView> source;
      com_ptr<ID3D11RenderTargetView> target;
      if (!vs || !ps || FAILED(device->CreateShaderResourceView(job.source_color.get(), nullptr, &source)) || FAILED(device->CreateRenderTargetView(job.output_color.get(), nullptr, &target))) return;
      DrawCustomPixelShader(context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), device_data.sampler_state_linear.get(), vs.get(), ps.get(), source.get(), target.get(), job.output_width, job.output_height, true, "BR Enlarge");
      Unbind(context, device_data);
   }

   // The game is about to execute a list of commands. If "Run()" cut off its first part: executes that, then DLSS. True if so
   inline bool OnExecuteSecondaryCommandList(ID3D11DeviceContext* immediate_context, ID3D11CommandList* secondary_list, DeviceData& device_data, DeviceState& state)
   {
      if (state.job_count == 0) return false;
      DeferredJob job;
      {
         const std::lock_guard lock(state.jobs_mutex);
         auto found = std::find_if(state.jobs.begin(), state.jobs.end(), [&](const DeferredJob& item) { return item.remainder.get() == secondary_list; });
         // Without the hook for finished lists nobody knows whose rest this is, but with a single one it's clear. With the hook, that one is still being recorded, and this is another list
         if (found == state.jobs.end() && !state.finish_seen && state.jobs.size() == 1 && state.jobs[0].partial.get() != secondary_list) found = state.jobs.begin();
         if (found == state.jobs.end()) return false;
         job = std::move(*found);
         state.jobs.erase(found);
         state.job_count = uint32_t(state.jobs.size());
      }
      immediate_context->ExecuteCommandList(job.partial.get(), TRUE); // "DrawStateStack" doesn't keep everything, this does
      GpuProfiler::MarkD3D11(immediate_context, GpuProfiler::M11_BeforeDlaa);
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(immediate_context, device_data.uav_max_count);
      compute_state.Cache(immediate_context, device_data.uav_max_count);
      Unbind(immediate_context, device_data);
      if (!Upscale(immediate_context, device_data, state, job))
      {
         if (job.render_width == job.output_width && job.render_height == job.output_height) immediate_context->CopyResource(job.output_color.get(), job.source_color.get());
         else Enlarge(immediate_context, device_data, job);
      }
      GpuProfiler::MarkD3D11(immediate_context, GpuProfiler::M11_AfterDlaa);
      graphics_state.Restore(immediate_context);
      compute_state.Restore(immediate_context);
      return true;
   }

   // For "reshade::addon_event::execute_secondary_command_list", which has two meanings: a context executes a list ("cmd_list" is the context), or a context was finished into a list ("cmd_list" is the list)
   inline void OnExecuteSecondaryCommandList(reshade::api::command_list* cmd_list, reshade::api::command_list* secondary_cmd_list, DeviceData& device_data, DeviceState& state)
   {
      com_ptr<ID3D11DeviceContext> context;
      if (SUCCEEDED(reinterpret_cast<ID3D11DeviceChild*>(cmd_list->get_native())->QueryInterface(&context)))
         OnExecuteSecondaryCommandList(reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native()), reinterpret_cast<ID3D11CommandList*>(secondary_cmd_list->get_native()), device_data, state);
      else
         OnFinishCommandList(reinterpret_cast<ID3D11DeviceContext*>(secondary_cmd_list->get_native()), reinterpret_cast<ID3D11CommandList*>(cmd_list->get_native()), state);
   }

   // Drops the lists that wait for the game to execute the rest of their frame. They keep everything alive that was bound while they were recorded, and with that "ResizeBuffers()" fails.
   // From any thread. True if there were any
   inline bool ClearPendingJobs(DeviceState& state)
   {
      std::vector<DeferredJob> dropped; // Released after the lock
      {
         const std::lock_guard lock(state.jobs_mutex);
         dropped.swap(state.jobs);
         state.job_count = 0;
      }
      if (dropped.empty()) return false;
      dropped_jobs += uint32_t(dropped.size());
      state.last_succeeded = false;
      return true;
   }

   // On the thread of the immediate context. The next frame can already be half recorded on another one
   inline void OnPresent(ID3D11Device* device, DeviceData& device_data, DeviceState& state)
   {
      const uint32_t now = ++state.presents;
      device_data.has_drawn_sr = false;
      if (device_data.force_reset_sr.exchange(false)) state.reset_requested = true;
      const uint64_t configuration = 1 | uint64_t(IsEnabled()) << 1 | uint64_t(uint8_t(device_data.sr_type)) << 8 | uint64_t(dlss_render_preset) << 16;
      if (configuration != state.configuration)
      {
         state.configuration = configuration;
         state.failures = 0;
         state.disabled_after_failures = false;
      }

      if (state.job_count != 0)
      {
         const std::lock_guard lock(state.jobs_mutex);
         const size_t dropped = std::erase_if(state.jobs, [&](const DeferredJob& job) { return now - job.queued_at > max_job_age; });
         if (dropped != 0)
         {
            dropped_jobs += uint32_t(dropped);
            state.last_succeeded = false;
            state.job_count = uint32_t(state.jobs.size());
         }
      }
      {
         const std::lock_guard lock(state.mapped_mutex);
         std::erase_if(state.mapped, [&, thread = GetCurrentThreadId()](const DeviceState::MappedBuffer& item) { return (item.thread == thread && !state.deferred) || now - item.mapped_at > max_job_age; });
      }

      if (state.deferred) return; // The thread that records goes from frame to frame on its own
      if (!state.ended_early) CloseFrame(state);
      state.ended_early = false;
      BeginRecordFrame(device, device_data, state);
   }
}
