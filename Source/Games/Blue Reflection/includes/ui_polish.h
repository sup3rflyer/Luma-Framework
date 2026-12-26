#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include <safetyhook.hpp>

#include "hook_memory.h"
#include "shader_lookup.h"

// Engine & UI Rendering Polish for Blue Reflection:
//
// 1. 4K Legacy UI & IPU UV-Divisor Unlock (Option B):
//    BLUE_REFLECTION.exe divides hardcoded pixel rects by the loaded G1T texture's width/height in
//    data\x64\ui\*.g1t (quads 0x7A5F40 / 0x565440 / 0x567AC0 / 0x7A7DD0, 9-slices 0xCB9242, 3-slices 0xCBA859)
//    and data\x64\res_en\ipu\*.g1t (0x6F1E80), via four tiny getters:
//      - 0x006F3720 (G1T tex_info +0x30 width)  / 0x006F3620 (G1T tex_info +0x32 height)
//      - 0x000CD6C0 (single tex_info +0x30)     / 0x007C7FB0 (single tex_info +0x32)
//    Every ui/*.g1t and res_en/ipu/*.g1t entry carries a 12-byte extended G1T header (flags & 0x10) whose
//    dword at [ext + 4] is copied verbatim by 0xA25AE0 into [tex_info + 0x3C] and is 0x00000000 across all
//    vanilla PAKs (write-only in ktgl). When a remastered G1T packs 2x/4x textures and stores:
//      [ext + 4] = 0x4C550000u | vanilla_size_byte   // 'LU' magic + vanilla ((log2_h << 4) | log2_w)
//    D3D11 still creates the full 2x/4x GPU texture (0xA254C0 reads +0x30/+0x32 inline), while UV/layout
//    normalization divides by the vanilla logical dimensions. Vanilla PAKs have [tex_info + 0x3C] == 0 and
//    stay 100% unchanged.
//
// 2. Runtime Alpha-Weighted Mipchain + 16x Anisotropic Filtering for Single-Mip .kscl UI Textures:
//    Embedded KSLT textures only support MipLevels = 1, causing shimmering specks on foreshortened/flipping
//    sprites (99_cmn_short_loading.kscl diamonds, 99_cmn_loading.kscl, animated icons/cards). On first draw
//    by a textured layout pixel shader (ps#33..37), static single-mip UI textures (<= 2048x2048) lazily get
//    an odd-NPOT-exact, linear-space alpha-weighted full mipchain on GPU + 16x aniso sampler (preserving
//    AddressU/V/W). Cached via SetPrivateDataInterface so VRAM frees with the game's texture.
//
// 3. Analytical Rotated/Skewed UI Quad Silhouette Anti-Aliasing:
//    Replaces textured layout pixel shaders (ps#33..37) when drawing alpha-blended, UV-clamped sprites so
//    genuinely tilted quad edges (|ddx| and |ddy| both > 1% of |grad|) smoothly feather over 1 screen pixel
//    along [0, 1] UV borders, removing 1-spp staircase aliasing on tilted portrait cards while leaving
//    axis-aligned UI, 9-slices, tiled textures, and vector_fonts.h 100% untouched.
namespace UIPolish
{
   // G1T extended-header [ext + 4] -> [tex_info + 0x3C] magic tag for logical vanilla dimensions
   constexpr uint32_t kLogicalDimMagicMask = 0xFFFF0000u;
   constexpr uint32_t kLogicalDimMagic = 0x4C550000u; // 'LU' in upper 16 bits, low byte = ((log2_h << 4) | log2_w)

   // Layout pixel shaders (all textured .kscl layout shaders; vector_fonts uses vertexcolormodtex2d 0xECB3BF43)
   constexpr uint32_t ps33_hash = 0xC470F509u;
   constexpr uint32_t ps34_hash = 0xE2A52FDEu;
   constexpr uint32_t ps35_hash = 0xEF34DEF9u;
   constexpr uint32_t ps36_hash = 0x44DEA51Bu;
   constexpr uint32_t ps37_hash = 0x0EE451C3u;

   constexpr bool IsTexturedLayoutShader(uint32_t ps_hash)
   {
      return ps_hash == ps33_hash || ps_hash == ps34_hash || ps_hash == ps35_hash || ps_hash == ps36_hash || ps_hash == ps37_hash;
   }

   inline bool enabled = true;
   inline bool mipmaps_enabled = true;
   inline bool tilted_edge_aa_enabled = true;

   inline std::atomic<uint32_t> hooks_installed = 0;
   inline std::atomic<uint32_t> window_pane_hooks = 0;
   inline std::atomic<uintptr_t> g_exe_base = 0;
   inline std::atomic<uint32_t> active_hook_calls = 0;
   inline std::atomic<uint32_t> logical_dim_overrides = 0;
   inline std::atomic<uint32_t> tagged_resources = 0;
   inline std::atomic<uint32_t> built_mipchains = 0;
   inline std::atomic<uint32_t> mip_draws = 0;
   inline std::atomic<uint32_t> tilted_aa_draws = 0;
   inline std::atomic<uint32_t> window_pane_tagged = 0;
   inline std::atomic<uint32_t> window_pane_aa_skips = 0;

