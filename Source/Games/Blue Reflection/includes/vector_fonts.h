#pragma once

#include <safetyhook.hpp>

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>

// Text at the resolution of the screen for Blue Reflection (2017 DX11).
// The game draws every text box into three textures (text, outline, shadow) that have one pixel per unit of its 1920x1080 layout, from glyphs that
// are about twice as large as that. At 4K those textures are stretched again when they are drawn on the screen, which is what makes text soft.
//  - Phase 1: the textures of new text boxes are S times larger (S = output height / 1080), and all that is drawn into them is scaled by S.
//    The layout never finds out: everything that reads the size of such a texture gets the logical size. The game gives all three textures the
//    same glyph positions (0x00DB3330 only adds the offsets of outlines and shadows when it isn't called by 0x00DB34B0), so they stay aligned.
//  - Phase 2: the game cuts the bearings and the size of every glyph down to whole logical units, which are S pixels now. We put the fractions back.
//    The pen stays where the game has it, so spacing and line breaks don't change.
// All sites are only used if all of their bytes are the expected ones.
namespace VectorFonts
{
   inline bool text_resolution_enabled = true; // Applies to text boxes when they are created, or when their text changes
   inline bool exact_glyphs_enabled = true;
   inline bool outline_fix_enabled = true; // Fixes missing/chamfered diagonal corners in 0x00D76F40 (CalcOutlineOffset)
   inline bool apostrophe_wrap_fix_enabled = true; // Treats ' / ’ as word chars in 0x00DA6030 so contractions don't split across line breaks

   constexpr float kMinScale = 1.01f; // Below that everything is left as it is
   constexpr float kMaxScale = 4.f;
   constexpr int32_t kMaxDimension = 8192;                // Of a scaled texture. The scale is lowered for boxes that would be larger
   constexpr uint64_t kMaxTotalBytes = 1024ull << 20;     // Of all scaled textures. New ones get the original size above that
   constexpr uint32_t kMaxInstallTries = 600;

   // What a texture of a text box should be like
   struct Plan
   {
      int32_t width = 0, height = 0;
      float scale = 1.f;
      bool operator==(const Plan&) const = default;
   };

   struct BoxTexture
   {
      int32_t logical_width = 0, logical_height = 0;
      Plan wanted; // Before the budget was checked, so that a box that didn't fit isn't created again each time
      Plan actual;
      uint32_t icon_generation = 0; // Redraws cached inline button icons when controller prompt family changes
      uint64_t Bytes() const { return uint64_t(actual.width) * uint64_t(actual.height) * 4u; } // 8 bits per channel, no mips
   };

   using CreateTextureFn = void* (*)(void* context, int32_t width, int32_t height, int32_t mips, uint32_t format, uint32_t a6, uint32_t a7);
   using TextPassFn = uint8_t (*)(void* renderer, uint32_t mask, void* cache, void* texture, uintptr_t a5, void* style, void* a7);
   using EmitQuadIntFn = void (*)(void* context, const int32_t* positions, const float* uvs, const uint32_t* colors, float z);
   using EmitQuadFloatFn = void (*)(void* context, const float* positions, const float* uvs, const uint32_t* colors, float z);
   using CalcOutlineOffsetFn = void (*)(float* out_x, float* out_y, int32_t dir_idx, const uint8_t* style);
   using IsWordCharFn = uint8_t (*)(uint16_t ch);
   using CheckKinsokuHeadFn = uint8_t (*)(void* self, uint16_t ch);

   enum MidSite : uint32_t { Destroy, ResizeWidth, ResizeHeight, JobSize, ClipSize, Icon, GlyphTransformed, GlyphPlain, MidSiteCount };
   constexpr uint32_t kPhase1MidSites = GlyphTransformed; // The first ones

   struct State
   {
      safetyhook::InlineHook create_hook, pass_hook, emit_hook, outline_hook, is_word_char_hook, check_kinsoku_head_hook;
      safetyhook::MidHook mid_hooks[MidSiteCount];
      uint32_t tries = 0;
      bool install_done = false;
      std::string status = "Waiting for game code...";

      // Written before the hooks are enabled
      uintptr_t base = 0;
      CreateTextureFn create_original = nullptr;
      TextPassFn pass_original = nullptr;
      EmitQuadIntFn emit_original = nullptr;
      EmitQuadFloatFn emit_float = nullptr;
      CalcOutlineOffsetFn outline_original = nullptr;
      IsWordCharFn is_word_char_original = nullptr;
      CheckKinsokuHeadFn check_kinsoku_head_original = nullptr;

      std::shared_mutex mutex; // "textures", only held for a moment
      std::unordered_map<uintptr_t, BoxTexture> textures; // By ktgl::CDX11Texture*
   };
   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   inline std::atomic<bool> scale_active = false, exact_active = false, outline_active = false, apostrophe_wrap_active = false; // Copies of the settings for the game's threads
   inline std::atomic<uint32_t> icon_generation = 0;
   inline void NotifyIconsChanged() { icon_generation.fetch_add(1, std::memory_order_relaxed); }
   inline std::atomic<uint32_t> active_calls = 0;
   // For the interface and the dev tools
   inline std::atomic<bool> phase1_ok = false, phase2_ok = false, outline_fix_ok = false, apostrophe_wrap_fix_ok = false;
   inline std::atomic<float> output_scale = 1.f;
   inline std::atomic<uint32_t> tracked_textures = 0, native_fallbacks = 0;
   inline std::atomic<uint64_t> tracked_bytes = 0;
   inline std::atomic<uint64_t> scaled_passes_count = 0, exact_glyphs_count = 0, scaled_icons_count = 0;
   inline std::atomic<uint64_t> outline_calls_count = 0, outline_corner_fixes_count = 0, outline_zero_diag_fixes_count = 0;
   inline std::atomic<uint64_t> apostrophe_word_hits = 0, apostrophe_kinsoku_skips = 0;
   inline std::atomic<float> last_outline_width = 0.f, last_outline_scale_x = 0.f, last_outline_scale_y = 0.f;
   // Why glyphs of scaled text boxes stayed at the game's positions. Off: switched off. Squashed, Vertical, Faded: not supported (see "OnGlyphTransformed").
   // NoGlyph: the font's record wasn't found, which should never happen. Small: less than a pixel. Mismatch: not where the font's record puts it, which should never happen either
   enum ExactReject : uint32_t { Off, Squashed, Vertical, Faded, NoGlyph, Small, Mismatch, ExactRejectCount };
   constexpr const char* kExactRejectNames[ExactRejectCount] = { "off", "squashed", "vertical", "faded", "no_glyph", "small", "mismatch" };
   inline std::atomic<uint64_t> exact_rejects[ExactRejectCount] = {};
   inline std::atomic<uint32_t> line_squashed = 0, line_faded = 0;
   inline std::atomic<float> line_min_scale_x = 1.f;
   inline void ResetLineMetrics()
   {
      line_squashed.store(0, std::memory_order_relaxed);
      line_faded.store(0, std::memory_order_relaxed);
      line_min_scale_x.store(1.f, std::memory_order_relaxed);
   }
   inline void RecordLineScaleX(float sx)
   {
      if (!(sx > 0.f && sx < 1.f)) return;
      float cur = line_min_scale_x.load(std::memory_order_relaxed);
      while (sx < cur && !line_min_scale_x.compare_exchange_weak(cur, sx, std::memory_order_relaxed)) {}
   }
   inline void Reject(ExactReject reason)
   {
      exact_rejects[reason].fetch_add(1, std::memory_order_relaxed);
      if (reason == Squashed) line_squashed.fetch_add(1, std::memory_order_relaxed);
      else if (reason == Faded) line_faded.fetch_add(1, std::memory_order_relaxed);
   }

