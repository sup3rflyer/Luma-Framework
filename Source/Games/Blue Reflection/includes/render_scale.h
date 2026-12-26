#pragma once
#include "draw_targets.h"
#include "shader_lookup.h"
#include <numeric>

// Upscale modes: the game draws its 3D scene smaller, and Super Resolution (see "dlaa.h") makes the picture of the screen's size out of it. The interface, the text and the post processing stay at the full size.
// The game has one size for everything, but two pairs of functions that return it: one for the scene, one for the interface. So it only takes two hooks to make the scene smaller:
//  - The functions for the size of the scene return less, but only where the engine makes the scene's targets and viewports from it. Elsewhere it is the size of the interface.
//  - The effects layer (particles) takes its width from the screen. It has to match the depth buffer of the scene.
//  - Two targets of the post processing are made with the size of the scene. They stay as large as the screen: the first pass of the post processing draws the scene into one of them,
//    and with that enlarges it. Super Resolution takes over there. Without it (off, or failed) this is what the picture looks like, soft but complete.
// The targets are made once when the game starts, so a mode needs a restart. "Native" changes nothing at all.
// Before that, the game copies the lit scene into one of these two, draws hair and outlines on top, and calculates the reflections from it. That is still the scene, so a target of its size takes
// the place of the large one until then: with the scene's depth buffer, its jitter, and at a price that fits the mode.
// What comes after the first pass gets three things that the game doesn't have:
//  - The game copies the finished scene back into its small target, and goes on from there. Whatever reads that until the composite gets the large picture instead.
//  - The effects layer is enlarged for the composite.
//  - The post processing and the interface are drawn with the scene's depth buffer bound. The engine and D3D11 both refuse that if the sizes differ, and the engine then leaves out the whole
//    post processing. So its check lets that one pair of sizes pass, and D3D11 gets a depth buffer of the screen's size, with the enlarged depth of the scene in it.
namespace RenderScale
{
   enum Mode : int { Native, Quality, Balanced, Performance, UltraPerformance, ModeCount };
   constexpr float ratios[ModeCount] = { 1.f, 1.5f, 1.7f, 2.f, 3.f }; // The usual ones of DLSS and FSR
   constexpr const char* names[ModeCount] = { "DLAA (Native)", "Quality", "Balanced", "Performance", "Ultra Performance" };

   constexpr uint32_t scene_hash = 0xCC650FC9;      // First pass of the post processing: the finished scene without negative values
   constexpr uint32_t write_back_hash = 0xCE62097E; // Copies that back into the scene
   constexpr uint32_t copy_hash = 0x987DC89C;       // Any copy, also the one of the lit scene
   constexpr uint32_t reflections_hash = 0x30BF4818, reflections_mip_hash = 0x82B7A1AA; // They read that one
   constexpr uint32_t composite_hash = 0x72486A64, sbg_composite_hash = 0x5548DA00;
   constexpr UINT effects_slot = 8; // Of the composite

   inline int chosen = Native;             // In the menu, for the next start
   inline std::atomic<int> active = Native; // Since the start of the game
   inline std::atomic<uint32_t> render_width = 0, render_height = 0, output_width = 0, output_height = 0; // Known once the game asked for them
   inline const char* status = "Off";
   inline bool failed = false; // The game's code isn't the known one, or couldn't be changed

   inline bool IsActive() { return active.load(std::memory_order_relaxed) != Native; }

   // The size of the scene for a size of the screen. It has the same shape, and even numbers, as the game halves it several times
   inline std::pair<uint32_t, uint32_t> GetSize(uint32_t width, uint32_t height, int mode)
   {
      if (mode <= Native || mode >= ModeCount || width < 640 || height < 360) return { width, height };
      const float ratio = ratios[mode];
      const uint32_t steps = std::gcd(width, height);
      const uint32_t scaled_steps = (std::max)(uint32_t(std::lround(float(steps) / ratio * 0.5f)) * 2u, 2u);
      const uint32_t scaled_width = width / steps * scaled_steps, scaled_height = height / steps * scaled_steps;
      if (std::fabs(float(scaled_width) * ratio / float(width) - 1.f) <= 0.03f) return { scaled_width, scaled_height };
      return { uint32_t(std::lround(float(width) / ratio * 0.5f)) * 2u, uint32_t(std::lround(float(height) / ratio * 0.5f)) * 2u };
   }

   // ---- The game's code. All addresses are relative to the start of the module