   // {B14E8C2A-61D3-4B0F-9D72-3A5F91C8E401}: cached full-mip ID3D11ShaderResourceView on original ID3D11Resource
   inline constexpr GUID mip_srv_guid = { 0xb14e8c2a, 0x61d3, 0x4b0f, { 0x9d, 0x72, 0x3a, 0x5f, 0x91, 0xc8, 0xe4, 0x01 } };
   // {B14E8C2A-61D3-4B0F-9D72-3A5F91C8E402}: 1-byte marker meaning "ineligible for runtime mipgen, don't re-check"
   inline constexpr GUID mip_skip_guid = { 0xb14e8c2a, 0x61d3, 0x4b0f, { 0x9d, 0x72, 0x3a, 0x5f, 0x91, 0xc8, 0xe4, 0x02 } };
   // {B14E8C2A-61D3-4B0F-9D72-3A5F91C8E403}: 1-byte marker set on textures drawn by ktgl::scl::CWindowPane (9-slice tiles)
   // so analytical tilted-quad edge AA skips internal 9-slice tile seams (e.g. Table Chat MEMBERS card) while keeping
   // standalone tilted sprites (portrait cards, save selection ribbon, menu diamonds) smoothly anti-aliased.
   inline constexpr GUID window_pane_guid = { 0xb14e8c2a, 0x61d3, 0x4b0f, { 0x9d, 0x72, 0x3a, 0x5f, 0x91, 0xc8, 0xe4, 0x03 } };

   struct HookCallGuard
   {
      HookCallGuard() { active_hook_calls.fetch_add(1u, std::memory_order_acquire); }
      ~HookCallGuard() { active_hook_calls.fetch_sub(1u, std::memory_order_release); }
   };

   inline bool IsReadableRange(uintptr_t addr, size_t len) noexcept
   {
      if (addr < 0x10000u || len == 0) return false;
      MEMORY_BASIC_INFORMATION mbi = {};
      if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
      const DWORD prot = mbi.Protect & 0xFFu;
      if (prot == PAGE_NOACCESS || prot == PAGE_EXECUTE || (mbi.Protect & PAGE_GUARD)) return false;
      const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
      return addr + len <= region_end;
   }

   inline bool IsWindowPaneResource(ID3D11Resource* res) noexcept
   {
      if (!res || window_pane_tagged.load(std::memory_order_relaxed) == 0u) return false;
      uint8_t marker = 0;
      UINT sz = sizeof(marker);
      return SUCCEEDED(res->GetPrivateData(window_pane_guid, &sz, &marker)) && sz >= 1u && marker != 0u;
   }

   // =========================================================================
   // Part 1: Logical Vanilla G1T Dimension Hooks (4K ui/*.g1t & res_en/ipu/*.g1t)
   // =========================================================================
   inline uint32_t DecodeLogicalDim(const uint8_t* tex_info, bool is_height) noexcept
   {
      if (!tex_info) return 0;
      const uint32_t tag = *reinterpret_cast<const uint32_t*>(tex_info + 0x3C);
      if ((tag & kLogicalDimMagicMask) == kLogicalDimMagic && (tag & 0xFF00u) == 0u)
      {
         const uint32_t shift = is_height ? ((tag >> 4) & 0xFu) : (tag & 0xFu);
         if (shift >= 1u && shift <= 15u)
         {
            logical_dim_overrides.fetch_add(1u, std::memory_order_relaxed);
            return 1u << shift;
         }
      }
      return *reinterpret_cast<const uint16_t*>(tex_info + (is_height ? 0x32u : 0x30u));
   }

   struct HookState
   {
      std::mutex mutex;
      bool attempted = false;
      SafetyHookInline hook_g1t_w;
      SafetyHookInline hook_g1t_h;
      SafetyHookInline hook_tex_w;
      SafetyHookInline hook_tex_h;
      safetyhook::MidHook hook_win_center;
      safetyhook::MidHook hook_win_edges;
      safetyhook::MidHook hook_win_frame;
      safetyhook::MidHook hook_win_9slice;
   };

   inline void TagTexInfoAsWindowPane(uintptr_t tex_info) noexcept
   {
      if (tex_info < 0x10000u || !IsReadableRange(tex_info, 0x38u)) return;
      // Mirrors 0x006F3650: bit 15 of [tex_info + 0x36] selects sRGB SRV (+0x10) vs linear SRV (+0x08)
      const uint16_t flags = *reinterpret_cast<const uint16_t*>(tex_info + 0x36u);
      uintptr_t srv_addr = *reinterpret_cast<const uintptr_t*>(tex_info + ((flags & 0x8000u) ? 0x10u : 0x08u));
      if (srv_addr < 0x10000u)
         srv_addr = *reinterpret_cast<const uintptr_t*>(tex_info + ((flags & 0x8000u) ? 0x08u : 0x10u));
      if (!IsReadableRange(srv_addr, 8u)) return;
      auto* const srv = reinterpret_cast<ID3D11ShaderResourceView*>(srv_addr);
      com_ptr<ID3D11Resource> res;
      srv->GetResource(&res);
      if (!res) return;
      uint8_t marker = 0;
      UINT sz = sizeof(marker);
      if (SUCCEEDED(res->GetPrivateData(window_pane_guid, &sz, &marker)) && sz >= 1u && marker != 0u) return;
      marker = 1u;
      if (SUCCEEDED(res->SetPrivateData(window_pane_guid, 1u, &marker)))
         window_pane_tagged.fetch_add(1u, std::memory_order_relaxed);
   }

