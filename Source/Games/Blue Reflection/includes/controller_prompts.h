#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include <smmintrin.h>

// Button prompts of the controller that is in use (Xbox, PlayStation, Switch), switchable at any time.
// The game's 12 button icons are recognised by their pixels when it loads "x0_cmn_btn.kslt" (the original one, or any of our packs), and are replaced when they are drawn.
//
// The layout engine (ktgl::scl::CKSLTFileReader, RVA 0xBBBCE0) never creates these textures with initial data. For each one it creates a staging texture,
// "Map(WRITE)", copies the rows of the file, "Unmap", and "CopySubresourceRegion" into the texture that is drawn. So the icon is recognised at "Unmap", while the memory is still mapped,
// noted on the staging texture, and passed on by the copy. The note is private data of the D3D11 resource: no maps, no locks, and it goes away with the resource.
namespace ControllerPrompts
{
   enum class LayoutMode : int { Auto = 0, Xbox = 1, PlayStation = 2, Switch = 3 };

   inline LayoutMode mode = LayoutMode::Auto;
   inline std::atomic<int> detected_family = 1; // 1 = Xbox, 2 = PlayStation, 3 = Switch
   inline std::atomic<uint32_t> matched_textures = 0; // Textures of the game that hold one of the icons, since the start
   inline std::atomic<uint32_t> matched_icons = 0; // One bit per icon that was seen
   inline std::atomic<uint32_t> swapped_draws = 0;

   constexpr size_t family_count = 3;
   constexpr size_t icon_count = 12;
   constexpr size_t polish_blue_ribbon = icon_count; // 12: svl_cursor / cmn_cursor (antialiased diagonal)
   constexpr size_t polish_count = 1;
   constexpr size_t total_slots = icon_count + polish_count; // 13
   constexpr uint32_t original_size = 40;
   constexpr uint32_t pack_size = 160;
   constexpr UINT pack_mips = std::bit_width(pack_size);

   inline std::atomic<uint32_t> tracked_staging = 0;
   inline std::atomic<uint32_t> polished_draws = 0;

   inline constexpr std::array<const char*, family_count> family_names = { "Xbox", "PlayStation", "Switch" };
   inline constexpr std::array<const char*, family_count> family_folders = { "xbox", "playstation", "switch" };
   // The other 17 icons of the file (directions and sticks) look the same on all controllers
   inline constexpr std::array<std::string_view, icon_count> icon_names = {
      "pad_cross", "pad_circle", "pad_square", "pad_triangle", "pad_l1", "pad_l2", "pad_l3", "pad_r1", "pad_r2", "pad_r3", "pad_select", "pad_start"
   };
   // FNV-1a of the 40x40 pixels in the game's own file, in the order of "icon_names". The English, Chinese and Japanese files are identical
   inline constexpr std::array<uint64_t, icon_count> original_hashes = {
      0x3DDFEC447881032Bull, 0x8505D46E1962B317ull, 0xD56F7B722E475B0Aull, 0x1858D2BA1498D348ull, 0x9E96AFE9F12B3CAAull, 0x5B9678D5DF589392ull,
      0x11399F12A5426AF9ull, 0x219D6D460EDC80FBull, 0xF4EA3E7DA02366C6ull, 0xA21EB62C0FEACC9Dull, 0xBCBACD8E047DDF2Aull, 0x89F1BB40F8F02E1Eull
   };

   struct Icon
   {
      uint64_t hash = 0; // Of the largest mip
      std::vector<uint8_t> pixels; // BGRA8, all mips after each other. Empty if the pack doesn't have it
   };
   using Pack = std::array<Icon, icon_count>;
   using Packs = std::array<Pack, family_count>;

   struct PolishAsset
   {
      uint32_t width = 0, height = 0, mip_count = 0;
      std::vector<uint8_t> pixels; // BGRA8, all mips concatenated
   };

   inline std::filesystem::path& folder = *new std::filesystem::path;
   inline std::once_flag load_once;
   inline std::atomic<const Packs*> packs = nullptr; // Never freed: read by the game's threads until the end
   inline std::mutex polish_mutex;
   inline std::array<PolishAsset, polish_count> polish_assets;
   inline ID3D11Device* aniso_sampler_device = nullptr;
   inline com_ptr<ID3D11SamplerState> aniso_sampler;

   // {7C2E51B4-93D6-4A0E-8F27-5B1D6E0C4A01}: which icon or polished UI texture this holds, one byte
   inline constexpr GUID slot_guid = { 0x7c2e51b4, 0x93d6, 0x4a0e, { 0x8f, 0x27, 0x5b, 0x1d, 0x6e, 0x0c, 0x4a, 0x01 } };
   // {7C2E51B4-93D6-4A0E-8F27-5B1D6E0C4A02}: "Mapping", while a texture is mapped
   inline constexpr GUID mapping_guid = { 0x7c2e51b4, 0x93d6, 0x4a0e, { 0x8f, 0x27, 0x5b, 0x1d, 0x6e, 0x0c, 0x4a, 0x02 } };
   // {7C2E51B4-93D6-4A0E-xxxx-5B1D6E0C4A03}: the replacements, attached to the game's texture so they are released together with it
   constexpr GUID GetReplacementGuid(size_t family, size_t slot, bool srgb)
   {
      return { 0x7c2e51b4, 0x93d6, 0x4a0e, { uint8_t(0x80 | (family << 1) | size_t(srgb)), uint8_t(slot), 0x5b, 0x1d, 0x6e, 0x0c, 0x4a, 0x03 } };
   }
   constexpr GUID GetPolishGuid(size_t slot, bool srgb)
   {
      return { 0x7c2e51b4, 0x93d6, 0x4a0e, { uint8_t(0xC0 | size_t(srgb)), uint8_t(slot), 0x5b, 0x1d, 0x6e, 0x0c, 0x4a, 0x03 } };
   }