   constexpr uint32_t width_getter = 0xBF75D0, height_getter = 0xBF7620, effects_width_site = 0xC6A8C8, targets_check = 0xA30AF0;
   // Calls that ask for the size of the scene's targets, viewports and constants. All others mean the screen
   constexpr uint32_t width_calls[] = { 0xC04B99, 0xC0569F, 0xC1AF1A, 0xC1C528, 0xC511F1, 0xCA7FF4, 0xCFF548, 0xD01B84, 0xD01BCD, 0xD0753C, 0xD0759A };
   constexpr uint32_t height_calls[] = { 0xC049D9, 0xC04BA2, 0xC05793, 0xC1AF23, 0xC1C531, 0xC511FA, 0xCA8000, 0xCFF551, 0xD01B75, 0xD01BC4, 0xD0756B, 0xD075C9 };
   struct Patch { uint32_t address; uint8_t original[4], ours[4]; };
   // Targets 1 and 2: from [rsp + 0x44] and [rsp + 0x48], the size of the scene, to [rsp + 0x64] and [rsp + 0x60], the one of the interface
   constexpr Patch patches[] = {
      { 0xC04BD3, { 0x8B, 0x44, 0x24, 0x44 }, { 0x8B, 0x44, 0x24, 0x64 } },
      { 0xC04BDE, { 0x8B, 0x44, 0x24, 0x48 }, { 0x8B, 0x44, 0x24, 0x60 } },
      { 0xC04BE9, { 0x8B, 0x44, 0x24, 0x44 }, { 0x8B, 0x44, 0x24, 0x64 } },
      { 0xC04BF4, { 0x8B, 0x44, 0x24, 0x48 }, { 0x8B, 0x44, 0x24, 0x60 } },
   };

   // What the engine compares before it binds a color target together with others or a depth buffer
   struct Surface
   {
      uint8_t unknown[0x4C];
      uint32_t quality, width, height, unknown2, samples; // The first and the last one may be something else, but they have to be equal as well
   };

   struct Hooks
   {
      uint8_t* base = nullptr;
      safetyhook::InlineHook width, height, targets;
      safetyhook::MidHook effects;
   };
   inline Hooks& GetHooks()
   {
      static Hooks* const hooks = new Hooks; // Never destroyed: the game's threads can still be in there when the process ends
      return *hooks;
   }

   inline std::pair<uint32_t, uint32_t> GetScaledSize(uint32_t width, uint32_t height)
   {
      const auto scaled = GetSize(width, height, active.load(std::memory_order_relaxed));
      output_width.store(width, std::memory_order_relaxed);
      output_height.store(height, std::memory_order_relaxed);
      render_width.store(scaled.first, std::memory_order_relaxed);
      render_height.store(scaled.second, std::memory_order_relaxed);
      return scaled;
   }

#if DEVELOPMENT
   // To find out what a place is for: "BR_SCALE_OFF" has a bit for everything that stays as it was. The calls for the width, the ones for the height, the effects layer, the patches
   inline uint32_t GetDisabled()
   {
      static const uint32_t disabled = []() { char text[16] = {}; return GetEnvironmentVariableA("BR_SCALE_OFF", text, sizeof(text)) != 0 ? uint32_t(std::strtoul(text, nullptr, 16)) : 0u; }();
      return disabled;
   }
#else
   constexpr uint32_t GetDisabled() { return 0; }
#endif

   template<size_t N>
   bool IsFrom(const void* return_address, const uint32_t (&calls)[N], uint32_t first_bit)
   {
      const uintptr_t offset = uintptr_t(return_address) - uintptr_t(GetHooks().base);
      for (uint32_t i = 0; i < N; i++)
         if (offset == calls[i] + 5u) return (GetDisabled() >> (first_bit + i) & 1) == 0;
      return false;
   }

   inline uint32_t __fastcall HookedWidth()
   {
      Hooks& hooks = GetHooks();
      const uint32_t width = hooks.width.unsafe_call<uint32_t>();
      return IsFrom(_ReturnAddress(), width_calls, 0) ? GetScaledSize(width, hooks.height.unsafe_call<uint32_t>()).first : width;
   }

   inline uint32_t __fastcall HookedHeight()
   {
      Hooks& hooks = GetHooks();
      const uint32_t height = hooks.height.unsafe_call<uint32_t>();
      return IsFrom(_ReturnAddress(), height_calls, uint32_t(std::size(width_calls))) ? GetScaledSize(hooks.width.unsafe_call<uint32_t>(), height).second : height;
   }

   // Whether targets fit together. If not, the engine doesn't draw the pass
   inline bool __fastcall HookedTargetsCheck(void* renderer, const Surface* const* colors, const Surface* depth, int32_t count)
   {
      Hooks& hooks = GetHooks();
      if (hooks.targets.unsafe_call<bool>(renderer, colors, depth, count)) return true;
      if (count < 1 || !depth || !colors[0]) return false;
      const Surface& color = *colors[0];
      const uint32_t width = output_width.load(std::memory_order_relaxed), height = output_height.load(std::memory_order_relaxed);
      if (width == 0 || color.width != width || color.height != height || color.quality != depth->quality || color.samples != depth->samples) return false;
      if (depth->width != render_width.load(std::memory_order_relaxed) || depth->height != render_height.load(std::memory_order_relaxed)) return false;
      return hooks.targets.unsafe_call<bool>(renderer, colors, nullptr, count); // See "OnBindTargets()"
   }

   // The width of the back buffer was just returned
   inline void OnEffectsWidth(safetyhook::Context& context)
   {
      const uint32_t width = render_width.load(std::memory_order_relaxed);
      if (width != 0 && (GetDisabled() >> 23 & 1) == 0) context.rax = width;
   }