   // MidHook right after CLayoutShader::Apply (+0xB8) inside CLayoutRenderer::DrawWindowPane (0x00D8A780):
   // rbx = CLayoutRenderer*, [rbx + 0x20] = CLayoutShader*, [shader + 0x88] = slot-0 tex_info* (1 = unchanged sentinel).
   // Tags the underlying ID3D11Resource* once with window_pane_guid so DrawScope skips tilted-edge-AA on legacy CWindowPane tiles.
   inline void OnWindowPaneApplyHook(safetyhook::Context& ctx)
   {
      const HookCallGuard guard;
      const uintptr_t renderer = ctx.rbx;
      if (!IsReadableRange(renderer + 0x20u, 8u)) return;
      const uintptr_t shader = *reinterpret_cast<const uintptr_t*>(renderer + 0x20u);
      if (!IsReadableRange(shader + 0x88u, 8u)) return;
      const uintptr_t tex_info = *reinterpret_cast<const uintptr_t*>(shader + 0x88u);
      TagTexInfoAsWindowPane(tex_info);
   }

   // MidHook inside CWindowPanePartsDrawInfo::Clone (0x00DAC5B1, right after [rbx+0x80] loads slot-0 tex_info* into rax):
   // CLayoutDrawList::Submit (0x00D86760) clones each visible CWindowPane sub-tile into a generic snapshot object before
   // PreparePicturePaneMaterial runs, so hooking Clone directly (exclusive to vtable 0x01437C08) runs ONLY for KSCL type-3
   // CWindowPane sub-tiles with zero overhead on standalone CPicturePanes. We count populated tiles on the parent CWindowPane
   // ([tile+0x50] -> [parent+0x120+k*8]) so multi-tile frames (e.g. 9-slice Table Chat MEMBERS card) suppress internal seam
   // feathering, while single-tile CWindowPanes (e.g. tilted TABLE CHAT cap_bg ribbon) keep smooth silhouette edge AA.
   inline void OnNineSliceTileHook(safetyhook::Context& ctx)
   {
      const HookCallGuard guard;
      constexpr uintptr_t kVtNineSliceTileProxy = 0x01437C08u;
      const uintptr_t base = g_exe_base.load(std::memory_order_relaxed);
      const uintptr_t proxy = ctx.rbx;
      if (!base || proxy < 0x10000u || !IsReadableRange(proxy, 0x10u)) return;
      if (*reinterpret_cast<const uintptr_t*>(proxy) != base + kVtNineSliceTileProxy) return;
      const uintptr_t tile = *reinterpret_cast<const uintptr_t*>(proxy + 0x08u);
      if (tile < 0x10000u || !IsReadableRange(tile, 0x80u)) return;
      const uintptr_t parent = *reinterpret_cast<const uintptr_t*>(tile + 0x50u);
      bool is_multi_tile = false;
      if (parent >= 0x10000u && IsReadableRange(parent + 0x120u, 9u * sizeof(uintptr_t)))
      {
         uint32_t populated = 0;
         for (uint32_t k = 0; k < 9u; k++)
         {
            const uintptr_t peer = *reinterpret_cast<const uintptr_t*>(parent + 0x120u + k * sizeof(uintptr_t));
            if (peer >= 0x10000u && IsReadableRange(peer + 0x78u, 1u) && *reinterpret_cast<const uint8_t*>(peer + 0x78u) != 0u)
            {
               if (++populated >= 2u)
               {
                  is_multi_tile = true;
                  break;
               }
            }
         }
      }
      else
      {
         const uint32_t tile_idx = *reinterpret_cast<const uint32_t*>(tile + 0x74u);
         is_multi_tile = (tile_idx < 9u && tile_idx != 4u);
      }
      if (!is_multi_tile) return;
      TagTexInfoAsWindowPane(ctx.rax);
   }

   inline HookState& Hooks()
   {
      static HookState* const instance = new HookState();
      return *instance;
   }

   inline uint32_t __fastcall DetourGetG1TWidth(const uint8_t* g1t_obj, int32_t idx)
   {
      if (g1t_obj && idx >= 0)
      {
         const uint8_t* const tex_info = *reinterpret_cast<const uint8_t* const*>(g1t_obj + 0x20 + int64_t(idx) * 8);
         if (tex_info) return DecodeLogicalDim(tex_info, false);
      }
      return Hooks().hook_g1t_w.fastcall<uint32_t>(g1t_obj, idx);
   }

   inline uint32_t __fastcall DetourGetG1THeight(const uint8_t* g1t_obj, int32_t idx)
   {
      if (g1t_obj && idx >= 0)
      {
         const uint8_t* const tex_info = *reinterpret_cast<const uint8_t* const*>(g1t_obj + 0x20 + int64_t(idx) * 8);
         if (tex_info) return DecodeLogicalDim(tex_info, true);
      }
      return Hooks().hook_g1t_h.fastcall<uint32_t>(g1t_obj, idx);
   }

   inline uint32_t __fastcall DetourGetTexInfoWidth(const uint8_t* tex_info, const void* unused)
   {
      if (tex_info) return DecodeLogicalDim(tex_info, false);
      return Hooks().hook_tex_w.fastcall<uint32_t>(tex_info, unused);
   }

   inline uint32_t __fastcall DetourGetTexInfoHeight(const uint8_t* tex_info, const void* unused)
   {
      if (tex_info) return DecodeLogicalDim(tex_info, true);
      return Hooks().hook_tex_h.fastcall<uint32_t>(tex_info, unused);
   }