   struct Mapping
   {
      const uint8_t* data;
      uint32_t row_pitch;
   };

   inline uint64_t Hash(const uint8_t* data, size_t size)
   {
      uint64_t hash = 0xCBF29CE484222325ull;
      for (size_t i = 0; i < size; i++) hash = (hash ^ data[i]) * 0x100000001B3ull;
      return hash;
   }

   // Half the size for arbitrary (including non-power-of-two) textures. Alpha-weighted RGB prevents dark halos
   inline void AppendMipRect(std::vector<uint8_t>& pixels, size_t source_offset, uint32_t src_w, uint32_t src_h)
   {
      const uint32_t dst_w = (std::max)(src_w / 2u, 1u);
      const uint32_t dst_h = (std::max)(src_h / 2u, 1u);
      const size_t offset = pixels.size();
      pixels.resize(offset + size_t(dst_w) * dst_h * 4u);
      const uint8_t* const source = pixels.data() + source_offset;
      uint8_t* out = pixels.data() + offset;
      for (uint32_t y = 0; y < dst_h; y++)
      {
         const uint32_t sy0 = y * 2u;
         const uint32_t sy1 = (y + 1u == dst_h) ? src_h : (sy0 + 2u);
         for (uint32_t x = 0; x < dst_w; x++, out += 4)
         {
            const uint32_t sx0 = x * 2u;
            const uint32_t sx1 = (x + 1u == dst_w) ? src_w : (sx0 + 2u);
            uint32_t color[3] = {}, plain[3] = {}, alpha = 0, count = 0;
            for (uint32_t sy = sy0; sy < sy1; sy++)
            {
               for (uint32_t sx = sx0; sx < sx1; sx++)
               {
                  const uint8_t* const texel = source + (size_t(sy) * src_w + sx) * 4u;
                  for (uint32_t c = 0; c < 3; c++) color[c] += texel[c] * texel[3], plain[c] += texel[c];
                  alpha += texel[3];
                  count++;
               }
            }
            for (uint32_t c = 0; c < 3; c++) out[c] = uint8_t(alpha ? (color[c] + alpha / 2u) / alpha : (plain[c] + count / 2u) / count);
            out[3] = uint8_t((alpha + count / 2u) / count);
         }
      }
   }

   inline void BuildFullMips(PolishAsset& asset, uint32_t width, uint32_t height, std::vector<uint8_t>&& base_bgra)
   {
      asset.width = width;
      asset.height = height;
      asset.mip_count = (std::max)(std::bit_width(width), std::bit_width(height));
      asset.pixels = std::move(base_bgra);
      asset.pixels.reserve(asset.pixels.size() * 4u / 3u + 64u);
      size_t offset = 0;
      uint32_t w = width, h = height;
      for (uint32_t m = 1; m < asset.mip_count; m++)
      {
         const size_t next = asset.pixels.size();
         AppendMipRect(asset.pixels, offset, w, h);
         offset = next;
         w = (std::max)(w / 2u, 1u);
         h = (std::max)(h / 2u, 1u);
      }
   }

   // Decodes BC3 (DXT5) blocks to BGRA8 so vanilla 52x52 loading diamonds also get full mipmaps + 16x anisotropic filtering
   inline std::vector<uint8_t> DecodeBC3ToBGRA(const uint8_t* blocks, uint32_t width, uint32_t height)
   {
      std::vector<uint8_t> out(size_t(width) * height * 4u, 0);
      const uint32_t bx_count = (width + 3u) / 4u, by_count = (height + 3u) / 4u;
      for (uint32_t by = 0; by < by_count; by++)
      {
         for (uint32_t bx = 0; bx < bx_count; bx++)
         {
            const uint8_t* const blk = blocks + (size_t(by) * bx_count + bx) * 16u;
            uint8_t a_lut[8] = { blk[0], blk[1] };
            if (a_lut[0] > a_lut[1])
            {
               for (int i = 1; i <= 6; i++) a_lut[i + 1] = uint8_t(((7 - i) * a_lut[0] + i * a_lut[1] + 3) / 7);
            }
            else
            {
               for (int i = 1; i <= 4; i++) a_lut[i + 1] = uint8_t(((5 - i) * a_lut[0] + i * a_lut[1] + 2) / 5);
               a_lut[6] = 0;
               a_lut[7] = 255;
            }
            uint64_t a_bits = 0;
            for (int i = 0; i < 6; i++) a_bits |= uint64_t(blk[2 + i]) << (i * 8);

            const uint16_t c0 = uint16_t(blk[8]) | (uint16_t(blk[9]) << 8);
            const uint16_t c1 = uint16_t(blk[10]) | (uint16_t(blk[11]) << 8);
            uint8_t rgb[4][3] = {};
            const auto unpack565 = [](uint16_t c, uint8_t dst[3])
            {
               const uint8_t r = uint8_t((c >> 11) & 31u), g = uint8_t((c >> 5) & 63u), b = uint8_t(c & 31u);
               dst[0] = uint8_t((b << 3) | (b >> 2));
               dst[1] = uint8_t((g << 2) | (g >> 4));
               dst[2] = uint8_t((r << 3) | (r >> 2));
            };
            unpack565(c0, rgb[0]);
            unpack565(c1, rgb[1]);
            for (int ch = 0; ch < 3; ch++)
            {
               rgb[2][ch] = uint8_t((2 * rgb[0][ch] + rgb[1][ch] + 1) / 3);
               rgb[3][ch] = uint8_t((rgb[0][ch] + 2 * rgb[1][ch] + 1) / 3);
            }
            const uint32_t c_bits = uint32_t(blk[12]) | (uint32_t(blk[13]) << 8) | (uint32_t(blk[14]) << 16) | (uint32_t(blk[15]) << 24);
            for (uint32_t py = 0; py < 4u; py++)
            {
               const uint32_t y = by * 4u + py;
               if (y >= height) continue;
               for (uint32_t px = 0; px < 4u; px++)
               {
                  const uint32_t x = bx * 4u + px;
                  if (x >= width) continue;
                  const uint32_t idx = py * 4u + px;
                  const uint32_t ci = (c_bits >> (idx * 2u)) & 3u;
                  const uint32_t ai = uint32_t((a_bits >> (idx * 3u)) & 7u);
                  uint8_t* const dst = out.data() + (size_t(y) * width + x) * 4u;
                  dst[0] = rgb[ci][0];
                  dst[1] = rgb[ci][1];
                  dst[2] = rgb[ci][2];
                  dst[3] = a_lut[ai];
               }
            }
         }
      }
      return out;
   }