   inline bool Matches(const uint8_t* address, const uint8_t* expected, size_t size)
   {
      MEMORY_BASIC_INFORMATION info = {};
      if (VirtualQuery(address, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
      if (size > uintptr_t(info.BaseAddress) + info.RegionSize - uintptr_t(address)) return false;
      return std::memcmp(address, expected, size) == 0;
   }

   // Whether there is a call to the function, maybe through a jump
   inline bool IsCallTo(const uint8_t* base, uint32_t address, uint32_t function)
   {
      constexpr uint8_t call = 0xE8;
      if (!Matches(base + address, &call, 1)) return false;
      int32_t offset;
      std::memcpy(&offset, base + address + 1, sizeof(offset));
      const uint8_t* target = base + address + 5 + offset;
      constexpr uint8_t jump = 0xE9;
      if (target != base + function && Matches(target, &jump, 1))
      {
         std::memcpy(&offset, target + 1, sizeof(offset));
         target += 5 + offset;
      }
      return target == base + function;
   }

   inline bool WriteCode(uint8_t* address, const uint8_t* bytes, size_t size)
   {
      DWORD protection;
      if (!VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &protection)) return false;
      std::memcpy(address, bytes, size);
      VirtualProtect(address, size, protection, &protection);
      FlushInstructionCache(GetCurrentProcess(), address, size);
      return true;
   }

   inline bool InstallHooks(uint8_t* base)
   {
      constexpr uint8_t getter[5] = { 0x48, 0x83, 0xEC, 0x38, 0xE8 }, effects[8] = { 0x8B, 0x4C, 0x24, 0x40, 0x89, 0x4C, 0x24, 0x30 };
      constexpr uint8_t check[23] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x45, 0x85, 0xC9, 0x7E, 0x60, 0x48, 0x8B, 0x02 };
      bool known = Matches(base + width_getter, getter, sizeof(getter)) && Matches(base + height_getter, getter, sizeof(getter)) && Matches(base + effects_width_site, effects, sizeof(effects)) && Matches(base + targets_check, check, sizeof(check));
      for (const uint32_t call : width_calls) known = known && IsCallTo(base, call, width_getter);
      for (const uint32_t call : height_calls) known = known && IsCallTo(base, call, height_getter);
      for (const Patch& patch : patches) known = known && Matches(base + patch.address, patch.original, sizeof(patch.original));
      if (!known)
      {
         status = "Off (unknown version of the game)";
         return false;
      }

      // All or nothing: with only a part of it the sizes wouldn't match
      Hooks& hooks = GetHooks();
      hooks.base = base;
      hooks.width = safetyhook::create_inline(base + width_getter, reinterpret_cast<void*>(&HookedWidth), safetyhook::InlineHook::StartDisabled);
      hooks.height = safetyhook::create_inline(base + height_getter, reinterpret_cast<void*>(&HookedHeight), safetyhook::InlineHook::StartDisabled);
      hooks.targets = safetyhook::create_inline(base + targets_check, reinterpret_cast<void*>(&HookedTargetsCheck), safetyhook::InlineHook::StartDisabled);
      auto effects_hook = safetyhook::MidHook::create(base + effects_width_site, OnEffectsWidth, safetyhook::MidHook::StartDisabled);
      if (effects_hook) hooks.effects = std::move(*effects_hook);
      bool success = hooks.width && hooks.height && hooks.targets && hooks.effects;
      size_t patched = 0;
      while (success && patched < std::size(patches) && (GetDisabled() >> 24 & 1) == 0)
      {
         success = WriteCode(base + patches[patched].address, patches[patched].ours, 4);
         if (success) patched++;
      }
      success = success && hooks.width.enable() && hooks.height.enable() && hooks.targets.enable() && hooks.effects.enable();
      if (!success)
      {
         hooks.effects = {};
         hooks.targets = {};
         hooks.height = {};
         hooks.width = {};
         while (patched > 0)
         {
            patched--;
            WriteCode(base + patches[patched].address, patches[patched].original, 4);
         }
         status = "Off (hooks failed)";
      }
      return success;
   }

   // When the game created its device: after the settings are loaded, before it makes any target
   inline void OnCreateDevice(bool super_resolution)
   {
      static bool decided = false;
      if (decided) return;
      decided = true;
      if (chosen <= Native || chosen >= ModeCount || !super_resolution) return; // Without it, a smaller scene would only look worse
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
      if (!base) return;
      active = chosen; // Before the hooks, they use it
      failed = !InstallHooks(base);
      if (failed) active = Native;
      else status = names[chosen];
      reshade::log::message(IsActive() ? reshade::log::level::info : reshade::log::level::warning, std::format("Blue Reflection: upscale mode {}: {}", names[chosen], IsActive() ? "on" : status).c_str());
   }

   inline void Shutdown(bool process_terminating = false)
   {
      if (process_terminating) return;
      Hooks& hooks = GetHooks();
      if (hooks.effects) hooks.effects = {};
      if (hooks.targets) hooks.targets = {};
      if (hooks.height) hooks.height = {};
      if (hooks.width) hooks.width = {};
      if (hooks.base && IsActive())
      {
         for (const Patch& patch : patches)
            if (Matches(hooks.base + patch.address, patch.ours, sizeof(patch.ours)))
               WriteCode(hooks.base + patch.address, patch.original, sizeof(patch.original));
      }
      active.store(Native, std::memory_order_release);
   }

   // ---- The frame