   inline bool MatchBytes(const uint8_t* addr, const uint8_t* sig, size_t len)
   {
      if (!addr) return false;
      MEMORY_BASIC_INFORMATION mbi = {};
      if (!VirtualQuery(addr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
      const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
      if (reinterpret_cast<uintptr_t>(addr) + len > region_end) return false;
      return std::memcmp(addr, sig, len) == 0;
   }

   inline void InstallHooks()
   {
      auto& hs = Hooks();
      const std::lock_guard lock(hs.mutex);
      if (hs.attempted) return;
      hs.attempted = true;

      const auto* const base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
      if (!base) return;
      g_exe_base.store(reinterpret_cast<uintptr_t>(base), std::memory_order_release);

      // Exact verified machine-code signatures from BLUE_REFLECTION.exe (Steam x64)
      constexpr uint8_t sig_g1t_w[] = { 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x63, 0x44, 0x24, 0x10, 0x48, 0x8B, 0x4C, 0x24, 0x08, 0x48, 0x8B, 0x44, 0xC1, 0x20, 0x0F, 0xB7, 0x40, 0x30, 0xC3 };
      constexpr uint8_t sig_g1t_h[] = { 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x63, 0x44, 0x24, 0x10, 0x48, 0x8B, 0x4C, 0x24, 0x08, 0x48, 0x8B, 0x44, 0xC1, 0x20, 0x0F, 0xB7, 0x40, 0x32, 0xC3 };
      constexpr uint8_t sig_tex_w[] = { 0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x8B, 0x44, 0x24, 0x08, 0x0F, 0xB7, 0x40, 0x30, 0xC3 };
      constexpr uint8_t sig_tex_h[] = { 0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x8B, 0x44, 0x24, 0x08, 0x0F, 0xB7, 0x40, 0x32, 0xC3 };

      const auto install_one = [&](uintptr_t rva, const uint8_t* sig, size_t sig_len, void* detour, SafetyHookInline& slot) -> bool
      {
         const uint8_t* const target = base + rva;
         if (!MatchBytes(target, sig, sig_len)) return false;
         auto res = safetyhook::InlineHook::create(safetyhook::Allocator::global(), const_cast<uint8_t*>(target), detour);
         if (!res.has_value()) return false;
         slot = std::move(*res);
         return true;
      };

      uint32_t ok = 0;
      if (install_one(0x006F3720, sig_g1t_w, sizeof(sig_g1t_w), reinterpret_cast<void*>(&DetourGetG1TWidth), hs.hook_g1t_w)) ok++;
      if (install_one(0x006F3620, sig_g1t_h, sizeof(sig_g1t_h), reinterpret_cast<void*>(&DetourGetG1THeight), hs.hook_g1t_h)) ok++;
      if (install_one(0x000CD6C0, sig_tex_w, sizeof(sig_tex_w), reinterpret_cast<void*>(&DetourGetTexInfoWidth), hs.hook_tex_w)) ok++;
      if (install_one(0x007C7FB0, sig_tex_h, sizeof(sig_tex_h), reinterpret_cast<void*>(&DetourGetTexInfoHeight), hs.hook_tex_h)) ok++;

      hooks_installed.store(ok, std::memory_order_release);

      // 3 MidHooks inside CLayoutRenderer::DrawWindowPane (0x00D8A780) + 1 MidHook inside CWindowPanePartsDrawInfo::Clone (0x00DAC5B1)
      // for KSCL type-3 9-slice sub-tiles (vtable 0x01437C08, e.g. Table Chat MEMBERS card).
      constexpr uint8_t sig_win_ce[] = { 0x48, 0x8B, 0x4C, 0x24, 0x38, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x38 };
      constexpr uint8_t sig_win_fr[] = { 0x48, 0x8B, 0x06, 0x8B, 0x7B, 0x50, 0x48, 0x8B, 0xCE, 0xFF, 0x50, 0x38 };
      constexpr uint8_t sig_9slice[] = { 0x48, 0x89, 0x47, 0x18, 0x48, 0x8B, 0x44, 0x24, 0x28, 0x48, 0x89, 0x47, 0x20, 0x83, 0xFE, 0x01 };
      const auto install_mid = [&](uintptr_t rva, const uint8_t* sig, size_t sig_len, safetyhook::MidHookFn fn, safetyhook::MidHook& slot) -> bool
      {
         const uint8_t* const target = base + rva;
         if (!MatchBytes(target, sig, sig_len)) return false;
         auto res = safetyhook::MidHook::create(safetyhook::Allocator::global(), const_cast<uint8_t*>(target), fn, safetyhook::MidHook::StartDisabled);
         if (!res.has_value()) return false;
         slot = std::move(*res);
         (void)slot.enable();
         return true;
      };
      uint32_t win_ok = 0;
      if (install_mid(0x00D8A900u, sig_win_ce, sizeof(sig_win_ce), OnWindowPaneApplyHook, hs.hook_win_center)) win_ok++;
      if (install_mid(0x00D8AAC3u, sig_win_ce, sizeof(sig_win_ce), OnWindowPaneApplyHook, hs.hook_win_edges)) win_ok++;
      if (install_mid(0x00D8ABDAu, sig_win_fr, sizeof(sig_win_fr), OnWindowPaneApplyHook, hs.hook_win_frame)) win_ok++;
      if (install_mid(0x00DAC5B1u, sig_9slice, sizeof(sig_9slice), OnNineSliceTileHook, hs.hook_win_9slice)) win_ok++;
      window_pane_hooks.store(win_ok, std::memory_order_release);

      char msg[192];
      snprintf(msg, sizeof(msg), "Blue Reflection UIPolish: installed %u/4 logical G1T dimension hooks + %u/4 window/9-slice hooks", ok, win_ok);
      reshade::log::message((ok == 4 && win_ok == 4) ? reshade::log::level::info : reshade::log::level::warning, msg);
   }

   inline void Shutdown(bool process_terminating)
   {
      if (process_terminating) return;
      auto& hs = Hooks();
      const std::lock_guard lock(hs.mutex);
      if (hs.hook_win_center) (void)hs.hook_win_center.disable();
      if (hs.hook_win_edges) (void)hs.hook_win_edges.disable();
      if (hs.hook_win_frame) (void)hs.hook_win_frame.disable();
      if (hs.hook_win_9slice) (void)hs.hook_win_9slice.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_hook_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline)
         Sleep(0);
      hs.hook_win_center = {};
      hs.hook_win_edges = {};
      hs.hook_win_frame = {};
      hs.hook_win_9slice = {};
      hs.hook_g1t_w.reset();
      hs.hook_g1t_h.reset();
      hs.hook_tex_w.reset();
      hs.hook_tex_h.reset();
      hs.attempted = false;
      hooks_installed.store(0u, std::memory_order_release);
      window_pane_hooks.store(0u, std::memory_order_release);
   }

   // =========================================================================
   // Part 2 & 3: Runtime .kscl Alpha-Weighted Mipchain + Tilted-Quad Edge AA
   // =========================================================================
   struct CachedUISampler
   {
      com_ptr<ID3D11SamplerState> original; // Keeps key pointer alive against reuse
      com_ptr<ID3D11SamplerState> aniso;    // Null if point/comparison sampler
      bool is_clamped = false;
   };

   struct DeviceState
   {
      std::mutex mutex;
      std::unordered_map<ID3D11SamplerState*, CachedUISampler> samplers;
   };

   inline void RegisterShaders()
   {
      constexpr auto cs = reshade::api::pipeline_subobject_type::compute_shader;
      constexpr auto ps = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout MipCopy"), ShaderDefinition{ "Luma_BR_LayoutUI", cs, nullptr, "mip_copy_cs", { { "SRGB_ENCODE", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout MipCopy SRGB"), ShaderDefinition{ "Luma_BR_LayoutUI", cs, nullptr, "mip_copy_cs", { { "SRGB_ENCODE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout MipDown"), ShaderDefinition{ "Luma_BR_LayoutUI", cs, nullptr, "mip_down_cs" });

      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS33 AA"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps33_aa", { { "SATURATE_OUT", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS33 AA Sat"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps33_aa", { { "SATURATE_OUT", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS34 AA"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps34_aa", { { "SATURATE_OUT", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS34 AA Sat"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps34_aa", { { "SATURATE_OUT", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS35 AA"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps35_aa", { { "SATURATE_OUT", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS35 AA Sat"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps35_aa", { { "SATURATE_OUT", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS36 AA"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps36_aa", { { "SATURATE_OUT", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS36 AA Sat"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps36_aa", { { "SATURATE_OUT", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS37 AA"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps37_aa", { { "SATURATE_OUT", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Layout PS37 AA Sat"), ShaderDefinition{ "Luma_BR_LayoutUI", ps, nullptr, "layout_ps37_aa", { { "SATURATE_OUT", "1" } } });
   }

   inline void InvalidateResource(ID3D11Resource* res)
   {
      if (!res || tagged_resources.load(std::memory_order_acquire) == 0) return;
      UINT sz = 0;
      if (SUCCEEDED(res->GetPrivateData(mip_srv_guid, &sz, nullptr)) || sz > 0)
         res->SetPrivateData(mip_srv_guid, 0, nullptr);
      sz = 0;
      if (SUCCEEDED(res->GetPrivateData(mip_skip_guid, &sz, nullptr)) || sz > 0)
         res->SetPrivateData(mip_skip_guid, 0, nullptr);
   }

   inline bool OnCopyTextureRegion(reshade::api::command_list* cmd_list, reshade::api::resource, uint32_t, const reshade::api::subresource_box*, reshade::api::resource dest, uint32_t, const reshade::api::subresource_box*, reshade::api::filter_mode)
   {
      if (dest.handle && cmd_list && cmd_list->get_device()->get_api() == reshade::api::device_api::d3d11)
         InvalidateResource(reinterpret_cast<ID3D11Resource*>(dest.handle));
      return false;
   }

   inline bool OnCopyResource(reshade::api::command_list* cmd_list, reshade::api::resource, reshade::api::resource dest)
   {
      if (dest.handle && cmd_list && cmd_list->get_device()->get_api() == reshade::api::device_api::d3d11)
         InvalidateResource(reinterpret_cast<ID3D11Resource*>(dest.handle));
      return false;
   }

   inline bool OnUpdateTextureRegion(reshade::api::device* device, const reshade::api::subresource_data&, reshade::api::resource dest, uint32_t, const reshade::api::subresource_box*)
   {
      if (dest.handle && device && device->get_api() == reshade::api::device_api::d3d11)
         InvalidateResource(reinterpret_cast<ID3D11Resource*>(dest.handle));
      return false;
   }

   inline bool OnUpdateTextureRegionCommand(reshade::api::command_list* cmd_list, const reshade::api::subresource_data&, reshade::api::resource dest, uint32_t, const reshade::api::subresource_box*)
   {
      if (dest.handle && cmd_list && cmd_list->get_device()->get_api() == reshade::api::device_api::d3d11)
         InvalidateResource(reinterpret_cast<ID3D11Resource*>(dest.handle));
      return false;
   }

   inline void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
      reshade::register_event<reshade::addon_event::copy_resource>(OnCopyResource);
      reshade::register_event<reshade::addon_event::update_texture_region>(OnUpdateTextureRegion);
      reshade::register_event<reshade::addon_event::update_texture_region_command>(OnUpdateTextureRegionCommand);
   }

   inline void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
      reshade::unregister_event<reshade::addon_event::copy_resource>(OnCopyResource);
      reshade::unregister_event<reshade::addon_event::update_texture_region>(OnUpdateTextureRegion);
      reshade::unregister_event<reshade::addon_event::update_texture_region_command>(OnUpdateTextureRegionCommand);
   }

   constexpr bool IsSupportedColorFormat(DXGI_FORMAT fmt, bool& is_srgb)
   {
      switch (fmt)
      {
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_BC1_UNORM:
      case DXGI_FORMAT_BC2_UNORM:
      case DXGI_FORMAT_BC3_UNORM:
      case DXGI_FORMAT_BC7_UNORM:
         is_srgb = false;
         return true;
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_BC1_UNORM_SRGB:
      case DXGI_FORMAT_BC2_UNORM_SRGB:
      case DXGI_FORMAT_BC3_UNORM_SRGB:
      case DXGI_FORMAT_BC7_UNORM_SRGB:
         is_srgb = true;
         return true;
      default:
         is_srgb = false;
         return false;
      }
   }

   // Lookup or lazily create a 16x Anisotropic counterpart preserving AddressU/V/W & BorderColor (never calls D3D11 while holding mutex)
   inline void QuerySampler(ID3D11Device* device, DeviceState& state, ID3D11SamplerState* orig, com_ptr<ID3D11SamplerState>& out_aniso, bool& out_clamped)
   {
      out_aniso.reset();
      out_clamped = false;
      if (!orig) return;
      {
         const std::lock_guard lock(state.mutex);
         if (const auto it = state.samplers.find(orig); it != state.samplers.end())
         {
            out_aniso = it->second.aniso;
            out_clamped = it->second.is_clamped;
            return;
         }
      }
      D3D11_SAMPLER_DESC desc = {};
      orig->GetDesc(&desc);
      const bool clamped = (desc.AddressU == D3D11_TEXTURE_ADDRESS_CLAMP && desc.AddressV == D3D11_TEXTURE_ADDRESS_CLAMP);
      const bool is_comparison = (desc.Filter >= D3D11_FILTER_COMPARISON_MIN_MAG_MIP_POINT);
      const bool is_point = (desc.Filter == D3D11_FILTER_MIN_MAG_MIP_POINT || desc.Filter == D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR);
      com_ptr<ID3D11SamplerState> created;
      if (!is_comparison && !is_point)
      {
         D3D11_SAMPLER_DESC up = desc;
         up.Filter = D3D11_FILTER_ANISOTROPIC;
         up.MaxAnisotropy = 16;
         up.MinLOD = 0.f;
         up.MaxLOD = D3D11_FLOAT32_MAX;
         up.MipLODBias = 0.f;
         device->CreateSamplerState(&up, &created);
      }
      const std::lock_guard lock(state.mutex);
      auto [it, inserted] = state.samplers.try_emplace(orig);
      if (inserted)
      {
         it->second.original = orig;
         it->second.aniso = std::move(created);
         it->second.is_clamped = clamped;
      }
      out_aniso = it->second.aniso;
      out_clamped = it->second.is_clamped;
   }

   inline void MarkSkipMip(ID3D11Resource* res)
   {
      const uint8_t one = 1;
      res->SetPrivateData(mip_skip_guid, sizeof(one), &one);
      tagged_resources.fetch_add(1u, std::memory_order_release);
   }

   inline com_ptr<ID3D11ShaderResourceView> GetOrBuildMipSRV(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, ID3D11ShaderResourceView* orig_srv, ID3D11Resource* res)
   {
      if (!orig_srv || !res) return nullptr;

      com_ptr<ID3D11ShaderResourceView> cached;
      UINT sz = sizeof(ID3D11ShaderResourceView*);
      if (SUCCEEDED(res->GetPrivateData(mip_srv_guid, &sz, &cached)) && cached)
         return cached;

      uint8_t skip_flag = 0;
      sz = sizeof(skip_flag);
      if (SUCCEEDED(res->GetPrivateData(mip_skip_guid, &sz, &skip_flag)) && sz == sizeof(skip_flag))
         return nullptr;

      D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      res->GetType(&dim);
      if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) { MarkSkipMip(res); return nullptr; }

      D3D11_TEXTURE2D_DESC desc = {};
      static_cast<ID3D11Texture2D*>(res)->GetDesc(&desc);
      if (desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || desc.Usage == D3D11_USAGE_DYNAMIC)
      {
         MarkSkipMip(res);
         return nullptr;
      }
      if ((desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) != 0)
      {
         MarkSkipMip(res);
         return nullptr;
      }
      if (desc.Width < 8u || desc.Height < 8u || uint64_t(desc.Width) * desc.Height > 2048ull * 2048ull)
      {
         MarkSkipMip(res);
         return nullptr;
      }

      D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
      orig_srv->GetDesc(&srv_desc);
      if (srv_desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) { MarkSkipMip(res); return nullptr; }
      bool is_srgb = false;
      if (!IsSupportedColorFormat(srv_desc.Format, is_srgb))
      {
         MarkSkipMip(res);
         return nullptr;
      }

      const com_ptr<ID3D11ComputeShader> copy_cs = FindComputeShader(device_data, is_srgb ? CompileTimeStringHash("BR Layout MipCopy SRGB") : CompileTimeStringHash("BR Layout MipCopy"));
      const com_ptr<ID3D11ComputeShader> down_cs = FindComputeShader(device_data, CompileTimeStringHash("BR Layout MipDown"));
      if (!copy_cs || !down_cs) return nullptr; // Shaders not ready yet; retry on a later draw

      const UINT mip_count = (std::max)(std::bit_width(desc.Width), std::bit_width(desc.Height));
      if (mip_count <= 1u) { MarkSkipMip(res); return nullptr; }

      D3D11_TEXTURE2D_DESC dst_desc = {};
      dst_desc.Width = desc.Width;
      dst_desc.Height = desc.Height;
      dst_desc.MipLevels = mip_count;
      dst_desc.ArraySize = 1;
      dst_desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
      dst_desc.SampleDesc.Count = 1;
      dst_desc.Usage = D3D11_USAGE_DEFAULT;
      dst_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

      com_ptr<ID3D11Texture2D> dst_tex;
      if (FAILED(device->CreateTexture2D(&dst_desc, nullptr, &dst_tex))) return nullptr;

      D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
      uav_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
      uav_desc.Texture2D.MipSlice = 0;

      com_ptr<ID3D11UnorderedAccessView> mip0_uav;
      if (FAILED(device->CreateUnorderedAccessView(dst_tex.get(), &uav_desc, &mip0_uav))) return nullptr;

      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(context, device_data.uav_max_count);

      ID3D11ShaderResourceView* const null_srv = nullptr;
      ID3D11UnorderedAccessView* const null_uav = nullptr;

      // Mip 0: copy bit-exact from original SRV (decodes BC1/BC2/BC3/BC7/BGRA8 on GPU)
      ID3D11UnorderedAccessView* uav_ptr = mip0_uav.get();
      context->CSSetUnorderedAccessViews(0, 1, &uav_ptr, nullptr);
      context->CSSetShaderResources(0, 1, &orig_srv);
      context->CSSetShader(copy_cs.get(), nullptr, 0);
      context->Dispatch((desc.Width + 7u) / 8u, (desc.Height + 7u) / 8u, 1u);
      context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
      context->CSSetShaderResources(0, 1, &null_srv);

      // Mips 1..N-1: linear-space alpha-weighted odd-NPOT-exact downsample
      UINT w = desc.Width, h = desc.Height;
      bool ok = true;
      for (UINT m = 1u; m < mip_count; m++)
      {
         w = (std::max)(w / 2u, 1u);
         h = (std::max)(h / 2u, 1u);

         D3D11_SHADER_RESOURCE_VIEW_DESC prev_srv_desc = {};
         prev_srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
         prev_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         prev_srv_desc.Texture2D.MostDetailedMip = m - 1u;
         prev_srv_desc.Texture2D.MipLevels = 1u;

         uav_desc.Texture2D.MipSlice = m;

         com_ptr<ID3D11ShaderResourceView> prev_srv;
         com_ptr<ID3D11UnorderedAccessView> cur_uav;
         if (FAILED(device->CreateShaderResourceView(dst_tex.get(), &prev_srv_desc, &prev_srv)) ||
             FAILED(device->CreateUnorderedAccessView(dst_tex.get(), &uav_desc, &cur_uav)))
         {
            ok = false;
            break;
         }

         ID3D11ShaderResourceView* prev_ptr = prev_srv.get();
         ID3D11UnorderedAccessView* cur_ptr = cur_uav.get();
         context->CSSetUnorderedAccessViews(0, 1, &cur_ptr, nullptr);
         context->CSSetShaderResources(0, 1, &prev_ptr);
         context->CSSetShader(down_cs.get(), nullptr, 0);
         context->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
         context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
         context->CSSetShaderResources(0, 1, &null_srv);
      }

      compute_state.Restore(context);
      if (!ok) return nullptr;

      D3D11_SHADER_RESOURCE_VIEW_DESC final_srv_desc = {};
      final_srv_desc.Format = is_srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
      final_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      final_srv_desc.Texture2D.MostDetailedMip = 0u;
      final_srv_desc.Texture2D.MipLevels = mip_count;

      com_ptr<ID3D11ShaderResourceView> final_srv;
      if (FAILED(device->CreateShaderResourceView(dst_tex.get(), &final_srv_desc, &final_srv))) return nullptr;

      res->SetPrivateDataInterface(mip_srv_guid, final_srv.get());
      tagged_resources.fetch_add(1u, std::memory_order_release);
      built_mipchains.fetch_add(1u, std::memory_order_release);
      return final_srv;
   }

   inline bool FindLayoutAAPixelShaders(const DeviceData& device_data, uint32_t ps_hash, com_ptr<ID3D11PixelShader>& out_ps, com_ptr<ID3D11PixelShader>& out_ps_sat)
   {
      uint32_t id = 0, id_sat = 0;
      switch (ps_hash)
      {
      case ps33_hash: id = CompileTimeStringHash("BR Layout PS33 AA"); id_sat = CompileTimeStringHash("BR Layout PS33 AA Sat"); break;
      case ps34_hash: id = CompileTimeStringHash("BR Layout PS34 AA"); id_sat = CompileTimeStringHash("BR Layout PS34 AA Sat"); break;
      case ps35_hash: id = CompileTimeStringHash("BR Layout PS35 AA"); id_sat = CompileTimeStringHash("BR Layout PS35 AA Sat"); break;
      case ps36_hash: id = CompileTimeStringHash("BR Layout PS36 AA"); id_sat = CompileTimeStringHash("BR Layout PS36 AA Sat"); break;
      case ps37_hash: id = CompileTimeStringHash("BR Layout PS37 AA"); id_sat = CompileTimeStringHash("BR Layout PS37 AA Sat"); break;
      default: return false;
      }
      out_ps = FindPixelShader(device_data, id);
      out_ps_sat = FindPixelShader(device_data, id_sat);
      return out_ps != nullptr;
   }

   // Scoped binding for layout ps#33..37:
   // - Upgrades single-mip static UI textures at t0 to a GPU-generated alpha-weighted mipchain + 16x aniso sampler.
   // - Swaps to analytical tilted-quad edge-AA pixel shader when s0 is CLAMP and alpha blending is active.
   // - Exposes "limited_ps" so UnormRange::Draw & HDROutput::Cover use the saturated AA variant instead of reverting to stock bytecode.
   struct DrawScope
   {
      ID3D11DeviceContext* context = nullptr;
      com_ptr<ID3D11ShaderResourceView> orig_srv0;
      com_ptr<ID3D11SamplerState> orig_smp0;
      com_ptr<ID3D11PixelShader> orig_ps;
      com_ptr<ID3D11PixelShader> limited_ps; // Saturated AA shader for UnormRange / HDROutput::Cover
      bool swapped_srv = false;
      bool swapped_smp = false;
      bool swapped_ps = false;

      DrawScope(ID3D11Device* device, ID3D11DeviceContext* ctx, const DeviceData& device_data, DeviceState& state, uint32_t ps_hash)
      {
         if (!enabled || !device || !ctx || !IsTexturedLayoutShader(ps_hash)) return;

         ctx->PSGetSamplers(0, 1, &orig_smp0);
         com_ptr<ID3D11SamplerState> aniso_smp;
         bool is_clamped = false;
         if (orig_smp0) QuerySampler(device, state, orig_smp0.get(), aniso_smp, is_clamped);

         const bool want_mips = mipmaps_enabled && aniso_smp;
         const bool want_aa = tilted_edge_aa_enabled && is_clamped;
         com_ptr<ID3D11Resource> res;
         if (want_mips || want_aa)
         {
            ctx->PSGetShaderResources(0, 1, &orig_srv0);
            if (orig_srv0) orig_srv0->GetResource(&res);
         }

         if (want_mips && orig_srv0 && res)
         {
            if (const com_ptr<ID3D11ShaderResourceView> mip_srv = GetOrBuildMipSRV(device, ctx, device_data, orig_srv0.get(), res.get()))
            {
               ID3D11ShaderResourceView* const view = mip_srv.get();
               ctx->PSSetShaderResources(0, 1, &view);
               ID3D11SamplerState* const smp = aniso_smp.get();
               ctx->PSSetSamplers(0, 1, &smp);
               swapped_srv = true;
               swapped_smp = true;
               mip_draws.fetch_add(1u, std::memory_order_relaxed);
            }
         }

         if (want_aa)
         {
            if (IsWindowPaneResource(res.get()))
            {
               window_pane_aa_skips.fetch_add(1u, std::memory_order_relaxed);
            }
            else
            {
               com_ptr<ID3D11BlendState> blend;
               FLOAT factor[4];
               UINT sample_mask = 0;
               ctx->OMGetBlendState(&blend, factor, &sample_mask);
               if (blend)
               {
                  D3D11_BLEND_DESC bdesc = {};
                  blend->GetDesc(&bdesc);
                  const auto& rt0 = bdesc.RenderTarget[0];
                  const bool alpha_blended = rt0.BlendEnable && rt0.BlendOp == D3D11_BLEND_OP_ADD &&
                     rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA &&
                     (rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA || rt0.DestBlend == D3D11_BLEND_ONE);
                  if (alpha_blended)
                  {
                     com_ptr<ID3D11PixelShader> aa_ps, aa_ps_sat;
                     if (FindLayoutAAPixelShaders(device_data, ps_hash, aa_ps, aa_ps_sat))
                     {
                        ctx->PSGetShader(&orig_ps, nullptr, nullptr);
                        ctx->PSSetShader(aa_ps.get(), nullptr, 0);
                        limited_ps = aa_ps_sat ? aa_ps_sat : aa_ps;
                        swapped_ps = true;
                        tilted_aa_draws.fetch_add(1u, std::memory_order_relaxed);
                     }
                  }
               }
            }
         }

         if (swapped_srv || swapped_smp || swapped_ps) context = ctx;
      }

      ~DrawScope()
      {
         if (!context) return;
         if (swapped_ps) context->PSSetShader(orig_ps.get(), nullptr, 0);
         if (swapped_smp)
         {
            ID3D11SamplerState* const smp = orig_smp0.get();
            context->PSSetSamplers(0, 1, &smp);
         }
         if (swapped_srv)
         {
            ID3D11ShaderResourceView* const view = orig_srv0.get();
            context->PSSetShaderResources(0, 1, &view);
         }
      }

      DrawScope(const DrawScope&) = delete;
      DrawScope& operator=(const DrawScope&) = delete;
   };
}
