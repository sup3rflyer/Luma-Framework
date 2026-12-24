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
   constexpr uint32_t original_size = 40;
   constexpr uint32_t pack_size = 160;
   constexpr UINT pack_mips = std::bit_width(pack_size);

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

   inline std::filesystem::path& folder = *new std::filesystem::path;
   inline std::once_flag load_once;
   inline std::atomic<const Packs*> packs = nullptr; // Never freed: read by the game's threads until the end

   // {7C2E51B4-93D6-4A0E-8F27-5B1D6E0C4A01}: which icon a texture holds, one byte
   inline constexpr GUID slot_guid = { 0x7c2e51b4, 0x93d6, 0x4a0e, { 0x8f, 0x27, 0x5b, 0x1d, 0x6e, 0x0c, 0x4a, 0x01 } };
   // {7C2E51B4-93D6-4A0E-8F27-5B1D6E0C4A02}: "Mapping", while a texture is mapped
   inline constexpr GUID mapping_guid = { 0x7c2e51b4, 0x93d6, 0x4a0e, { 0x8f, 0x27, 0x5b, 0x1d, 0x6e, 0x0c, 0x4a, 0x02 } };
   // {7C2E51B4-93D6-4A0E-xxxx-5B1D6E0C4A03}: the replacements, attached to the game's texture so they are released together with it
   constexpr GUID GetReplacementGuid(size_t family, size_t slot, bool srgb)
   {
      return { 0x7c2e51b4, 0x93d6, 0x4a0e, { uint8_t(0x80 | (family << 1) | size_t(srgb)), uint8_t(slot), 0x5b, 0x1d, 0x6e, 0x0c, 0x4a, 0x03 } };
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

   // The cheap test that nearly every other texture fails
   constexpr bool CanBeIcon(uint32_t width, uint32_t height, DXGI_FORMAT format)
   {
      return width == height && (width == original_size || width == pack_size)
         && (format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_TYPELESS || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
          || format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_TYPELESS || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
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

   // Which icon the pixels are, or "icon_count"
   inline size_t FindIcon(const uint8_t* data, size_t row_pitch, uint32_t size)
   {
      EnsureLoaded();
      const Packs* const loaded = packs.load(std::memory_order_acquire);
      const size_t row = size_t(size) * 4;
      if (!loaded || !data || row_pitch < row)
         return icon_count;
      const auto pixels = std::make_unique_for_overwrite<uint8_t[]>(row * size);
      CopyFromMapping(pixels.get(), data, row_pitch, row, size);
      const uint64_t hash = Hash(pixels.get(), row * size);
      if (size == original_size)
         return std::find(original_hashes.begin(), original_hashes.end(), hash) - original_hashes.begin();
      for (const Pack& pack : *loaded)
      {
         for (size_t slot = 0; slot < icon_count; slot++)
         {
            if (!pack[slot].pixels.empty() && pack[slot].hash == hash) return slot;
         }
      }
      return icon_count;
   }

   inline size_t GetSlot(ID3D11Resource* resource)
   {
      uint8_t slot = 0;
      UINT size = sizeof(slot);
      return SUCCEEDED(resource->GetPrivateData(slot_guid, &size, &slot)) && size == sizeof(slot) && slot < icon_count ? slot : icon_count;
   }

   // "icon_count" removes the note
   inline void SetSlot(ID3D11Resource* resource, size_t slot)
   {
      const size_t previous = GetSlot(resource);
      if (previous == slot)
         return;
      const uint8_t value = uint8_t(slot);
      if (slot == icon_count) resource->SetPrivateData(slot_guid, 0, nullptr);
      else resource->SetPrivateData(slot_guid, sizeof(value), &value);
   }

   // For textures that get drawn, not for the staging ones
   inline void SetDrawnSlot(ID3D11Resource* resource, size_t slot)
   {
      SetSlot(resource, slot);
      if (slot == icon_count) return;
      matched_icons.fetch_or(1u << slot, std::memory_order_relaxed);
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
      const size_t slot = FindIcon(static_cast<const uint8_t*>(initial_data->data), initial_data->row_pitch, desc.texture.width);
      if (slot != icon_count) SetDrawnSlot(reinterpret_cast<ID3D11Resource*>(resource.handle), slot);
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
      const size_t slot = FindIcon(mapping.data, mapping.row_pitch, desc.Width);
      if (desc.Usage == D3D11_USAGE_STAGING) SetSlot(native_resource, slot);
      else SetDrawnSlot(native_resource, slot);
   }

   // Never blocks the copy
   inline bool OnCopyTextureRegion(reshade::api::command_list* cmd_list, reshade::api::resource source, uint32_t source_subresource, const reshade::api::subresource_box* source_box, reshade::api::resource dest, uint32_t dest_subresource, const reshade::api::subresource_box* dest_box, reshade::api::filter_mode)
   {
      if (dest_subresource != 0 || !packs.load(std::memory_order_acquire) || cmd_list->get_device()->get_api() != reshade::api::device_api::d3d11) return false;
      const bool src_origin = !source_box || (source_box->left == 0 && source_box->top == 0 && source_box->front == 0);
      const bool dst_origin = !dest_box || (dest_box->left == 0 && dest_box->top == 0 && dest_box->front == 0);
      const bool whole = source_subresource == 0 && src_origin && dst_origin;
      const size_t slot = whole ? GetSlot(reinterpret_cast<ID3D11Resource*>(source.handle)) : icon_count;
      SetDrawnSlot(reinterpret_cast<ID3D11Resource*>(dest.handle), slot); // Also forgets the icon if the texture is used for something else now
      return false;
   }

   inline bool OnCopyResource(reshade::api::command_list* cmd_list, reshade::api::resource source, reshade::api::resource dest)
   {
      if (!packs.load(std::memory_order_acquire) || cmd_list->get_device()->get_api() != reshade::api::device_api::d3d11) return false;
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
      const size_t slot = FindIcon(static_cast<const uint8_t*>(data.data), data.row_pitch, desc.Width);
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

   // Draws with the icon of the current controller while it exists. If "context" is set, the draw has to happen before it's destroyed
   struct DrawScope
   {
      ID3D11DeviceContext* context = nullptr;
      com_ptr<ID3D11ShaderResourceView> original;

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
                  if (res && GetSlot(res.get()) != icon_count)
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
         if (slot == icon_count) return;
         D3D11_SHADER_RESOURCE_VIEW_DESC desc;
         original->GetDesc(&desc);
         const com_ptr<ID3D11ShaderResourceView> replacement = GetReplacement(device, resource.get(), size_t(GetActiveFamily()) - 1, slot, desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
         if (!replacement) return;
         ID3D11ShaderResourceView* const view = replacement.get();
         native_context->PSSetShaderResources(0, 1, &view);
         context = native_context;
         swapped_draws.fetch_add(1u, std::memory_order_relaxed);
      }

      ~DrawScope()
      {
         if (!context) return;
         ID3D11ShaderResourceView* const view = original.get();
         context->PSSetShaderResources(0, 1, &view);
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
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("The button icons that the game shows. Changes immediately.\nAuto follows the connected controller, and prefers a PlayStation or Switch one if there are several.");
      const uint32_t found = uint32_t(std::popcount(matched_icons.load(std::memory_order_relaxed)));
      if (found && packs.load(std::memory_order_acquire)) ImGui::TextDisabled("%u of %u button icons found", found, uint32_t(icon_count));
      else ImGui::TextDisabled("No button icons found yet");
   }
}