   // Belongs to the device, see "GameDeviceData". For the thread that records the frame
   struct DeviceState
   {
      com_ptr<ID3D11Resource> scene, clean;        // Small and large
      com_ptr<ID3D11ShaderResourceView> clean_srv; // Since the copy
      bool substituting = false;

      com_ptr<ID3D11Texture2D> effects;
      com_ptr<ID3D11ShaderResourceView> effects_srv;
      com_ptr<ID3D11RenderTargetView> effects_rtv;

      std::mutex depth_mutex;
      com_ptr<ID3D11Resource> depth_owner; // Of the scene
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      com_ptr<ID3D11Texture2D> depth;
      com_ptr<ID3D11DepthStencilView> depth_dsv; // Of the size of the screen
      com_ptr<ID3D11DepthStencilState> depth_write;
      com_ptr<ID3D11Buffer> settings;
      std::atomic<bool> depth_bound = false, depth_filled = false; // In this frame

      com_ptr<ID3D11SamplerState> linear;

      // The lit scene until the reflections
      com_ptr<ID3D11Texture2D> lit;
      com_ptr<ID3D11RenderTargetView> lit_rtv;
      com_ptr<ID3D11ShaderResourceView> lit_srv;
      com_ptr<ID3D11Resource> lit_owner; // The game's large target that ours stands for, in this frame
      com_ptr<ID3D11RenderTargetView> lit_owner_rtv; // Original RTV in case scene_hash binds it without reflections_hash running first
      std::atomic<ID3D11DeviceContext*> lit_recorder = nullptr; // Records the scene. Other threads draw shadows
      bool lit_bound = false; // Is the target now
      bool lit_done = false;  // Nothing is drawn into it anymore, but it can still be read
      std::unordered_map<uint32_t, uint8_t> lit_readers = { { reflections_hash, 0xFF }, { reflections_mip_hash, 0xFF } }; // How many draws of a pixel shader were looked at. 0xFF = it reads it
   };

   inline std::atomic<uint32_t> substituted = 0, depth_fills = 0, depth_binds = 0, lit_draws = 0, lit_reads = 0; // Since the start

   inline void ResetFrame(DeviceState& state)
   {
      state.substituting = false;
      state.depth_bound.store(false, std::memory_order_relaxed);
      state.depth_filled.store(false, std::memory_order_relaxed);
      state.scene = state.clean = nullptr;
      state.clean_srv = nullptr;
      state.lit_owner = nullptr;
      state.lit_owner_rtv = nullptr;
      state.lit_recorder = nullptr;
      state.lit_bound = state.lit_done = false;
   }

   inline void RegisterShaders()
   {
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Scale Depth"), ShaderDefinition{ "Luma_BR_RenderScale", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "depth_ps" });
   }

   inline bool GetDesc(ID3D11Resource* resource, D3D11_TEXTURE2D_DESC& desc)
   {
      com_ptr<ID3D11Texture2D> texture;
      if (!resource || FAILED(resource->QueryInterface(&texture))) return false;
      texture->GetDesc(&desc);
      return true;
   }

   inline bool IsScene(const D3D11_TEXTURE2D_DESC& desc) { return desc.Width == render_width.load(std::memory_order_relaxed) && desc.Height == render_height.load(std::memory_order_relaxed); }
   inline bool IsOutput(const D3D11_TEXTURE2D_DESC& desc) { return desc.Width == output_width.load(std::memory_order_relaxed) && desc.Height == output_height.load(std::memory_order_relaxed); }

#if DEVELOPMENT
   // Each pair of sizes once
   inline void LogMismatch(const D3D11_TEXTURE2D_DESC& color, const D3D11_TEXTURE2D_DESC& depth, bool handled)
   {
      static std::mutex mutex;
      static std::set<std::array<UINT, 5>> seen;
      const std::lock_guard lock(mutex);
      if (seen.insert({ color.Width, color.Height, UINT(color.Format), depth.Width, depth.Height }).second)
         reshade::log::message(handled ? reshade::log::level::info : reshade::log::level::warning, std::format("Blue Reflection: target {}x{} (format {}) with a depth buffer of {}x{} (format {}): {}", color.Width, color.Height, UINT(color.Format), depth.Width, depth.Height, UINT(depth.Format), handled ? "gets another one" : "NOT drawn").c_str());
   }
#endif