   inline float TotalVramMB() { return float(double(tracked_bytes.load(std::memory_order_relaxed)) / (1024. * 1024.)); }

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
      ActiveCallGuard(const ActiveCallGuard&) = delete;
      ActiveCallGuard& operator=(const ActiveCallGuard&) = delete;
   };

   // The text pass that runs on this thread. The factors of the axes differ from the scale by the rounding of the texture's size
   inline thread_local float active_text_scale = 1.f;
   inline thread_local float active_scale_x = 1.f, active_scale_y = 1.f;

   struct TextScaleGuard
   {
      const float scale = active_text_scale, x = active_scale_x, y = active_scale_y;
      explicit TextScaleGuard(const BoxTexture* box)
      {
         const bool scaled = box && box->actual.scale > kMinScale;
         active_text_scale = scaled ? box->actual.scale : 1.f;
         active_scale_x = scaled ? float(box->actual.width) / float(box->logical_width) : 1.f;
         active_scale_y = scaled ? float(box->actual.height) / float(box->logical_height) : 1.f;
      }
      ~TextScaleGuard()
      {
         active_text_scale = scale;
         active_scale_x = x;
         active_scale_y = y;
      }
      TextScaleGuard(const TextScaleGuard&) = delete;
      TextScaleGuard& operator=(const TextScaleGuard&) = delete;
   };

   // The positions of the next glyph with fractions, from the code that prepares it to the function that emits it
   struct ExactQuad
   {
      const int32_t* owner = nullptr; // The game's integer positions
      float positions[8] = {}, uvs[8] = {};
   };
   inline thread_local ExactQuad exact_quad;

   // --- Sizes and the table of textures ---

   inline float ScaleForOutput(uint32_t height)
   {
      return std::clamp(float(height) / 1080.f, 1.f, kMaxScale);
   }

   inline Plan PlanFor(int32_t width, int32_t height, float scale)
   {
      const Plan native = { width, height, 1.f };
      if (width <= 0 || height <= 0 || !(scale > kMinScale)) return native;
      scale = (std::min)({ scale, float(kMaxDimension) / float(width), float(kMaxDimension) / float(height) });
      if (scale <= kMinScale) return native;
      return { std::clamp(int32_t(std::lround(float(width) * scale)), 1, kMaxDimension), std::clamp(int32_t(std::lround(float(height) * scale)), 1, kMaxDimension), scale };
   }

   inline float WantedScale()
   {
      return scale_active.load(std::memory_order_relaxed) ? output_scale.load(std::memory_order_relaxed) : 1.f;
   }

   inline bool Find(uintptr_t texture, BoxTexture& out)
   {
      if (tracked_textures.load(std::memory_order_acquire) == 0) return false;
      auto& s = Get();
      const std::shared_lock lock(s.mutex);
      const auto it = s.textures.find(texture);
      if (it == s.textures.end()) return false;
      out = it->second;
      return true;
   }

   inline void Forget(uintptr_t texture)
   {
      BoxTexture box;
      if (!Find(texture, box)) return; // Nearly every texture of the game
      auto& s = Get();
      const std::unique_lock lock(s.mutex);
      const auto it = s.textures.find(texture);
      if (it == s.textures.end()) return;
      tracked_bytes.fetch_sub(it->second.Bytes(), std::memory_order_relaxed);
      s.textures.erase(it);
      tracked_textures.store(uint32_t(s.textures.size()), std::memory_order_release);
   }

   // Replaces what was known about an earlier texture at the same address
   inline void Remember(uintptr_t texture, const BoxTexture& box)
   {
      auto& s = Get();
      const std::unique_lock lock(s.mutex);
      BoxTexture& entry = s.textures[texture];
      tracked_bytes.fetch_sub(entry.Bytes(), std::memory_order_relaxed); // Zero for a new one
      entry = box;
      tracked_bytes.fetch_add(entry.Bytes(), std::memory_order_relaxed);
      tracked_textures.store(uint32_t(s.textures.size()), std::memory_order_release);
   }

   // Return addresses of the calls that create the three textures of a text box: when the box is loaded, and when its size has changed
   constexpr uint32_t kTextCreateReturns[6] = { 0x00D7B265u, 0x00D7B295u, 0x00D7B2C5u, 0x00D7C87Cu, 0x00D7C8BBu, 0x00D7C8FAu };
   inline bool IsTextCreate(uintptr_t return_rva)
   {
      return std::find(std::begin(kTextCreateReturns), std::end(kTextCreateReturns), return_rva) != std::end(kTextCreateReturns);
   }

   // --- Phase 1 ---

   // 0x00A22B70: creates a texture, about 50 callers
   inline void* OnCreateTexture(void* context, int32_t width, int32_t height, int32_t mips, uint32_t format, uint32_t a6, uint32_t a7)
   {
      const uintptr_t return_address = reinterpret_cast<uintptr_t>(_ReturnAddress());
      const ActiveCallGuard guard;
      auto& s = Get();
      if (!IsTextCreate(return_address - s.base)) return s.create_original(context, width, height, mips, format, a6, a7);

      BoxTexture box;
      box.logical_width = width;
      box.logical_height = height;
      box.wanted = box.actual = PlanFor(width, height, WantedScale());
      box.icon_generation = icon_generation.load(std::memory_order_relaxed);
      if (box.actual.scale > 1.f && tracked_bytes.load(std::memory_order_relaxed) + box.Bytes() > kMaxTotalBytes)
      {
         box.actual = { width, height, 1.f };
         native_fallbacks.fetch_add(1, std::memory_order_relaxed);
      }
      void* texture = s.create_original(context, box.actual.width, box.actual.height, mips, format, a6, a7);
      if (!texture && box.actual.scale > 1.f)
      {
         box.actual = { width, height, 1.f };
         native_fallbacks.fetch_add(1, std::memory_order_relaxed);
         texture = s.create_original(context, width, height, mips, format, a6, a7);
      }
      if (texture) Remember(reinterpret_cast<uintptr_t>(texture), box);
      return texture;
   }

   // 0x00A3FB40: ktgl::CDX11Texture::~CDX11Texture(this), before anything is released
   inline void OnDestroyTexture(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      Forget(ctx.rcx);
   }

   // The game reads the size with "movzx r32, word ptr [texture + 0x40]" (width) and "+ 0x42" (height). None of our sites use the register of the
   // texture for anything else afterwards, so we point it to this instead
   struct FakeTexture
   {
      uint8_t unused[0x40] = {};
      uint16_t width = 0, height = 0;
   };
   static_assert(offsetof(FakeTexture, width) == 0x40 && offsetof(FakeTexture, height) == 0x42);
   inline thread_local FakeTexture fake_texture;

   inline void UseLogicalSize(uintptr_t& texture)
   {
      BoxTexture box;
      if (!Find(texture, box)) return;
      fake_texture.width = uint16_t(box.logical_width);
      fake_texture.height = uint16_t(box.logical_height);
      texture = reinterpret_cast<uintptr_t>(&fake_texture);
   }

   // 0x00D7C7FA: movzx ecx, word [rax+0x40], compared with the width of the box. The box is about to draw its text again, and creates new textures first
   // if the size is another one. That is also how boxes follow a new output size or setting: no box is 0xFFFF wide (it is compared with a sign)
   inline void OnResizeWidth(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      BoxTexture box;
      if (!Find(ctx.rax, box)) return;
      const bool outdated = box.wanted != PlanFor(box.logical_width, box.logical_height, WantedScale())
         || box.icon_generation != icon_generation.load(std::memory_order_relaxed);
      fake_texture.width = outdated ? uint16_t(0xFFFF) : uint16_t(box.logical_width);
      fake_texture.height = uint16_t(box.logical_height);
      ctx.rax = reinterpret_cast<uintptr_t>(&fake_texture);
   }

   // 0x00D7C81C: movzx eax, word [rax+0x42]
   inline void OnResizeHeight(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      UseLogicalSize(ctx.rax);
   }

   // 0x00DB9190: movzx eax, word [r8+0x40] / mov [rsp+0x30], eax / movzx eax, word [r8+0x42] (0x00DB9199) / mov r8, [rdi]: the size that text is wrapped to
   inline void OnJobSize(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      UseLogicalSize(ctx.r8);
   }

   // 0x00DB35E7: movzx ecx, word [r15+0x42] / movzx eax, word [r15+0x40] (0x00DB35EC), the rectangle that glyphs are clipped to. In the text pass, which doesn't use r15 after that
   inline void OnClipSize(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      UseLogicalSize(ctx.r15);
   }

   // 0x00DB34B0: draws one of the three textures (1 shadow, 2 outline, 4 text), all with the same glyph positions. The viewport is the real size of the texture
   inline uint8_t OnTextPass(void* renderer, uint32_t mask, void* cache, void* texture, uintptr_t a5, void* style, void* a7)
   {
      const ActiveCallGuard guard;
      BoxTexture box;
      const TextScaleGuard scale(Find(reinterpret_cast<uintptr_t>(texture), box) ? &box : nullptr);
      if (active_text_scale > kMinScale) scaled_passes_count.fetch_add(1, std::memory_order_relaxed);
      return Get().pass_original(renderer, mask, cache, texture, a5, style, a7);
   }

   // 0x00A18AF0: turns the integer positions { x0,y0, x1,y0, x0,y1, x1,y1 } into floats for 0x00A18660. Only used for glyphs
   inline void OnEmitQuad(void* context, const int32_t* positions, const float* uvs, const uint32_t* colors, float z)
   {
      const ActiveCallGuard guard;
      const auto& s = Get();
      const bool exact = exact_quad.owner != nullptr && exact_quad.owner == positions;
      exact_quad.owner = nullptr;
      if (!(active_text_scale > kMinScale))
      {
         s.emit_original(context, positions, uvs, colors, z);
         return;
      }
      float scaled[8];
      for (uint32_t i = 0; i < 8; i++)
         scaled[i] = (exact ? exact_quad.positions[i] : float(positions[i])) * (i % 2 == 0 ? active_scale_x : active_scale_y);
      s.emit_float(context, scaled, exact ? exact_quad.uvs : uvs, colors, z);
      if (exact) exact_glyphs_count.fetch_add(1, std::memory_order_relaxed);
   }

   // 0x00CD10BB, in the callback for pictures between the text (buttons): they don't go through 0x00A18AF0. [rsp+0x60]: float x0, y0, x1, y1
   inline void OnInlineIcon(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!(active_text_scale > kMinScale)) return;
      auto* const rect = reinterpret_cast<float*>(ctx.rsp + 0x60u);
      for (uint32_t i = 0; i < 4; i++) rect[i] *= i % 2 == 0 ? active_scale_x : active_scale_y;
      scaled_icons_count.fetch_add(1, std::memory_order_relaxed);
   }

   // --- Phase 2 ---

   // Glyph record of a G1N font (12 bytes). There is more, for vertical text
   struct GlyphMetrics
   {
      uint8_t width, height;
      int8_t left, baseline;
   };

   // One axis of a glyph. The game's edges (before clipping), the exact ones, what the box shows, and the texture coordinates of the glyph
   struct ExactAxis
   {
      int32_t game[2];
      float exact[2];
      int32_t clip[2];
      float uv[2];
   };

   // Cuts the glyph off where the game does. Where the game shows all of it the fractions must not push it out of the box (letters have no margin at the
   // bottom of their cell), so that edge stops there. "edges" are the ones that the game is about to draw. False if they are not from this glyph
   inline bool ClipAxis(const ExactAxis& a, int32_t edge0, int32_t edge1, float out_edges[2], float out_uvs[2])
   {
      if (edge0 != (std::max)(a.game[0], a.clip[0]) || edge1 != (std::min)(a.game[1], a.clip[1])) return false;
      const float uv_per_unit = (a.uv[1] - a.uv[0]) / (a.exact[1] - a.exact[0]);
      out_edges[0] = (std::max)(a.exact[0], float(a.clip[0]));
      out_edges[1] = (std::min)(a.exact[1], float(a.clip[1]));
      out_uvs[0] = a.game[0] < a.clip[0] ? a.uv[0] + (out_edges[0] - a.exact[0]) * uv_per_unit : a.uv[0];
      out_uvs[1] = a.game[1] > a.clip[1] ? a.uv[0] + (out_edges[1] - a.exact[0]) * uv_per_unit : a.uv[1];
      return true;
   }

   template <typename T>
   inline T Read(uintptr_t address)
   {
      T value;
      std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
      return value;
   }

   // Finds the glyph that a quad was made from, the same way as the game does (0x00DC9DD0).
   // The renderer has its glyph cache at +0x88 only while quads are added. 0x00DC9280 moves it to +0x80 and clears +0x88 before anything is drawn, and
   // that is also where the code that draws gets the texture of the glyphs from
   inline bool FindGlyph(uintptr_t renderer, uintptr_t quad, GlyphMetrics& out, float out_uv[4])
   {
      const uintptr_t cache = Read<uintptr_t>(renderer + 0x80u), node = Read<uintptr_t>(quad + 0x10u);
      if (cache == 0 || node == 0) return false;
      const uintptr_t file = Read<uintptr_t>(cache + 0x10u);
      const uintptr_t font = file != 0 ? Read<uintptr_t>(file + 0x18u) : 0;
      if (font == 0) return false;
      const uint32_t key = Read<uint32_t>(node + 0x14u); // Character, face << 16, palette << 24
      const uintptr_t face = font + Read<uint32_t>(font + 0x20u + ((key >> 16) & 0xFFu) * 4u);
      const uint32_t index = Read<uint16_t>(face + (key & 0xFFFFu) * 2u);
      out = Read<GlyphMetrics>(face + 0x20000u + index * 12u);
      std::memcpy(out_uv, reinterpret_cast<const void*>(node), 16);
      return true;
   }

   // The game: x0 = pen + trunc(left * scale_x), y0 = pen - trunc(baseline * scale_y), x1 = x0 + trunc(width * scale_x), y1 = y0 + trunc(height * scale_y).
   // "offset_x", "offset_y": of the line. "positions" are the sum, clipped
   inline void PrepareExactQuad(uintptr_t renderer, uintptr_t quad, int32_t offset_x, int32_t offset_y, const int32_t* positions, const uint32_t* colors)
   {
      exact_quad.owner = nullptr;
      if (!(active_text_scale > kMinScale)) return;
      if (!exact_active.load(std::memory_order_relaxed)) return Reject(Off);
      if (Read<uint32_t>(renderer + 0x50u) != 0) return Reject(Vertical); // Has other bearings
      if (std::memcmp(colors, reinterpret_cast<const void*>(quad + 0x1Cu), 16) != 0) return Reject(Faded); // At the edge of the box, which was calculated from these positions
      GlyphMetrics glyph;
      float uv[4]; // u0, v0, u1, v1
      if (!FindGlyph(renderer, quad, glyph, uv)) return Reject(NoGlyph);
      const float scale_x = Read<float>(renderer + 0x24u), scale_y = Read<float>(renderer + 0x28u);
      const float width = float(glyph.width) * scale_x, height = float(glyph.height) * scale_y;
      if (!(width >= 1.f && width < 4096.f && height >= 1.f && height < 4096.f)) return Reject(Small);
      const float left = float(glyph.left) * scale_x, baseline = float(glyph.baseline) * scale_y;

      ExactAxis x = { { Read<int32_t>(quad) + offset_x, Read<int32_t>(quad + 8u) + offset_x }, {}, { -(1 << 24), 1 << 24 }, { uv[0], uv[2] } };
      ExactAxis y = { { Read<int32_t>(quad + 4u) + offset_y, Read<int32_t>(quad + 12u) + offset_y }, {}, { -(1 << 24), 1 << 24 }, { uv[1], uv[3] } };
      if (x.game[1] - x.game[0] != int32_t(width) || y.game[1] - y.game[0] != int32_t(height)) return Reject(Mismatch);
      x.exact[0] = float(x.game[0]) + (left - std::trunc(left));
      x.exact[1] = x.exact[0] + width;
      y.exact[0] = float(y.game[0]) - (baseline - std::trunc(baseline));
      y.exact[1] = y.exact[0] + height;
      if (Read<uint8_t>(renderer + 0x44u) != 0)
      {
         x.clip[0] = Read<int32_t>(renderer + 0x34u);
         y.clip[0] = Read<int32_t>(renderer + 0x38u);
         x.clip[1] = Read<int32_t>(renderer + 0x3Cu);
         y.clip[1] = Read<int32_t>(renderer + 0x40u);
      }
      float px[2], py[2], u[2], v[2];
      if (!ClipAxis(x, positions[0], positions[6], px, u) || !ClipAxis(y, positions[1], positions[7], py, v)) return Reject(Mismatch);
      for (uint32_t i = 0; i < 4; i++)
      {
         exact_quad.positions[i * 2] = px[i % 2];
         exact_quad.positions[i * 2 + 1] = py[i / 2];
         exact_quad.uvs[i * 2] = u[i % 2];
         exact_quad.uvs[i * 2 + 1] = v[i / 2];
      }
      exact_quad.owner = positions;
   }

   // 0x00DC9191 in 0x00DC8CF0, which draws a line of text: movss xmm0, [rbx+rsi+0x18], after the quad was clipped and colored, and right before 0x00A18AF0
   inline void OnGlyphTransformed(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      exact_quad.owner = nullptr;
      // The last arguments of the function: lines that are too long for their box are squashed, and have their glyphs at rounded positions
      const float line_sx = Read<float>(ctx.rbp + 0xB0u), line_sy = Read<float>(ctx.rbp + 0xB8u);
      if (line_sx != 1.f || line_sy != 1.f)
      {
         RecordLineScaleX(line_sx);
         if (active_text_scale > kMinScale) Reject(Squashed);
         else line_squashed.fetch_add(1, std::memory_order_relaxed);
         return;
      }
      PrepareExactQuad(ctx.rdi, ctx.rbx + ctx.rsi, Read<int32_t>(ctx.rbp + 0xA0u), Read<int32_t>(ctx.rbp + 0xA8u), reinterpret_cast<const int32_t*>(ctx.rsp + 0x58u), reinterpret_cast<const uint32_t*>(ctx.rsp + 0x48u));
   }

   // 0x00DC8C48 in 0x00DC8AA0: the same without a transform. Nothing in the game calls it
   inline void OnGlyphPlain(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      PrepareExactQuad(ctx.rdi, ctx.rbx + ctx.rsi, 0, 0, reinterpret_cast<const int32_t*>(ctx.rbp - 0x19u), reinterpret_cast<const uint32_t*>(ctx.rbp - 0x29u));
   }

   // --- Outline corner fix ---

   // Return address of call 0x00D76F40 inside 0x00D8BEB0 (cached layout text boxes, which apply out_x/out_y directly as float matrix translations).
   // The other caller (0x00DB2D27 in 0x00DB2BF0, direct-to-screen text) truncates out_x/out_y via cvttss2si, so it gets rounded integers.
   constexpr uint32_t kOutlineFloatReturnRva = 0x00D8BFB0u;

   // 0x00D76F40: computes one of the 8 outline offsets (in 1080p logical units) from style->outline_width (+0x58) and scale (+0x18/+0x1C).
   // Vanilla computes round(kScale[i] * w * scale) with kScale = {1,1,1,1, 0.7171,...}. Whenever 0.5 <= w*scale < 0.697 (e.g. FreeSpace titles),
   // cardinals round to +-1 logical px (+-2 px at 4K) while all four diagonals round to 0 (collapsing behind the glyph and leaving 2x2 square
   // notches at every 90-degree outer corner). For thicker outlines (w*scale = 2.0), cardinals round to 2 while diagonals round to 1 (indented corners).
   // Fix: keep the exact vanilla integer cardinal radius per axis, and only push diagonal passes OUTWARD when vanilla's integer rounding falls short
   // of the Euclidean radius |c|/sqrt(2). Never shrink diagonals inward below vanilla's |van_d| (e.g. w*scale = 1.2 where vanilla already uses +-1,
   // because shrinking semi-transparent white outlines below 1.0 exposes the dark drop shadow drawn at +1 px underneath button-prompt text).
   inline void OnCalcOutlineOffset(float* out_x, float* out_y, int32_t dir_idx, const uint8_t* style)
   {
      const uintptr_t return_address = reinterpret_cast<uintptr_t>(_ReturnAddress());
      const ActiveCallGuard guard;
      const auto& s = Get();
      outline_calls_count.fetch_add(1, std::memory_order_relaxed);
      if (!outline_active.load(std::memory_order_relaxed) || !out_x || !out_y || !style || dir_idx < 0 || dir_idx >= 8)
      {
         s.outline_original(out_x, out_y, dir_idx, style);
         return;
      }

      static constexpr float kDir[8][2] = {
         { -1.f,  0.f }, {  1.f,  0.f }, {  0.f,  1.f }, {  0.f, -1.f },
         { -1.f,  1.f }, { -1.f, -1.f }, {  1.f,  1.f }, {  1.f, -1.f },
      };
      constexpr float kInvSqrt2 = 0.7071067811865475f;
      constexpr float kVanillaDiagScale = 0.7171000242233276f;

      const float outline_width = Read<float>(reinterpret_cast<uintptr_t>(style) + 0x58u);
      const float scale_x = Read<float>(reinterpret_cast<uintptr_t>(style) + 0x18u);
      const float scale_y = Read<float>(reinterpret_cast<uintptr_t>(style) + 0x1Cu);
      const float raw_x = outline_width * scale_x;
      const float raw_y = outline_width * scale_y;
      if (!std::isfinite(raw_x) || !std::isfinite(raw_y) || std::fabs(raw_x) > 1024.f || std::fabs(raw_y) > 1024.f)
      {
         s.outline_original(out_x, out_y, dir_idx, style);
         return;
      }

      const auto round_half_away = [](float v) -> float {
         return float(int32_t(v + (v < 0.f ? -0.5f : 0.5f)));
      };

      const float cx = round_half_away(raw_x);
      const float cy = round_half_away(raw_y);

      if (dir_idx < 4)
      {
         *out_x = cx * kDir[dir_idx][0];
         *out_y = cy * kDir[dir_idx][1];
         if (dir_idx == 0)
         {
            last_outline_width.store(outline_width, std::memory_order_relaxed);
            last_outline_scale_x.store(scale_x, std::memory_order_relaxed);
            last_outline_scale_y.store(scale_y, std::memory_order_relaxed);
         }
         return;
      }

      const float van_dx = round_half_away(kVanillaDiagScale * raw_x * kDir[dir_idx][0]);
      const float van_dy = round_half_away(kVanillaDiagScale * raw_y * kDir[dir_idx][1]);
      const float mag_x = (std::max)(std::fabs(van_dx), kInvSqrt2 * std::fabs(cx));
      const float mag_y = (std::max)(std::fabs(van_dy), kInvSqrt2 * std::fabs(cy));
      const float float_dx = (cx < 0.f ? -mag_x : mag_x) * kDir[dir_idx][0];
      const float float_dy = (cy < 0.f ? -mag_y : mag_y) * kDir[dir_idx][1];
      const bool float_caller = (return_address - s.base == kOutlineFloatReturnRva);
      const float fx = float_caller ? float_dx : round_half_away(float_dx);
      const float fy = float_caller ? float_dy : round_half_away(float_dy);
      *out_x = fx;
      *out_y = fy;

      if (fx != van_dx || fy != van_dy) outline_corner_fixes_count.fetch_add(1, std::memory_order_relaxed);
      if ((cx != 0.f || cy != 0.f) && van_dx == 0.f && van_dy == 0.f)
         outline_zero_diag_fixes_count.fetch_add(1, std::memory_order_relaxed);
   }

   // 0x00DA6030: uint8_t IsWordChar(uint16_t ch) — treats ASCII ' (0x0027) and typographic ’ (0x2019) as word chars so
   // contractions/possessives (don't, Hinako's, don't., 90's) stay glued as one word instead of splitting across a line break.
   inline uint8_t OnIsWordChar(uint16_t ch)
   {
      const ActiveCallGuard guard;
      if (apostrophe_wrap_active.load(std::memory_order_relaxed) && (ch == 0x0027u || ch == 0x2019u))
      {
         apostrophe_word_hits.fetch_add(1, std::memory_order_relaxed);
         return 1u;
      }
      return Get().is_word_char_original(ch);
   }

   // 0x00D9D0A0: uint8_t CheckKinsokuHead(void* self, uint16_t ch) — prevents leading apostrophes ('em, 'cause, 'round)
   // after whitespace/punctuation (word_state [self+0x1968] == 0) from triggering head-kinsoku and dragging the preceding space onto line 2.
   // Mid-word apostrophes (word_state == 2) are already handled before this by CheckWordBreak (0x00D9D1C0), and 90's has word_state == 1.
   inline uint8_t OnCheckKinsokuHead(void* self, uint16_t ch)
   {
      const ActiveCallGuard guard;
      if (apostrophe_wrap_active.load(std::memory_order_relaxed) && (ch == 0x0027u || ch == 0x2019u) && self)
      {
         const int32_t word_state = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(self) + 0x1968u);
         if (word_state == 0)
         {
            apostrophe_kinsoku_skips.fetch_add(1, std::memory_order_relaxed);
            return 0u;
         }
      }
      return Get().check_kinsoku_head_original(self, ch);
   }

   // --- Installation ---

   struct Signature
   {
      uint32_t rva;
      uint32_t patch; // Bytes that SafetyHook replaces with a near jump (whole instructions). Nothing jumps between them. 0 if it isn't hooked
      uint32_t size;
      uint8_t bytes[32];
   };

   // 0x00A22B70, 0x00DB34B0, 0x00A18AF0
   constexpr Signature kInlineSites[3] = {
      { 0x00A22B70u, 11, 29, { 0x48, 0x83, 0xEC, 0x58, 0x8B, 0x84, 0x24, 0x90, 0x00, 0x00, 0x00, 0xC6, 0x44, 0x24, 0x48, 0x00, 0xC7, 0x44, 0x24, 0x40, 0x00, 0x00, 0x00, 0x00, 0xC6, 0x44, 0x24, 0x38, 0x00 } },
      { 0x00DB34B0u, 5, 24, { 0x40, 0x53, 0x56, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x38, 0x48, 0x83, 0xB9, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x4D, 0x8B, 0xF9, 0x49, 0x8B } },
      { 0x00A18AF0u, 7, 19, { 0x48, 0x8B, 0xC4, 0x48, 0x83, 0xEC, 0x58, 0x66, 0x0F, 0x6E, 0x02, 0x66, 0x0F, 0x6E, 0x4A, 0x04, 0x0F, 0x5B, 0xC0 } },
   };
   // In the order of "MidSite"
   constexpr Signature kMidSites[MidSiteCount] = {
      { 0x00A3FB40u, 5, 32, { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x56, 0x57, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB7, 0x69, 0x46, 0x48, 0x8D, 0x05, 0xF3, 0x60, 0x9B, 0x00, 0x45, 0x33, 0xFF } },
      { 0x00D7C7FAu, 11, 15, { 0x0F, 0xB7, 0x48, 0x40, 0x0F, 0xBF, 0x86, 0xD8, 0x00, 0x00, 0x00, 0x3B, 0xC1, 0x75, 0x1F } },
      { 0x00D7C81Cu, 6, 12, { 0x0F, 0xB7, 0x40, 0x42, 0x3B, 0xC8, 0x0F, 0x84, 0xC9, 0x01, 0x00, 0x00 } },
      { 0x00DB9190u, 5, 21, { 0x41, 0x0F, 0xB7, 0x40, 0x40, 0x89, 0x44, 0x24, 0x30, 0x41, 0x0F, 0xB7, 0x40, 0x42, 0x4C, 0x8B, 0x07, 0x89, 0x44, 0x24, 0x34 } },
      { 0x00DB35E7u, 5, 20, { 0x41, 0x0F, 0xB7, 0x4F, 0x42, 0x41, 0x0F, 0xB7, 0x47, 0x40, 0x89, 0x4B, 0x64, 0x89, 0x43, 0x60, 0x4C, 0x89, 0x63, 0x58 } },
      { 0x00CD10BBu, 9, 30, { 0x0F, 0x57, 0xC0, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x20, 0x44, 0x8B, 0x08, 0x4C, 0x8D, 0x44, 0x24, 0x50, 0x48, 0x8D, 0x54, 0x24, 0x60, 0x48, 0x8B, 0x8C, 0x24, 0x80, 0x00, 0x00, 0x00 } },
      { 0x00DC9191u, 6, 30, { 0xF3, 0x0F, 0x10, 0x44, 0x33, 0x18, 0x4C, 0x8D, 0x4C, 0x24, 0x48, 0x4C, 0x8D, 0x44, 0x24, 0x78, 0x48, 0x8D, 0x54, 0x24, 0x58, 0x49, 0x8B, 0xCD, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x20 } },
      { 0x00DC8C48u, 6, 27, { 0xF3, 0x0F, 0x10, 0x44, 0x33, 0x18, 0x4C, 0x8D, 0x4D, 0xD7, 0x4C, 0x8D, 0x45, 0x07, 0x48, 0x8D, 0x55, 0xE7, 0x49, 0x8B, 0xCF, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x20 } },
   };
   constexpr safetyhook::MidHookFn kMidFunctions[MidSiteCount] = { OnDestroyTexture, OnResizeWidth, OnResizeHeight, OnJobSize, OnClipSize, OnInlineIcon, OnGlyphTransformed, OnGlyphPlain };

   // 0x00D76F40: CalcOutlineOffset(float* out_x, float* out_y, int dir_idx, const Style* style). First instruction is 8 bytes (RIP-relative movss).
   constexpr Signature kOutlineSite = {
      0x00D76F40u, 8, 31, { 0xF3, 0x0F, 0x10, 0x15, 0x08, 0x9D, 0x3A, 0x00, 0x49, 0x63, 0xC0, 0x4C, 0x8D, 0x05, 0xAE, 0x90, 0x28, 0xFF, 0x0F, 0x57, 0xE4, 0xF3, 0x41, 0x0F, 0x10, 0x84, 0x80, 0x10, 0x1B, 0x43, 0x01 }
   };
   constexpr Signature kOutlineCallCheck = {
      kOutlineFloatReturnRva - 5u, 0, 5, { 0xE8, 0x90, 0xAF, 0xFE, 0xFF }
   };
   // 0x00DA6030: IsWordChar(uint16_t ch), 0x00D9D0A0: CheckKinsokuHead(void* self, uint16_t ch), and word_state offset +0x1968 in 0x00DA60B0.
   constexpr Signature kIsWordCharSite = {
      0x00DA6030u, 7, 16, { 0x8D, 0x41, 0xBF, 0x66, 0x83, 0xF8, 0x39, 0x77, 0x13, 0x0F, 0xB7, 0xC0, 0x48, 0xBA, 0xFF, 0xFF }
   };
   constexpr Signature kCheckKinsokuHeadSite = {
      0x00D9D0A0u, 5, 16, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48 }
   };
   constexpr Signature kWordStateCheck = {
      0x00DA60BAu, 0, 6, { 0x8B, 0x81, 0x68, 0x19, 0x00, 0x00 }
   };
   // Not hooked, but relied on
   constexpr uint32_t kEmitFloatRva = 0x00A18660u;
   constexpr Signature kPhase1Checks[] = {
      { kEmitFloatRva, 0, 32, { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x81, 0xF8, 0x2A, 0x00, 0x00, 0x48, 0x8B, 0xD9, 0x4D, 0x8B, 0xD9, 0xC7, 0x00, 0x4B, 0x00, 0x00, 0x00, 0x4C, 0x8B, 0x91, 0xF8, 0x2A, 0x00, 0x00 } },
      // The end of 0x00A18AF0 with its call of 0x00A18660. Two other functions start with the same 129 bytes
      { 0x00A18B5Du, 0, 29, { 0xF3, 0x0F, 0x10, 0x84, 0x24, 0x80, 0x00, 0x00, 0x00, 0xF3, 0x0F, 0x11, 0x48, 0xF4, 0xF3, 0x0F, 0x11, 0x40, 0xC8, 0xE8, 0xEB, 0xFA, 0xFF, 0xFF, 0x48, 0x83, 0xC4, 0x58, 0xC3 } },
   };
   // How a glyph is placed (0x00DCA680: scale, bearing, pen), and where its cache is when it is drawn (0x00DC9280 moves it from +0x88 to +0x80, 0x00DC8CF0 reads it)
   constexpr Signature kPhase2Checks[] = {
      { 0x00DCA6BDu, 0, 32, { 0x41, 0x0F, 0xBE, 0x40, 0x02, 0x66, 0x0F, 0x6E, 0xC0, 0x0F, 0x5B, 0xC0, 0xF3, 0x0F, 0x59, 0xC1, 0xF3, 0x0F, 0x2C, 0xD0, 0x03, 0x51, 0x48, 0x03, 0x91, 0x90, 0x00, 0x00, 0x00, 0x41, 0x89, 0x12 } },
      { 0x00DC92BAu, 0, 25, { 0x48, 0x8B, 0x83, 0x88, 0x00, 0x00, 0x00, 0x48, 0xC7, 0x83, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0x83, 0x80, 0x00, 0x00, 0x00 } },
      { 0x00DC8D4Bu, 0, 20, { 0x4C, 0x8B, 0x89, 0x80, 0x00, 0x00, 0x00, 0x4D, 0x89, 0x7B, 0xC8, 0x41, 0x8B, 0xF0, 0x4C, 0x8B, 0xEA, 0x48, 0x8B, 0xF9 } },
   };

   inline bool Matches(const uint8_t* address, const uint8_t* expected, size_t size)
   {
      MEMORY_BASIC_INFORMATION mbi = {};
      if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
      if (size > uintptr_t(mbi.BaseAddress) + mbi.RegionSize - uintptr_t(address)) return false;
      return std::memcmp(address, expected, size) == 0;
   }
   inline bool Matches(const uint8_t* base, const Signature& site) { return Matches(base + site.rva, site.bytes, site.size); }

   inline bool Phase1Matches(const uint8_t* base)
   {
      for (const auto& site : kPhase1Checks) if (!Matches(base, site)) return false;
      for (const auto& site : kInlineSites) if (!Matches(base, site)) return false;
      for (uint32_t i = 0; i < kPhase1MidSites; i++) if (!Matches(base, kMidSites[i])) return false;
      for (const uint32_t return_rva : kTextCreateReturns) // call 0x00A22B70
      {
         const int32_t offset = int32_t(kInlineSites[0].rva - return_rva);
         uint8_t call[5] = { 0xE8 };
         std::memcpy(call + 1, &offset, sizeof(offset));
         if (!Matches(base + return_rva - 5u, call, sizeof(call))) return false;
      }
      return true;
   }

   inline bool Phase2Matches(const uint8_t* base)
   {
      for (const auto& site : kPhase2Checks) if (!Matches(base, site)) return false;
      for (uint32_t i = kPhase1MidSites; i < MidSiteCount; i++) if (!Matches(base, kMidSites[i])) return false;
      return true;
   }

   // Without memory in reach of a near jump SafetyHook replaces 14 bytes, and other code jumps into those
   template <typename T>
   inline bool IsNear(const T& hook, const Signature& site) { return hook.original_bytes().size() == site.patch; }

   inline bool PrepareInline(safetyhook::InlineHook& hook, uint8_t* base, const Signature& site, void* function)
   {
      auto result = safetyhook::InlineHook::create(base + site.rva, function, safetyhook::InlineHook::StartDisabled);
      if (!result || !IsNear(*result, site)) return false;
      hook = std::move(*result);
      return true;
   }

   inline bool PrepareMid(uint8_t* base, uint32_t index)
   {
      auto result = safetyhook::MidHook::create(base + kMidSites[index].rva, kMidFunctions[index], safetyhook::MidHook::StartDisabled);
      if (!result || !IsNear(*result, kMidSites[index])) return false;
      Get().mid_hooks[index] = std::move(*result);
      return true;
   }

   inline void RemoveMidHooks(uint32_t first, uint32_t end)
   {
      auto& s = Get();
      for (uint32_t i = first; i < end; i++) if (s.mid_hooks[i]) (void)s.mid_hooks[i].disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline) Sleep(0);
      for (uint32_t i = first; i < end; i++) s.mid_hooks[i] = {};
   }

   inline void RemoveHooks()
   {
      auto& s = Get();
      if (s.create_hook) (void)s.create_hook.disable(); // First, so that no more scaled textures are made
      if (s.pass_hook) (void)s.pass_hook.disable();
      if (s.emit_hook) (void)s.emit_hook.disable();
      if (s.outline_hook) (void)s.outline_hook.disable();
      if (s.is_word_char_hook) (void)s.is_word_char_hook.disable();
      if (s.check_kinsoku_head_hook) (void)s.check_kinsoku_head_hook.disable();
      RemoveMidHooks(0, MidSiteCount); // Waits for all of them
      s.create_hook = {};
      s.pass_hook = {};
      s.emit_hook = {};
      s.outline_hook = {};
      s.is_word_char_hook = {};
      s.check_kinsoku_head_hook = {};
   }

   // All or nothing. The code that creates scaled textures comes last: until then the others don't change anything
   inline bool InstallPhase1(uint8_t* base)
   {
      auto& s = Get();
      s.base = reinterpret_cast<uintptr_t>(base);
      s.emit_float = reinterpret_cast<EmitQuadFloatFn>(base + kEmitFloatRva);
      bool ok = PrepareInline(s.create_hook, base, kInlineSites[0], reinterpret_cast<void*>(&OnCreateTexture))
         && PrepareInline(s.pass_hook, base, kInlineSites[1], reinterpret_cast<void*>(&OnTextPass))
         && PrepareInline(s.emit_hook, base, kInlineSites[2], reinterpret_cast<void*>(&OnEmitQuad));
      for (uint32_t i = 0; ok && i < kPhase1MidSites; i++) ok = PrepareMid(base, i);
      if (ok)
      {
         s.create_original = s.create_hook.original<CreateTextureFn>();
         s.pass_original = s.pass_hook.original<TextPassFn>();
         s.emit_original = s.emit_hook.original<EmitQuadIntFn>();
         for (uint32_t i = 0; ok && i < kPhase1MidSites; i++) ok = bool(s.mid_hooks[i].enable());
         ok = ok && s.emit_hook.enable() && s.pass_hook.enable() && s.create_hook.enable();
      }
      if (!ok) RemoveHooks();
      return ok;
   }

   inline bool InstallPhase2(uint8_t* base)
   {
      auto& s = Get();
      bool ok = Phase2Matches(base);
      for (uint32_t i = kPhase1MidSites; ok && i < MidSiteCount; i++) ok = PrepareMid(base, i);
      for (uint32_t i = kPhase1MidSites; ok && i < MidSiteCount; i++) ok = bool(s.mid_hooks[i].enable());
      if (!ok) RemoveMidHooks(kPhase1MidSites, MidSiteCount);
      return ok;
   }

   inline bool InstallOutlineFix(uint8_t* base)
   {
      auto& s = Get();
      if (!Matches(base, kOutlineSite) || !Matches(base, kOutlineCallCheck)) return false;
      if (!PrepareInline(s.outline_hook, base, kOutlineSite, reinterpret_cast<void*>(&OnCalcOutlineOffset))) return false;
      s.outline_original = s.outline_hook.original<CalcOutlineOffsetFn>();
      if (!s.outline_hook.enable())
      {
         s.outline_hook = {};
         return false;
      }
      return true;
   }

   inline bool InstallApostropheWrapFix(uint8_t* base)
   {
      auto& s = Get();
      if (!Matches(base, kIsWordCharSite) || !Matches(base, kCheckKinsokuHeadSite) || !Matches(base, kWordStateCheck)) return false;
      if (!PrepareInline(s.is_word_char_hook, base, kIsWordCharSite, reinterpret_cast<void*>(&OnIsWordChar))
         || !PrepareInline(s.check_kinsoku_head_hook, base, kCheckKinsokuHeadSite, reinterpret_cast<void*>(&OnCheckKinsokuHead)))
      {
         s.is_word_char_hook = {};
         s.check_kinsoku_head_hook = {};
         return false;
      }
      s.is_word_char_original = s.is_word_char_hook.original<IsWordCharFn>();
      s.check_kinsoku_head_original = s.check_kinsoku_head_hook.original<CheckKinsokuHeadFn>();
      if (!s.is_word_char_hook.enable() || !s.check_kinsoku_head_hook.enable())
      {
         if (s.is_word_char_hook) (void)s.is_word_char_hook.disable();
         if (s.check_kinsoku_head_hook) (void)s.check_kinsoku_head_hook.disable();
         s.is_word_char_hook = {};
         s.check_kinsoku_head_hook = {};
         return false;
      }
      return true;
   }

   // False if the code isn't the one we know, or isn't unpacked yet
   inline bool InstallAt(uint8_t* base)
   {
      if (!Phase1Matches(base)) return false;
      phase1_ok.store(InstallPhase1(base), std::memory_order_release);
      phase2_ok.store(phase1_ok && InstallPhase2(base), std::memory_order_release);
      outline_fix_ok.store(InstallOutlineFix(base), std::memory_order_release);
      apostrophe_wrap_fix_ok.store(InstallApostropheWrapFix(base), std::memory_order_release);
      Get().status = phase1_ok ? phase2_ok ? "Active" : "Active (without exact glyphs)" : "Hook failed (disabled safely)";
      return true;
   }

   // The size of the swapchain. Call whenever it may have changed, best before "OnPresent()"
   inline void SetOutputSize(uint32_t width, uint32_t height)
   {
      if (width == 0 || height == 0) return; // Minimized
      output_scale.store(ScaleForOutput(height), std::memory_order_relaxed);
   }

   // Call on every Present. The hooks go in on the first one that finds the code unpacked by SteamStub, which is before any text box is loaded
   inline void OnPresent()
   {
      scale_active.store(text_resolution_enabled, std::memory_order_relaxed);
      exact_active.store(exact_glyphs_enabled, std::memory_order_relaxed);
      outline_active.store(outline_fix_enabled, std::memory_order_relaxed);
      apostrophe_wrap_active.store(apostrophe_wrap_fix_enabled, std::memory_order_relaxed);
      auto& s = Get();
      if (s.install_done) return;
      auto* const exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!exe) s.status = "Inactive (non-game host)";
      else if (!InstallAt(exe))
      {
         if (++s.tries < kMaxInstallTries) return;
         s.status = "Signature mismatch (disabled safely)";
      }
      s.install_done = true;
      if (exe) reshade::log::message(reshade::log::level::info, std::format("Blue Reflection VectorFonts: {}, scale {:.3f}, outline_fix={}, apostrophe_wrap_fix={}", s.status, output_scale.load(), outline_fix_ok.load() ? "ok" : "off", apostrophe_wrap_fix_ok.load() ? "ok" : "off").c_str());
   }

   // If the game goes on without us, boxes with scaled textures find that they have the wrong size and create new ones before they draw their text again
   inline void Shutdown(bool process_terminating = false)
   {
      scale_active.store(false, std::memory_order_release);
      exact_active.store(false, std::memory_order_release);
      outline_active.store(false, std::memory_order_release);
      apostrophe_wrap_active.store(false, std::memory_order_release);
      phase1_ok.store(false, std::memory_order_release);
      phase2_ok.store(false, std::memory_order_release);
      outline_fix_ok.store(false, std::memory_order_release);
      apostrophe_wrap_fix_ok.store(false, std::memory_order_release);
      if (process_terminating) return; // The other threads are gone, and maybe were stopped in the middle of something
      auto& s = Get();
      s.install_done = true;
      RemoveHooks();
      const std::unique_lock lock(s.mutex);
      s.textures.clear();
      tracked_textures.store(0, std::memory_order_release);
      tracked_bytes.store(0, std::memory_order_relaxed);
      s.status = "Off";
   }

   // --- Settings ---

   inline void LoadConfigs(reshade::api::effect_runtime* runtime)
   {
      reshade::get_config_value(runtime, NAME, "TextResolution", text_resolution_enabled);
      reshade::get_config_value(runtime, NAME, "ExactGlyphs", exact_glyphs_enabled);
   }

   inline void DrawImGuiSettings(reshade::api::effect_runtime* runtime)
   {
      if (ImGui::Checkbox("Sharp Native Text", &text_resolution_enabled)) reshade::set_config_value(runtime, NAME, "TextResolution", text_resolution_enabled);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Renders dialogue and UI text at native display resolution instead of upscaling from 1080p.");
#if DEVELOPMENT
      if (text_resolution_enabled)
      {
         ImGui::Indent();
         if (ImGui::Checkbox("Exact Letter Shapes", &exact_glyphs_enabled)) reshade::set_config_value(runtime, NAME, "ExactGlyphs", exact_glyphs_enabled);
         if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Preserves sub-pixel glyph sizing and baseline alignment above 1080p.");
         ImGui::Unindent();
      }
#endif
   }

   // For the interface and the dev tools, like "squashed 3, small 12"
   inline std::string ExactRejects()
   {
      std::string text;
      for (uint32_t i = 0; i < ExactRejectCount; i++)
         if (const uint64_t n = exact_rejects[i].load(std::memory_order_relaxed)) text += std::format("{}{} {}", text.empty() ? "" : ", ", kExactRejectNames[i], n);
      return text.empty() ? "none" : text;
   }

   inline void DrawImGuiStatus()
   {
      ImGui::Text("Text: %s | scale %.2fx, %u textures (%.0f MB, %u kept small) | %llu passes, %llu exact glyphs (others: %s), %llu icons | outline fix: %s (%llu corner fixes)", Get().status.c_str(), output_scale.load(), tracked_textures.load(), TotalVramMB(),
         native_fallbacks.load(), static_cast<unsigned long long>(scaled_passes_count.load()), static_cast<unsigned long long>(exact_glyphs_count.load()), ExactRejects().c_str(), static_cast<unsigned long long>(scaled_icons_count.load()),
         outline_fix_ok.load() ? "ok" : "off", static_cast<unsigned long long>(outline_corner_fixes_count.load()));
   }
}