   // Half the size. Colours are weighted by their alpha, otherwise the invisible black around the icons would darken their edges
   inline void AppendMip(std::vector<uint8_t>& pixels, size_t source_offset, uint32_t source_size)
   {
      const uint32_t size = (std::max)(source_size / 2, 1u);
      const size_t offset = pixels.size();
      pixels.resize(offset + size_t(size) * size * 4);
      const uint8_t* const source = pixels.data() + source_offset;
      uint8_t* out = pixels.data() + offset;
      for (uint32_t y = 0; y < size; y++)
      {
         for (uint32_t x = 0; x < size; x++, out += 4)
         {
            uint32_t color[3] = {}, plain[3] = {}, alpha = 0;
            for (uint32_t i = 0; i < 4; i++)
            {
               const uint8_t* const texel = source + (size_t(y * 2 + i / 2) * source_size + x * 2 + i % 2) * 4;
               for (uint32_t c = 0; c < 3; c++) color[c] += texel[c] * texel[3], plain[c] += texel[c];
               alpha += texel[3];
            }
            for (uint32_t c = 0; c < 3; c++) out[c] = uint8_t(alpha ? (color[c] + alpha / 2) / alpha : (plain[c] + 2) / 4);
            out[3] = uint8_t((alpha + 2) / 4);
         }
      }
   }

   // Reads the icons from a layout texture file ("TLSK"). Returns how many there are
   inline uint32_t Parse(const std::vector<uint8_t>& file, Pack& pack)
   {
      const auto read32 = [&](size_t offset) { uint32_t value = 0; if (offset + 4 <= file.size()) std::memcpy(&value, file.data() + offset, 4); return value; };
      if (file.size() < 0x40 || std::memcmp(file.data(), "TLSK", 4) != 0)
         return 0;
      const size_t count = read32(0x08), names_size = read32(0x14);
      const size_t offsets = 0x40 + count * 0x38;
      size_t name = offsets + count * 0x14;
      const size_t names_end = name + names_size;
      if (count > 4096 || names_end > file.size())
         return 0;

      uint32_t found = 0;
      for (size_t i = 0; i < count && name < names_end; i++)
      {
         const char* const text = reinterpret_cast<const char*>(file.data() + name);
         const std::string_view texture_name(text, strnlen(text, names_end - name));
         name += texture_name.size() + 1;
         const size_t slot = std::find(icon_names.begin(), icon_names.end(), texture_name) - icon_names.begin();
         const size_t header = read32(offsets + i * 0x14), data = header + 0x48;
         constexpr size_t bytes = size_t(pack_size) * pack_size * 4;
         // Format 0 is BGRA8
         if (slot == icon_count || data + bytes > file.size() || read32(header) != 0 || read32(header + 0x04) != (pack_size | pack_size << 16) || read32(header + 0x1C) != bytes)
            continue;
         Icon& icon = pack[slot];
         found += icon.pixels.empty();
         icon.pixels.reserve(bytes * 4 / 3 + 16);
         icon.pixels.assign(file.begin() + data, file.begin() + data + bytes);
         icon.hash = Hash(icon.pixels.data(), bytes);
         size_t offset = 0;
         for (uint32_t size = pack_size; size > 1; size /= 2)
         {
            const size_t next = icon.pixels.size();
            AppendMip(icon.pixels, offset, size);
            offset = next;
         }
      }
      return found;
   }

   // Reads the packs on first use, which is when the game loads the first texture that could be an icon. Does nothing without the files
   inline void EnsureLoaded()
   {
      std::call_once(load_once, []
         {
            auto loaded = std::make_unique<Packs>();
            uint32_t counts[family_count] = {};
            for (size_t family = 0; family < family_count; family++)
            {
               const std::filesystem::path path = folder / family_folders[family] / "x0_cmn_btn.kslt";
               std::error_code error;
               const uintmax_t size = std::filesystem::file_size(path, error);
               if (error || size > 64u << 20) continue;
               std::vector<uint8_t> file(static_cast<size_t>(size));
               if (std::ifstream(path, std::ios::binary).read(reinterpret_cast<char*>(file.data()), std::streamsize(size)))
                  counts[family] = Parse(file, (*loaded)[family]);
            }
            const bool any = counts[0] || counts[1] || counts[2];
            char message[128];
            snprintf(message, sizeof(message), "Blue Reflection: controller prompts: %u Xbox, %u PlayStation, %u Switch icons%s", counts[0], counts[1], counts[2], any ? "" : " (no packs, the game's are kept)");
            reshade::log::message(reshade::log::level::info, message);
            if (any) packs.store(loaded.release(), std::memory_order_release);
         });
   }

   // Only remembers the folder: safe to call from "DllMain()"
   inline void Init(const std::filesystem::path& addon_dir)
   {
      folder = addon_dir / "ControllerPrompts";
   }