   inline bool CreateDepth(ID3D11Device* device, DeviceState& state, ID3D11DepthStencilView* scene_view, ID3D11Resource* resource, const D3D11_TEXTURE2D_DESC& scene_desc)
   {
      if (state.depth_owner.get() == resource && state.depth_dsv) return true;
      state.depth_owner = nullptr;
      state.depth_srv = nullptr;
      state.depth_dsv = nullptr;
      state.depth = nullptr;
      state.depth_filled.store(false, std::memory_order_relaxed);
      D3D11_TEXTURE2D_DESC desc = scene_desc;
      desc.Width = output_width.load(std::memory_order_relaxed);
      desc.Height = output_height.load(std::memory_order_relaxed);
      desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
      D3D11_DEPTH_STENCIL_VIEW_DESC view;
      scene_view->GetDesc(&view);
      view.Flags = 0;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &state.depth)) || FAILED(device->CreateDepthStencilView(state.depth.get(), &view, &state.depth_dsv))) return false;
      const DXGI_FORMAT format = desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : desc.Format == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_R32_FLOAT : desc.Format == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : DXGI_FORMAT_UNKNOWN;
      if (format != DXGI_FORMAT_UNKNOWN && (scene_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0)
      {
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv(D3D11_SRV_DIMENSION_TEXTURE2D, format, 0, 1);
         device->CreateShaderResourceView(resource, &srv, &state.depth_srv);
      }
      state.depth_owner = resource;
      return true;
   }

   // The game bound a target as large as the screen with the depth buffer of the scene, and D3D11 left both out. After Luma's own handler
   inline void OnBindTargets(reshade::api::command_list* cmd_list, uint32_t count, const reshade::api::resource_view* rtvs, reshade::api::resource_view dsv, DeviceData& device_data, DeviceState& state)
   {
      if (!IsActive()) return;
      auto* const context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
      const bool recorder = context == state.lit_recorder.load(std::memory_order_relaxed);
      if (recorder) state.lit_bound = false;
      if (count == 0 || rtvs[0].handle == 0 || (dsv.handle == 0 && !(recorder && state.lit_owner))) return;
      auto* const color_view = reinterpret_cast<ID3D11RenderTargetView*>(rtvs[0].handle);
      auto* const depth_view = reinterpret_cast<ID3D11DepthStencilView*>(dsv.handle);
      com_ptr<ID3D11Resource> color, depth;
      color_view->GetResource(&color);
      D3D11_TEXTURE2D_DESC color_desc, depth_desc;
      if (!GetDesc(color.get(), color_desc)) return;

      // As in Luma's handler: the finished picture is in textures of a higher precision
      std::shared_lock lock(device_data.mutex, std::defer_lock);
      const auto GetUpgraded = [&](uint64_t view) {
         if (view != 0 && (enable_chain_indirect_texture_format_upgrades != ChainTextureFormatUpgradesType::None || enable_indirect_texture_format_upgrades))
            FindOrCreateIndirectUpgradedResourceView(cmd_list->get_device(), view, view, device_data, enable_chain_indirect_texture_format_upgrades >= ChainTextureFormatUpgradesType::DirectDependencies, reshade::api::resource_usage::render_target, lock);
         return reinterpret_cast<ID3D11RenderTargetView*>(view);
      };
      com_ptr<ID3D11Resource> drawn;
      com_ptr<ID3D11RenderTargetView> drawn_view;
      if (recorder && state.lit_owner && IsOutput(color_desc))
      {
         lock.lock();
         drawn_view = GetUpgraded(rtvs[0].handle);
         lock.unlock();
         if (drawn_view) drawn_view->GetResource(&drawn);
      }
      if (drawn && drawn.get() == state.lit_owner.get())
      {
         if (!state.lit_done)
         {
            ID3D11RenderTargetView* const target = state.lit_rtv.get();
            context->OMSetRenderTargets(1, &target, depth_view);
            state.lit_owner_rtv = drawn_view;
            state.lit_bound = true;
            return;
         }
         state.lit_owner = nullptr; // It gets something else
         state.lit_owner_rtv = nullptr;
      }
      if (!depth_view) return;
      depth_view->GetResource(&depth);
      if (!GetDesc(depth.get(), depth_desc) || color_desc.MipLevels != 1) return;
      if (color_desc.Width == depth_desc.Width && color_desc.Height == depth_desc.Height) return;
      com_ptr<ID3D11Device> device;
      context->GetDevice(&device);
      com_ptr<ID3D11DepthStencilView> depth_dsv;
      bool ours = false;
      if (IsOutput(color_desc) && IsScene(depth_desc) && depth_desc.SampleDesc.Count == 1 && color_desc.SampleDesc.Count == 1)
      {
         const std::lock_guard depth_lock(state.depth_mutex);
         ours = CreateDepth(device.get(), state, depth_view, depth.get(), depth_desc);
         if (ours) depth_dsv = state.depth_dsv;
      }
#if DEVELOPMENT
      LogMismatch(color_desc, depth_desc, ours);
#endif
      if (!ours || !depth_dsv) return;

      ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      com_ptr<ID3D11RenderTargetView> retained[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      count = (std::min)(count, uint32_t(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT));
      lock.lock();
      for (uint32_t i = 0; i < count; i++)
      {
         retained[i] = GetUpgraded(rtvs[i].handle);
         targets[i] = retained[i].get();
      }
      lock.unlock();
      context->OMSetRenderTargets(count, targets, depth_dsv.get());
      state.depth_bound.store(true, std::memory_order_release);
      depth_binds.fetch_add(1, std::memory_order_relaxed);
   }

   // What the game clears in the depth buffer of the scene while it uses ours
   inline void OnClearDepth(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, const float* depth, const uint8_t* stencil, DeviceState& state)
   {
      if (!IsActive() || !state.depth_filled.load(std::memory_order_acquire)) return;
      com_ptr<ID3D11Resource> depth_owner;
      com_ptr<ID3D11DepthStencilView> depth_dsv;
      {
         const std::lock_guard depth_lock(state.depth_mutex);
         depth_owner = state.depth_owner;
         depth_dsv = state.depth_dsv;
      }
      if (!depth_dsv) return;
      com_ptr<ID3D11Resource> resource;
      view->GetResource(&resource);
      if (resource.get() == depth_owner.get())
         context->ClearDepthStencilView(depth_dsv.get(), (depth ? D3D11_CLEAR_DEPTH : 0u) | (stencil ? D3D11_CLEAR_STENCIL : 0u), depth ? *depth : 1.f, stencil ? *stencil : 0);
   }

   // Before the first draw that looks at our depth buffer
   inline void FillDepth(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, float jitter_x, float jitter_y)
   {
      com_ptr<ID3D11DepthStencilView> depth_dsv;
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      {
         const std::lock_guard depth_lock(state.depth_mutex);
         depth_dsv = state.depth_dsv;
         depth_srv = state.depth_srv;
      }
      if (!depth_dsv) return;
      com_ptr<ID3D11DepthStencilView> view;
      context->OMGetRenderTargets(0, nullptr, &view);
      if (view.get() != depth_dsv.get()) return;
      com_ptr<ID3D11DepthStencilState> depth_state;
      UINT reference;
      context->OMGetDepthStencilState(&depth_state, &reference);
      D3D11_DEPTH_STENCIL_DESC desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
      if (depth_state) depth_state->GetDesc(&desc);
      if (!desc.DepthEnable && !desc.StencilEnable) return;
      if (state.depth_filled.exchange(true, std::memory_order_acq_rel)) return;
      depth_fills.fetch_add(1, std::memory_order_relaxed);
      context->ClearDepthStencilView(depth_dsv.get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.f, 0);
      const com_ptr<ID3D11VertexShader> vs = FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
      const com_ptr<ID3D11PixelShader> ps = FindPixelShader(device_data, CompileTimeStringHash("BR Scale Depth"));
      if (!vs || !ps || !depth_srv) return;
      com_ptr<ID3D11DepthStencilState> depth_write;
      com_ptr<ID3D11Buffer> settings_buf;
      {
         const std::lock_guard depth_lock(state.depth_mutex);
         if (!state.depth_write)
         {
            CD3D11_DEPTH_STENCIL_DESC write{ CD3D11_DEFAULT() };
            write.DepthFunc = D3D11_COMPARISON_ALWAYS;
            if (FAILED(device->CreateDepthStencilState(&write, &state.depth_write))) return;
         }
         if (!state.settings)
         {
            const CD3D11_BUFFER_DESC buffer(16, D3D11_BIND_CONSTANT_BUFFER);
            if (FAILED(device->CreateBuffer(&buffer, nullptr, &state.settings))) return;
         }
         depth_write = state.depth_write;
         settings_buf = state.settings;
      }
      const float settings[4] = { float(render_width) / float(output_width), float(render_height) / float(output_height), jitter_x, jitter_y };
      com_ptr<ID3D11GeometryShader> geometry_shader;
      context->GSGetShader(&geometry_shader, nullptr, nullptr);
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      graphics_state.Cache(context, device_data.uav_max_count);
      context->UpdateSubresource(settings_buf.get(), 0, nullptr, settings, 0, 0);
      ID3D11Buffer* const buffer = settings_buf.get();
      ID3D11ShaderResourceView* const srv = depth_srv.get();
      const D3D11_VIEWPORT viewport = { 0.f, 0.f, float(output_width), float(output_height), 0.f, 1.f };
      context->OMSetRenderTargets(0, nullptr, depth_dsv.get());
      context->OMSetDepthStencilState(depth_write.get(), 0);
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      context->RSSetViewports(1, &viewport);
      context->RSSetState(nullptr);
      context->IASetInputLayout(nullptr);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      context->GSSetShader(nullptr, nullptr, 0);
      context->VSSetShader(vs.get(), nullptr, 0);
      context->PSSetShader(ps.get(), nullptr, 0);
      context->PSSetConstantBuffers(0, 1, &buffer);
      context->PSSetShaderResources(0, 1, &srv);
      context->Draw(4, 0);
      graphics_state.Restore(context);
      context->GSSetShader(geometry_shader.get(), nullptr, 0);
   }

   // The effects layer in the size of the screen. Null if that isn't needed
   inline ID3D11ShaderResourceView* EnlargeEffects(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, ID3D11ShaderResourceView* source)
   {
      com_ptr<ID3D11Resource> resource;
      source->GetResource(&resource);
      D3D11_TEXTURE2D_DESC desc;
      if (!GetDesc(resource.get(), desc) || !IsScene(desc) || desc.SampleDesc.Count != 1) return nullptr;
      const com_ptr<ID3D11VertexShader> vs = FindVertexShader(device_data, CompileTimeStringHash("Scale VS"));
      const com_ptr<ID3D11PixelShader> ps = FindPixelShader(device_data, CompileTimeStringHash("Scale PS"));
      if (!vs || !ps) return nullptr;
      const UINT width = output_width, height = output_height;
      D3D11_TEXTURE2D_DESC own = {};
      if (state.effects) state.effects->GetDesc(&own);
      if (own.Width != width || own.Height != height || !state.effects_srv || !state.effects_rtv)
      {
         state.effects = nullptr;
         state.effects_srv = nullptr;
         state.effects_rtv = nullptr;
         const CD3D11_TEXTURE2D_DESC large(DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         if (FAILED(device->CreateTexture2D(&large, nullptr, &state.effects)) || FAILED(device->CreateShaderResourceView(state.effects.get(), nullptr, &state.effects_srv)) || FAILED(device->CreateRenderTargetView(state.effects.get(), nullptr, &state.effects_rtv))) return nullptr;
      }
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      graphics_state.Cache(context, device_data.uav_max_count);
      DrawCustomPixelShader(context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), device_data.sampler_state_linear.get(), vs.get(), ps.get(), source, state.effects_rtv.get(), width, height, true, "BR Scale Effects");
      graphics_state.Restore(context);
      return state.effects_srv.get();
   }

   inline bool CreateLit(ID3D11Device* device, DeviceState& state, DXGI_FORMAT format)
   {
      D3D11_TEXTURE2D_DESC own = {};
      if (state.lit) state.lit->GetDesc(&own);
      if (own.Width == render_width && own.Height == render_height && own.Format == format && state.lit_rtv && state.lit_srv) return true;
      state.lit = nullptr;
      state.lit_rtv = nullptr;
      state.lit_srv = nullptr;
      const CD3D11_TEXTURE2D_DESC desc(format, render_width, render_height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
      return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &state.lit)) && SUCCEEDED(device->CreateRenderTargetView(state.lit.get(), nullptr, &state.lit_rtv)) && SUCCEEDED(device->CreateShaderResourceView(state.lit.get(), nullptr, &state.lit_srv));
   }

   // Around every draw of the game, before everything else that looks at its textures
   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& new_state, uint32_t shader_hash, float jitter_x, float jitter_y)
      {
         if (!IsActive()) return;
         if (new_state.depth_bound.load(std::memory_order_acquire) && !new_state.depth_filled.load(std::memory_order_acquire)) FillDepth(device, new_context, device_data, new_state, jitter_x, jitter_y);
         if (shader_hash == scene_hash)
         {
            if (new_state.lit_bound && new_state.lit_owner_rtv)
            {
               com_ptr<ID3D11DepthStencilView> bound_dsv;
               new_context->OMGetRenderTargets(0, nullptr, &bound_dsv);
               ID3D11RenderTargetView* const orig = new_state.lit_owner_rtv.get();
               new_context->OMSetRenderTargets(1, &orig, bound_dsv.get());
            }
            new_state.lit_done = true;
            new_state.lit_bound = false;
            new_state.lit_owner = nullptr;
            new_state.lit_owner_rtv = nullptr;
         }
         if (new_state.lit_owner ? new_context == new_state.lit_recorder.load(std::memory_order_relaxed) : shader_hash == copy_hash && !new_state.lit_done) UseLit(device, new_context, new_state, shader_hash);
         const bool first = shader_hash == scene_hash, write_back = shader_hash == write_back_hash && new_state.clean, composite = shader_hash == composite_hash || shader_hash == sbg_composite_hash;
         if (!first && !write_back && !new_state.substituting) return;

         com_ptr<ID3D11RenderTargetView> target;
         new_context->OMGetRenderTargets(1, &target, nullptr);
         com_ptr<ID3D11Resource> target_resource;
         if (target) target->GetResource(&target_resource);
         com_array<ID3D11ShaderResourceView, slots> bound;
         new_context->PSGetShaderResources(0, slots, &bound[0]);
         com_ptr<ID3D11Resource> source;
         if (bound[0]) bound[0]->GetResource(&source);

         if (first)
         {
            D3D11_TEXTURE2D_DESC source_desc, target_desc;
            if (!GetDesc(source.get(), source_desc) || !GetDesc(target_resource.get(), target_desc) || !IsScene(source_desc) || !IsOutput(target_desc)) return;
            new_state.scene = source;
            new_state.clean = target_resource;
            new_state.substituting = false;
            SetViewport(new_context, target_desc);
            return;
         }
         if (write_back && source && source.get() == new_state.clean.get() && target_resource.get() == new_state.scene.get())
         {
            D3D11_TEXTURE2D_DESC target_desc;
            if (!GetDesc(target_resource.get(), target_desc)) return;
            new_state.clean_srv = bound[0];
            state = &new_state;
            starts = true;
            SetViewport(new_context, target_desc);
            return;
         }
         if (!new_state.substituting) return;
         if (target_resource && target_resource.get() == new_state.scene.get()) // Something is drawn on top of the copy, so that is the finished scene now
         {
            new_state.substituting = false;
#if DEVELOPMENT
            static std::atomic<bool> logged = false;
            if (!logged.exchange(true)) reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: shader 0x{:08X} draws into the scene after it was enlarged", shader_hash).c_str());
#endif
            return;
         }

         const bool changed = srvs_changed; // By "UseLit()", which has the originals then
         bool substituted_here = false;
         ID3D11ShaderResourceView* views[slots];
         for (UINT i = 0; i < slots; i++)
         {
            views[i] = bound[i].get();
            if (!changed) originals[i] = views[i];
            if (!bound[i]) continue;
            com_ptr<ID3D11Resource> resource;
            bound[i]->GetResource(&resource);
            if (resource.get() == new_state.scene.get())
            {
               views[i] = new_state.clean_srv.get();
               context = new_context;
               substituted_here = true;
            }
         }
         if (shader_hash == composite_hash && bound[effects_slot])
         {
            if (ID3D11ShaderResourceView* const large = EnlargeEffects(device, new_context, device_data, new_state, bound[effects_slot].get()))
            {
               views[effects_slot] = large;
               context = new_context;
               substituted_here = true;
            }
         }
         if (substituted_here)
         {
            if (!changed)
               for (UINT i = 0; i < slots; i++) retained[i] = bound[i];
            new_context->PSSetShaderResources(0, slots, views);
            srvs_changed = true;
            substituted.fetch_add(1, std::memory_order_relaxed);
         }
         if (composite)
         {
            state = &new_state; // This was the last draw that reads the scene
         }
      }

      ~Scope()
      {
         if (viewport_count != 0 && context) context->RSSetViewports(viewport_count, viewports);
         if (srvs_changed && context) context->PSSetShaderResources(0, slots, originals);
         if (state) state->substituting = starts;
      }

      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change

   private:
      static constexpr UINT slots = 16; // The composite uses 13 of them

      void UseLit(ID3D11Device* device, ID3D11DeviceContext* new_context, DeviceState& new_state, uint32_t shader_hash)
      {
         if (!new_state.lit_owner)
         {
            com_ptr<ID3D11RenderTargetView> target;
            com_ptr<ID3D11ShaderResourceView> view;
            com_ptr<ID3D11Resource> target_resource, source;
            new_context->OMGetRenderTargets(1, &target, nullptr);
            new_context->PSGetShaderResources(0, 1, &view);
            if (target) target->GetResource(&target_resource);
            if (view) view->GetResource(&source);
            D3D11_TEXTURE2D_DESC target_desc, source_desc;
            if (!GetDesc(target_resource.get(), target_desc) || !GetDesc(source.get(), source_desc) || !IsOutput(target_desc) || !IsScene(source_desc) || target_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || !CreateLit(device, new_state, target_desc.Format)) return;
            ID3D11RenderTargetView* const ours = new_state.lit_rtv.get();
            new_context->OMSetRenderTargets(1, &ours, nullptr);
            new_state.lit_owner = target_resource;
            new_state.lit_recorder = new_context;
            new_state.lit_bound = true;
         }
         if (new_state.lit_bound)
         {
            UINT count = UINT(std::size(viewports));
            new_context->RSGetViewports(&count, viewports);
            if (count == 1 && viewports[0].TopLeftX == 0.f && viewports[0].TopLeftY == 0.f && viewports[0].Width == float(output_width) && viewports[0].Height == float(output_height))
            {
               D3D11_VIEWPORT whole = viewports[0];
               whole.Width = float(render_width);
               whole.Height = float(render_height);
               new_context->RSSetViewports(1, &whole);
               context = new_context;
               viewport_count = 1;
            }
            lit_draws.fetch_add(1, std::memory_order_relaxed);
            return;
         }

         // Whether it reads it. Only the first draws of each shader are looked at, there are thousands
         uint8_t& looked_at = new_state.lit_readers[shader_hash];
         if (looked_at >= 4 && looked_at != 0xFF) return;
         if (looked_at != 0xFF) looked_at++;
         com_array<ID3D11ShaderResourceView, slots> bound;
         new_context->PSGetShaderResources(0, slots, &bound[0]);
         ID3D11ShaderResourceView* views[slots];
         bool reads = false;
         for (UINT i = 0; i < slots; i++)
         {
            views[i] = originals[i] = bound[i].get();
            if (!bound[i]) continue;
            com_ptr<ID3D11Resource> resource;
            bound[i]->GetResource(&resource);
            if (resource.get() != new_state.lit_owner.get()) continue;
            views[i] = new_state.lit_srv.get();
            reads = true;
         }
         if (shader_hash == reflections_hash) new_state.lit_done = true;
         if (!reads) return;
         for (UINT i = 0; i < slots; i++) retained[i] = bound[i];
         new_context->PSSetShaderResources(0, slots, views);
         context = new_context;
         srvs_changed = true;
         looked_at = 0xFF;
         lit_reads.fetch_add(1, std::memory_order_relaxed);
      }

      // The game should do that itself
      void SetViewport(ID3D11DeviceContext* new_context, const D3D11_TEXTURE2D_DESC& target)
      {
         UINT count = UINT(std::size(viewports));
         new_context->RSGetViewports(&count, viewports);
         const D3D11_VIEWPORT whole = { 0.f, 0.f, float(target.Width), float(target.Height), 0.f, 1.f };
         if (count == 1 && viewports[0].TopLeftX == 0.f && viewports[0].TopLeftY == 0.f && viewports[0].Width == whole.Width && viewports[0].Height == whole.Height) return;
         new_context->RSSetViewports(1, &whole);
         context = new_context;
         viewport_count = (std::max)(count, 1u);
      }

      DeviceState* state = nullptr;
      bool starts = false;
      bool srvs_changed = false;
      ID3D11ShaderResourceView* originals[slots] = {};
      com_array<ID3D11ShaderResourceView, slots> retained;
      D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
      UINT viewport_count = 0;
   };
}