   constexpr bool IsRGBA8Format(DXGI_FORMAT format)
   {
      return format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_TYPELESS || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
          || format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_TYPELESS || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   }

   constexpr bool IsBC3Format(DXGI_FORMAT format)
   {
      return format == DXGI_FORMAT_BC3_UNORM || format == DXGI_FORMAT_BC3_TYPELESS || format == DXGI_FORMAT_BC3_UNORM_SRGB;
   }

   // The cheap test that nearly every other texture fails
   constexpr bool CanBeIcon(uint32_t width, uint32_t height, DXGI_FORMAT format)
   {
      if (IsRGBA8Format(format))
      {
         if (width == height && (width == original_size || width == pack_size || width == 80u || width == 128u)) return true;
         if (width == 1408u && height == 152u) return true; // svl_cursor / cmn_cursor blue selection ribbon
         return false;
      }
      if (IsBC3Format(format))
         return width == 40u && height == 40u; // Vanilla 99_cmn_listchange bumpers
      return false;
   }

   // Reads memory that is mapped for writing. Drivers return uncached memory there, where ordinary reads take 0.7 ms per icon, and these 0.02 ms
   inline void CopyFromMapping(uint8_t* out, const uint8_t* data, size_t row_pitch, size_t row, uint32_t rows)
   {
      _mm_mfence(); // What was just written has to be visible to streaming loads
      for (uint32_t y = 0; y < rows; y++, out += row, data += row_pitch)
      {
         size_t x = 0;
         if (reinterpret_cast<uintptr_t>(data) % 16 == 0)
         {
            for (; x + 16 <= row; x += 16)
               _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x), _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(data + x))));
         }
         std::memcpy(out + x, data + x, row - x);
      }
   }

   inline void StoreLoadingDiamond(size_t polish_idx, uint32_t width, uint32_t height, std::vector<uint8_t>&& bgra)
   {
      const std::lock_guard lock(polish_mutex);
      PolishAsset& asset = polish_assets[polish_idx];
      if (!asset.pixels.empty() && asset.width == width && asset.height == height) return;
      BuildFullMips(asset, width, height, std::move(bgra));
   }

   inline void StoreBlueRibbon(std::vector<uint8_t>&& bgra)
   {
      constexpr uint32_t w = 1408u, h = 152u;
      // Smooth the stair-stepped right diagonal edge (x_edge(y) = 1259.165 + 0.97544 * y) with analytic sub-pixel AA,
      // preserving each row's exact reference RGB & vertical border alpha from the uniform interior (x = 500).
      for (uint32_t y = 0; y < h; y++)
      {
         const uint8_t* const ref = bgra.data() + (size_t(y) * w + 500u) * 4u;
         const float row_alpha = float(ref[3]);
         const float x_edge = 1259.165f + 0.97544f * float(y);
         for (uint32_t x = 1245u; x < w; x++)
         {
            const float cov = std::clamp((x_edge - (float(x) + 0.5f) + 0.65f) / 1.30f, 0.f, 1.f);
            uint8_t* const px = bgra.data() + (size_t(y) * w + x) * 4u;
            px[0] = ref[0];
            px[1] = ref[1];
            px[2] = ref[2];
            px[3] = uint8_t(std::clamp(std::lround(row_alpha * cov), 0l, 255l));
         }
      }
      const std::lock_guard lock(polish_mutex);
      PolishAsset& asset = polish_assets[polish_blue_ribbon - icon_count];
      if (!asset.pixels.empty()) return;
      BuildFullMips(asset, w, h, std::move(bgra));
   }

   // Which icon or polished UI texture the pixels are, or "total_slots"
   inline size_t FindIcon(const uint8_t* data, size_t row_pitch, uint32_t width, uint32_t height, DXGI_FORMAT format)
   {
      if (!data) return total_slots;
      if (IsBC3Format(format))
      {
         const uint32_t block_rows = (height + 3u) / 4u;
         const size_t row = size_t((width + 3u) / 4u) * 16u;
         if (row_pitch < row) return total_slots;
         std::vector<uint8_t> raw(row * block_rows);
         CopyFromMapping(raw.data(), data, row_pitch, row, block_rows);
         const uint64_t hash = Hash(raw.data(), raw.size());
         if (width == 40u && height == 40u)
         {
            EnsureLoaded();
            if (!packs.load(std::memory_order_acquire)) return total_slots;
            if (hash == 0x14D25369CA85A2A7ull) return 4u; // pad_l1 (vanilla 99_cmn_listchange)
            if (hash == 0xC6D1C5597F2B7A84ull) return 7u; // pad_r1 (vanilla 99_cmn_listchange)
            return total_slots;
         }
         return total_slots;
      }

      const size_t row = size_t(width) * 4u;
      if (row_pitch < row) return total_slots;
      std::vector<uint8_t> pixels(row * height);
      CopyFromMapping(pixels.data(), data, row_pitch, row, height);
      const uint64_t hash = Hash(pixels.data(), pixels.size());

      // Polished UI textures (work even without ControllerPrompts packs; loading diamonds are now handled universally by UIPolish)
      if (width == 1408u && height == 152u)
      {
         if (hash == 0x5870D15729665B75ull)
         {
            StoreBlueRibbon(std::move(pixels));
            return polish_blue_ribbon;
         }
         return total_slots;
      }

      // Controller button icons
      EnsureLoaded();
      const Packs* const loaded = packs.load(std::memory_order_acquire);
      if (!loaded) return total_slots;
      if (width == original_size && height == original_size)
      {
         const size_t found = std::find(original_hashes.begin(), original_hashes.end(), hash) - original_hashes.begin();
         return found < icon_count ? found : total_slots;
      }
      if (width == 80u && height == 80u)
      {
         // Embedded LB/RB in 99_cmn_listchange.kscl & 21_database.kscl
         if (hash == 0xCC15565FBF95DCF5ull) return 4u; // pad_l1
         if (hash == 0x6AEBCC893B7CBF9Cull) return 7u; // pad_r1
         return total_slots;
      }
      if (width == 128u && height == 128u)
      {
         // Embedded battle support face buttons in 00x_battle_support.kscl
         if (hash == 0xB8C440749D20F775ull) return 0u; // pad_cross
         if (hash == 0x2BC42D3693F219ADull) return 1u; // pad_circle
         if (hash == 0x5135361B6007B881ull) return 2u; // pad_square
         if (hash == 0x8AF304896ECA9B51ull) return 3u; // pad_triangle
         return total_slots;
      }
      if (width == pack_size && height == pack_size)
      {
         for (const Pack& pack : *loaded)
         {
            for (size_t slot = 0; slot < icon_count; slot++)
            {
               if (!pack[slot].pixels.empty() && pack[slot].hash == hash) return slot;
            }
         }
      }
      return total_slots;
   }

   inline size_t GetSlot(ID3D11Resource* resource)
   {
      uint8_t slot = 0;
      UINT size = sizeof(slot);
      return SUCCEEDED(resource->GetPrivateData(slot_guid, &size, &slot)) && size == sizeof(slot) && slot < total_slots ? slot : total_slots;
   }

   // "total_slots" removes the note
   inline void SetSlot(ID3D11Resource* resource, size_t slot)
   {
      const size_t previous = GetSlot(resource);
      if (previous == slot)
         return;
      const uint8_t value = uint8_t(slot);
      if (slot == total_slots) resource->SetPrivateData(slot_guid, 0, nullptr);
      else
      {
         resource->SetPrivateData(slot_guid, sizeof(value), &value);
         tracked_staging.fetch_add(1u, std::memory_order_release);
      }
   }

   // For textures that get drawn, not for the staging ones
   inline void SetDrawnSlot(ID3D11Resource* resource, size_t slot)
   {
      SetSlot(resource, slot);
      if (slot == total_slots) return;
      if (slot < icon_count) matched_icons.fetch_or(1u << slot, std::memory_order_relaxed);
      matched_textures.fetch_add(1u, std::memory_order_release);
   }

   inline bool GetTextureDesc(ID3D11Resource* resource, D3D11_TEXTURE2D_DESC& desc)
   {
      D3D11_RESOURCE_DIMENSION type;
      resource->GetType(&type);
      if (type != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
      static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
      return true;
   }

   // Textures that are created with their pixels. The game doesn't do that for its layouts, see above
   inline void OnInitResource(reshade::api::device* device, const reshade::api::resource_desc& desc, const reshade::api::subresource_data* initial_data, reshade::api::resource_usage, reshade::api::resource resource)
   {
      if (!initial_data || desc.type != reshade::api::resource_type::texture_2d || !CanBeIcon(desc.texture.width, desc.texture.height, DXGI_FORMAT(desc.texture.format)) || desc.texture.depth_or_layers != 1) return;
      if (device->get_api() != reshade::api::device_api::d3d11) return;
      const size_t slot = FindIcon(static_cast<const uint8_t*>(initial_data->data), initial_data->row_pitch, desc.texture.width, desc.texture.height, DXGI_FORMAT(desc.texture.format));
      if (slot != total_slots) SetDrawnSlot(reinterpret_cast<ID3D11Resource*>(resource.handle), slot);
   }

   inline void OnMapTextureRegion(reshade::api::device* device, reshade::api::resource resource, uint32_t subresource, const reshade::api::subresource_box*, reshade::api::map_access access, reshade::api::subresource_data* data)
   {
      if (access == reshade::api::map_access::read_only || subresource != 0 || !data || !data->data || device->get_api() != reshade::api::device_api::d3d11) return;
      auto* const native_resource = reinterpret_cast<ID3D11Resource*>(resource.handle);
      D3D11_TEXTURE2D_DESC desc;
      if (!GetTextureDesc(native_resource, desc) || !CanBeIcon(desc.Width, desc.Height, desc.Format) || desc.ArraySize != 1) return;
      const Mapping mapping = { static_cast<const uint8_t*>(data->data), data->row_pitch };
      native_resource->SetPrivateData(mapping_guid, sizeof(mapping), &mapping);
   }

   // ReShade calls this before the actual "Unmap()", so the memory can still be read
   inline void OnUnmapTextureRegion(reshade::api::device* device, reshade::api::resource resource, uint32_t subresource)
   {
      if (subresource != 0 || device->get_api() != reshade::api::device_api::d3d11) return;
      auto* const native_resource = reinterpret_cast<ID3D11Resource*>(resource.handle);
      Mapping mapping;
      UINT size = sizeof(mapping);
      if (FAILED(native_resource->GetPrivateData(mapping_guid, &size, &mapping)) || size != sizeof(mapping)) return;
      native_resource->SetPrivateData(mapping_guid, 0, nullptr);
      D3D11_TEXTURE2D_DESC desc;
      if (!GetTextureDesc(native_resource, desc)) return;
      const size_t slot = FindIcon(mapping.data, mapping.row_pitch, desc.Width, desc.Height, desc.Format);
      if (desc.Usage == D3D11_USAGE_STAGING) SetSlot(native_resource, slot);
      else SetDrawnSlot(native_resource, slot);
   }

   // Never blocks the copy
   inline bool OnCopyTextureRegion(reshade::api::command_list* cmd_list, reshade::api::resource source, uint32_t source_subresource, const reshade::api::subresource_box* source_box, reshade::api::resource dest, uint32_t dest_subresource, const reshade::api::subresource_box* dest_box, reshade::api::filter_mode)
   {
      if (dest_subresource != 0 || (tracked_staging.load(std::memory_order_acquire) == 0 && !packs.load(std::memory_order_acquire)) || cmd_list->get_device()->get_api() != reshade::api::device_api::d3d11) return false;
      const bool src_origin = !source_box || (source_box->left == 0 && source_box->top == 0 && source_box->front == 0);
      const bool dst_origin = !dest_box || (dest_box->left == 0 && dest_box->top == 0 && dest_box->front == 0);
      const bool whole = source_subresource == 0 && src_origin && dst_origin;
      const size_t slot = whole ? GetSlot(reinterpret_cast<ID3D11Resource*>(source.handle)) : total_slots;
      SetDrawnSlot(reinterpret_cast<ID3D11Resource*>(dest.handle), slot); // Also forgets the icon if the texture is used for something else now
      return false;
   }

   inline bool OnCopyResource(reshade::api::command_list* cmd_list, reshade::api::resource source, reshade::api::resource dest)
   {
      if ((tracked_staging.load(std::memory_order_acquire) == 0 && !packs.load(std::memory_order_acquire)) || cmd_list->get_device()->get_api() != reshade::api::device_api::d3d11) return false;
      const size_t slot = GetSlot(reinterpret_cast<ID3D11Resource*>(source.handle));
      SetDrawnSlot(reinterpret_cast<ID3D11Resource*>(dest.handle), slot);
      return false;
   }

   inline void CheckTextureUpdate(reshade::api::device* device, const reshade::api::subresource_data& data, reshade::api::resource dest, uint32_t subresource, const reshade::api::subresource_box* box)
   {
      if (subresource != 0 || !data.data || !device || device->get_api() != reshade::api::device_api::d3d11) return;
      if (box && (box->left != 0 || box->top != 0 || box->front != 0)) return;
      auto* const native_resource = reinterpret_cast<ID3D11Resource*>(dest.handle);
      D3D11_TEXTURE2D_DESC desc;
      if (!GetTextureDesc(native_resource, desc) || !CanBeIcon(desc.Width, desc.Height, desc.Format) || desc.ArraySize != 1) return;
      if (box && (box->right - box->left != desc.Width || box->bottom - box->top != desc.Height)) return;
      const size_t slot = FindIcon(static_cast<const uint8_t*>(data.data), data.row_pitch, desc.Width, desc.Height, desc.Format);
      if (desc.Usage == D3D11_USAGE_STAGING) SetSlot(native_resource, slot);
      else SetDrawnSlot(native_resource, slot);
   }

   inline bool OnUpdateTextureRegion(reshade::api::device* device, const reshade::api::subresource_data& data, reshade::api::resource dest, uint32_t subresource, const reshade::api::subresource_box* box)
   {
      CheckTextureUpdate(device, data, dest, subresource, box);
      return false;
   }

   inline bool OnUpdateTextureRegionCommand(reshade::api::command_list* cmd_list, const reshade::api::subresource_data& data, reshade::api::resource dest, uint32_t subresource, const reshade::api::subresource_box* box)
   {
      if (cmd_list) CheckTextureUpdate(cmd_list->get_device(), data, dest, subresource, box);
      return false;
   }

   // After "CoreMain()", like the others
   inline void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::init_resource>(OnInitResource);
      reshade::register_event<reshade::addon_event::map_texture_region>(OnMapTextureRegion);
      reshade::register_event<reshade::addon_event::unmap_texture_region>(OnUnmapTextureRegion);
      reshade::register_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
      reshade::register_event<reshade::addon_event::copy_resource>(OnCopyResource);
      reshade::register_event<reshade::addon_event::update_texture_region>(OnUpdateTextureRegion);
      reshade::register_event<reshade::addon_event::update_texture_region_command>(OnUpdateTextureRegionCommand);
   }

   inline void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::init_resource>(OnInitResource);
      reshade::unregister_event<reshade::addon_event::map_texture_region>(OnMapTextureRegion);
      reshade::unregister_event<reshade::addon_event::unmap_texture_region>(OnUnmapTextureRegion);
      reshade::unregister_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
      reshade::unregister_event<reshade::addon_event::copy_resource>(OnCopyResource);
      reshade::unregister_event<reshade::addon_event::update_texture_region>(OnUpdateTextureRegion);
      reshade::unregister_event<reshade::addon_event::update_texture_region_command>(OnUpdateTextureRegionCommand);
   }

   // All pixel shaders that draw controller button icons (layout, vertexcolormodtex*, and BLUE_REFLECTION 2D textured shaders, all sample t0)
   constexpr bool IsLayoutShader(uint32_t pixel_shader_hash)
   {
      switch (pixel_shader_hash)
      {
      case 0xE2A52FDEu: // layout ps#34
      case 0xC470F509u: // layout ps#33
      case 0xEF34DEF9u: // layout ps#35
      case 0x44DEA51Bu: // layout ps#36
      case 0x0EE451C3u: // layout ps#37
      case 0xECB3BF43u: // vertexcolormodtex2d
      case 0xA254AC39u: // vertexcolormodtexhdroff2d
      case 0xA679E920u: // vertexcolormodtex / vertexcolormodtexhdroff
      case 0x5D15CFEEu: // BLUE_REFLECTION ps#2
      case 0xF169ED6Cu: // BLUE_REFLECTION ps#3
      case 0x987DC89Cu: // BLUE_REFLECTION ps#4
      case 0x9C6A6911u: // BLUE_REFLECTION ps#5
      case 0xC08AEF45u: // BLUE_REFLECTION ps#6
      case 0x679E15B7u: // BLUE_REFLECTION ps#31
      case 0x639234B9u: // ipu ps#1
         return true;
      default:
         return false;
      }
   }

   // 1 to 3
   inline int GetActiveFamily()
   {
      const LayoutMode current = mode;
      return std::clamp(current == LayoutMode::Auto ? detected_family.load(std::memory_order_relaxed) : int(current), 1, int(family_count));
   }

   // The view of the pack's icon for this texture of the game, made on first use. Two threads might both make it, then the last one stays
   inline com_ptr<ID3D11ShaderResourceView> GetReplacement(ID3D11Device* device, ID3D11Resource* resource, size_t family, size_t slot, bool srgb)
   {
      const GUID guid = GetReplacementGuid(family, slot, srgb);
      com_ptr<ID3D11ShaderResourceView> view;
      UINT size = sizeof(ID3D11ShaderResourceView*);
      if (SUCCEEDED(resource->GetPrivateData(guid, &size, &view)) && view)
         return view;

      const Packs* const loaded = packs.load(std::memory_order_acquire);
      if (!loaded || (*loaded)[family][slot].pixels.empty())
         return nullptr;
      const uint8_t* pixels = (*loaded)[family][slot].pixels.data();
      D3D11_SUBRESOURCE_DATA data[pack_mips] = {};
      for (UINT mip = 0; mip < pack_mips; mip++)
      {
         const UINT mip_size = pack_size >> mip;
         data[mip] = { pixels, mip_size * 4, 0 };
         pixels += size_t(mip_size) * mip_size * 4;
      }
      const CD3D11_TEXTURE2D_DESC desc(srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM, pack_size, pack_size, 1, pack_mips, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE);
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(device->CreateTexture2D(&desc, data, &texture)) || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, &view)))
         return nullptr;
      resource->SetPrivateDataInterface(guid, view.get());
      return view;
   }

   inline void OnDestroyDevice(ID3D11Device* device)
   {
      const std::lock_guard lock(polish_mutex);
      if (!device || aniso_sampler_device == device)
      {
         aniso_sampler.reset();
         aniso_sampler_device = nullptr;
      }
   }

   inline com_ptr<ID3D11SamplerState> GetAnisoSampler(ID3D11Device* device)
   {
      const std::lock_guard lock(polish_mutex);
      if (aniso_sampler && aniso_sampler_device == device) return aniso_sampler;
      aniso_sampler.reset();
      aniso_sampler_device = nullptr;
      if (!device) return nullptr;
      D3D11_SAMPLER_DESC desc = {};
      desc.Filter = D3D11_FILTER_ANISOTROPIC;
      desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.MaxAnisotropy = 16;
      desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
      desc.MinLOD = 0.f;
      desc.MaxLOD = D3D11_FLOAT32_MAX;
      if (SUCCEEDED(device->CreateSamplerState(&desc, &aniso_sampler)))
         aniso_sampler_device = device;
      return aniso_sampler;
   }

   inline com_ptr<ID3D11ShaderResourceView> GetPolishReplacement(ID3D11Device* device, ID3D11Resource* resource, size_t slot, bool srgb)
   {
      const GUID guid = GetPolishGuid(slot, srgb);
      com_ptr<ID3D11ShaderResourceView> view;
      UINT size = sizeof(ID3D11ShaderResourceView*);
      if (SUCCEEDED(resource->GetPrivateData(guid, &size, &view)) && view)
         return view;

      uint32_t width = 0, height = 0, mip_count = 0;
      std::vector<uint8_t> pixels_copy;
      {
         const std::lock_guard lock(polish_mutex);
         const PolishAsset& asset = polish_assets[slot - icon_count];
         if (asset.pixels.empty() || asset.mip_count == 0) return nullptr;
         width = asset.width;
         height = asset.height;
         mip_count = asset.mip_count;
         pixels_copy = asset.pixels;
      }
      std::vector<D3D11_SUBRESOURCE_DATA> data(mip_count);
      const uint8_t* ptr = pixels_copy.data();
      uint32_t w = width, h = height;
      for (uint32_t m = 0; m < mip_count; m++)
      {
         data[m] = { ptr, w * 4u, 0u };
         ptr += size_t(w) * h * 4u;
         w = (std::max)(w / 2u, 1u);
         h = (std::max)(h / 2u, 1u);
      }
      const CD3D11_TEXTURE2D_DESC desc(srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM, width, height, 1, mip_count, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE);
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(device->CreateTexture2D(&desc, data.data(), &texture)) || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, &view)))
         return nullptr;
      resource->SetPrivateDataInterface(guid, view.get());
      return view;
   }

   // Draws with the icon of the current controller (or mipmapped/antialiased UI texture) while it exists. If "context" is set, the draw has to happen before it's destroyed
   struct DrawScope
   {
      ID3D11DeviceContext* context = nullptr;
      com_ptr<ID3D11ShaderResourceView> original;
      com_ptr<ID3D11SamplerState> original_sampler;
      bool swapped_sampler = false;

      DrawScope(ID3D11Device* device, ID3D11DeviceContext* native_context, uint32_t pixel_shader_hash)
      {
         if (matched_textures.load(std::memory_order_acquire) == 0) return;
         if (!IsLayoutShader(pixel_shader_hash))
         {
#if DEVELOPMENT
            // Diagnostic: catch any unknown shader that binds a tagged button icon at t0 so we never miss a UI pass
            if (pixel_shader_hash != 0 && swapped_draws.load(std::memory_order_relaxed) == 0)
            {
               com_ptr<ID3D11ShaderResourceView> probe;
               native_context->PSGetShaderResources(0, 1, &probe);
               if (probe)
               {
                  com_ptr<ID3D11Resource> res;
                  probe->GetResource(&res);
                  if (res && GetSlot(res.get()) < icon_count)
                  {
                     static std::atomic<uint32_t> logged_hash = 0;
                     if (logged_hash.exchange(pixel_shader_hash) != pixel_shader_hash)
                     {
                        char msg[128];
                        snprintf(msg, sizeof(msg), "Blue Reflection ControllerPrompts: tagged icon drawn by unlisted PS 0x%08X", pixel_shader_hash);
                        reshade::log::message(reshade::log::level::warning, msg);
                     }
                  }
               }
            }
#endif
            return;
         }
         native_context->PSGetShaderResources(0, 1, &original);
         if (!original) return;
         com_ptr<ID3D11Resource> resource;
         original->GetResource(&resource);
         const size_t slot = GetSlot(resource.get());
         if (slot == total_slots) return;
         D3D11_SHADER_RESOURCE_VIEW_DESC desc;
         original->GetDesc(&desc);
         const bool is_srgb = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || desc.Format == DXGI_FORMAT_BC3_UNORM_SRGB);
         const com_ptr<ID3D11ShaderResourceView> replacement = (slot < icon_count)
            ? GetReplacement(device, resource.get(), size_t(GetActiveFamily()) - 1, slot, is_srgb)
            : GetPolishReplacement(device, resource.get(), slot, is_srgb);
         if (!replacement) return;
         ID3D11ShaderResourceView* const view = replacement.get();
         native_context->PSSetShaderResources(0, 1, &view);
         if (const com_ptr<ID3D11SamplerState> smp = GetAnisoSampler(device))
         {
            native_context->PSGetSamplers(0, 1, &original_sampler);
            ID3D11SamplerState* const s = smp.get();
            native_context->PSSetSamplers(0, 1, &s);
            swapped_sampler = true;
         }
         context = native_context;
         if (slot < icon_count) swapped_draws.fetch_add(1u, std::memory_order_relaxed);
         else polished_draws.fetch_add(1u, std::memory_order_relaxed);
      }

      ~DrawScope()
      {
         if (!context) return;
         ID3D11ShaderResourceView* const view = original.get();
         context->PSSetShaderResources(0, 1, &view);
         if (swapped_sampler)
         {
            ID3D11SamplerState* const s = original_sampler.get();
            context->PSSetSamplers(0, 1, &s);
         }
      }

      DrawScope(const DrawScope&) = delete;
      DrawScope& operator=(const DrawScope&) = delete;
   };

   // "RID_DEVICE_INFO_HID" of all HID devices to a family. A Sony or Nintendo controller wins over an Xbox one, as that is usually the virtual one of Steam Input or DS4Windows.
   // Keeps the current family if there is no controller, so the icons don't change when a wireless one goes to sleep, or if both Sony and Nintendo are connected
   inline int ChooseFamily(const std::vector<RID_DEVICE_INFO_HID>& devices, int current)
   {
      bool connected[family_count + 1] = {};
      for (const RID_DEVICE_INFO_HID& device : devices)
      {
         if (device.usUsagePage != 0x01 || (device.usUsage != 0x04 && device.usUsage != 0x05)) continue; // Generic desktop: joystick, gamepad
         connected[device.dwVendorId == 0x054C ? 2 : device.dwVendorId == 0x057E ? 3 : 1] = true;
      }
      if (current >= 2 && current <= 3 && connected[current]) return current;
      return connected[2] ? 2 : connected[3] ? 3 : connected[1] ? 1 : current;
   }

   inline void DetectFamily()
   {
      UINT count = 0;
      if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) == UINT(-1)) return;
      count += 8; // Some might be connected in between
      std::vector<RAWINPUTDEVICELIST> list(count);
      const UINT written = GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST));
      if (written == UINT(-1)) return;
      std::vector<RID_DEVICE_INFO_HID> devices;
      for (UINT i = 0; i < written; i++)
      {
         if (list[i].dwType != RIM_TYPEHID) continue;
         RID_DEVICE_INFO info = { sizeof(info) };
         UINT size = sizeof(info);
         const UINT result = GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICEINFO, &info, &size);
         if (result != UINT(-1) && result != 0) devices.push_back(info.hid);
      }
      detected_family.store(ChooseFamily(devices, detected_family.load(std::memory_order_relaxed)), std::memory_order_relaxed);
   }

   // Once per frame
   inline void OnPresent()
   {
      static std::chrono::steady_clock::time_point next = {};
      const auto now = std::chrono::steady_clock::now();
      if (now < next) return;
      next = now + std::chrono::milliseconds(1500);
      DetectFamily();
   }

   inline void LoadConfigs(reshade::api::effect_runtime* runtime = nullptr)
   {
      int saved = 0;
      if (reshade::get_config_value(runtime, NAME, "ControllerPromptLayout", saved) && saved >= 0 && saved <= int(family_count))
         mode = LayoutMode(saved);
   }

   inline void DrawImGuiSettings(reshade::api::effect_runtime* runtime = nullptr)
   {
      char automatic[48];
      snprintf(automatic, sizeof(automatic), "Auto (Detected: %s)", family_names[size_t(std::clamp(detected_family.load(std::memory_order_relaxed), 1, int(family_count))) - 1]);
      const char* const items[] = { automatic, family_names[0], family_names[1], family_names[2] };
      int current = int(mode);
      if (ImGui::Combo("Controller Prompts", &current, items, int(std::size(items))))
      {
         mode = LayoutMode(current);
         reshade::set_config_value(runtime, NAME, "ControllerPromptLayout", current);
      }
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Chooses which controller button icons are shown in the UI. Changes take effect immediately.\nAuto detects your connected controller and prefers PlayStation or Switch when multiple controllers are present.");
#if DEVELOPMENT
      const uint32_t found = uint32_t(std::popcount(matched_icons.load(std::memory_order_relaxed)));
      if (found && packs.load(std::memory_order_acquire)) ImGui::TextDisabled("%u of %u button icons found", found, uint32_t(icon_count));
      else ImGui::TextDisabled("No button icons found yet");
#endif
   }
}
