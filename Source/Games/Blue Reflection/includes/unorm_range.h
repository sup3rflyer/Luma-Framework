#pragma once
#include "draw_targets.h"

// The finished image was an 8 bit UNORM buffer: the output of every draw is limited to 0-1, and so is the result of its blending. We store it as 16 bit float, where neither happens,
// so interface elements that add light (battle: blend "SRC_ALPHA, ONE") pushed the image up to 333 nits in the game, instead of SDR white.
// This brings the original behaviour back for everything that is drawn onto the finished image, with 16 bits of precision:
// - The pixel shader is swapped for a copy with saturated output. Only there: the game uses the same shaders on the linear scene too, where values above 1 are fine.
// - After blending that can leave the range, the same geometry is drawn again with the blend operation "min", against 1 (or "max", against 0).
// HDR doesn't change any of this, its light above 1 is kept apart from this image, see "hdr_output.h".
namespace UnormRange
{
   // "return 1.0;" and "return 0.0;", ps_4_0
   constexpr uint8_t shader_code_one[] = {
      0x44, 0x58, 0x42, 0x43, 0x9D, 0x69, 0xC1, 0xEA, 0x9A, 0xE6, 0x1C, 0x65, 0x1A, 0x5E, 0xA3, 0x34, 0xA0, 0xE0, 0x08, 0x58, 0x01, 0x00, 0x00, 0x00,
      0xB0, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x00, 0x00, 0x70, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
      0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x4F, 0x53, 0x47, 0x4E, 0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x08, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x54, 0x61, 0x72, 0x67, 0x65, 0x74, 0x00, 0xAB, 0xAB, 0x53, 0x48, 0x44, 0x52, 0x38, 0x00, 0x00, 0x00,
      0x40, 0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03, 0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x08,
      0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x80, 0x3F,
      0x00, 0x00, 0x80, 0x3F, 0x3E, 0x00, 0x00, 0x01
   };
   constexpr uint8_t shader_code_zero[] = {
      0x44, 0x58, 0x42, 0x43, 0xDC, 0x56, 0xC0, 0x5D, 0xF6, 0x39, 0xB1, 0x44, 0xA3, 0x05, 0x4A, 0x65, 0xF0, 0xFD, 0x89, 0xA5, 0x01, 0x00, 0x00, 0x00,
      0xB0, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x00, 0x00, 0x70, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
      0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x4F, 0x53, 0x47, 0x4E, 0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x08, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x54, 0x61, 0x72, 0x67, 0x65, 0x74, 0x00, 0xAB, 0xAB, 0x53, 0x48, 0x44, 0x52, 0x38, 0x00, 0x00, 0x00,
      0x40, 0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03, 0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x08,
      0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x3E, 0x00, 0x00, 0x01
   };
   constexpr size_t max_shader_size = 8192; // Everything that draws the interface, and the copies, is tiny

   inline bool enabled = false;
   inline std::atomic<uint32_t> limited_shaders = 0, clipped_draws = 0;

   inline std::shared_mutex code_mutex;
   inline std::unordered_map<uint32_t, std::vector<uint8_t>> limited_code; // By the hash of the original. Entries are never changed or removed

   inline std::mutex pending_mutex;
   inline std::unordered_set<uint32_t> pending_shaders; // Patched, but not created on the device yet, see "WarmupPendingShaders()"
   inline std::atomic<uint32_t> frame_shaders_created = 0;

   // Shaders created on the device since the last call, by draws and by the warmup
   inline uint32_t TakeFrameShadersCreated()
   {
      return frame_shaders_created.exchange(0, std::memory_order_relaxed);
   }

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      std::mutex mutex;
      std::unordered_map<uint32_t, com_ptr<ID3D11PixelShader>> limited_shaders; // Null if it can't be limited
      com_ptr<ID3D11PixelShader> one, zero;
      com_ptr<ID3D11BlendState> blend_min, blend_max;
      com_ptr<ID3D11DepthStencilState> no_depth;
   };

   // Sets the saturate bit on every instruction that writes "o0". "tokens" starts after the version and length of the "SHEX" chunk.
   // Returns false if that isn't enough to limit the whole output (other outputs, or written by an instruction that can't saturate).
   inline bool Saturate(uint32_t* tokens, size_t count)
   {
      constexpr uint32_t opcode_custom_data = 53, saturate_bit = 1u << 13;
      uint32_t written = 0;
      for (size_t i = 0; i < count;)
      {
         const uint32_t opcode = tokens[i] & 0x7FF;
         const size_t length = opcode == opcode_custom_data ? (i + 1 < count ? tokens[i + 1] : 0) : ((tokens[i] >> 24) & 0x7F);
         if (length == 0 || i + length > count) return false;
         const bool declaration = opcode == opcode_custom_data || (opcode >= 88 && opcode <= 106) || (opcode >= 113 && opcode <= 120) || (opcode >= 143 && opcode <= 162);
         if (!declaration)
         {
            size_t operand = i + 1;
            for (uint32_t token = tokens[i]; (token >> 31) != 0 && operand < i + length; operand++) token = tokens[operand]; // Extended opcodes
            if (operand + 1 < i + length && ((tokens[operand] >> 12) & 0xFF) == 2) // Writes an output
            {
               bool can_saturate = false;
               for (const uint32_t allowed : { 0u, 14u, 15u, 16u, 17u, 25u, 26u, 47u, 50u, 51u, 52u, 54u, 55u, 56u, 68u, 75u }) // add, div, dp2, dp3, dp4, exp, frc, log, mad, min, max, mov, movc, mul, rsq, sqrt
                  can_saturate |= opcode == allowed;
               if (!can_saturate || (tokens[operand] >> 31) != 0 || tokens[operand + 1] != 0) return false;
               tokens[i] |= saturate_bit;
               written |= (tokens[operand] >> 4) & 0xF;
            }
         }
         i += length;
      }
      return written == 0xF;
   }

   // Called for every pixel shader that the game creates
   inline void OnShader(uint32_t shader_hash, const std::byte* code, size_t size, const std::byte* shader_object, size_t shader_object_size)
   {
      if (!enabled || !code || !shader_object || shader_object_size > max_shader_size) return;
      std::vector<std::byte> patched(code, code + size);
      if (!Saturate(reinterpret_cast<uint32_t*>(patched.data()), size / sizeof(uint32_t))) return;
      std::vector<uint8_t> object = Patch::BuildPatchedContainer(shader_object, shader_object_size, size_t(code - shader_object), patched.data(), size);
      if (object.empty()) return;
      {
         const std::unique_lock lock(code_mutex);
         if (limited_code.emplace(shader_hash, std::move(object)).second) limited_shaders++;
      }
      const std::lock_guard lock(pending_mutex); // Also if the code was known already: this can be a new device
      pending_shaders.insert(shader_hash);
   }

   // Called by the thread that records the draws and by the one that presents. No lock of ours is held during a call of D3D11: the other thread could own D3D11's internal lock and wait for ours.
   // If both make the same one, the first stays. "created" is set if this call went to the driver.
   inline com_ptr<ID3D11PixelShader> GetLimitedShader(ID3D11Device* device, DeviceState& state, uint32_t shader_hash, bool* created = nullptr)
   {
      {
         const std::lock_guard lock(state.mutex);
         const auto entry = state.limited_shaders.find(shader_hash);
         if (entry != state.limited_shaders.end()) return entry->second;
      }
      const std::vector<uint8_t>* code = nullptr;
      {
         const std::shared_lock lock(code_mutex);
         const auto entry = limited_code.find(shader_hash);
         if (entry != limited_code.end()) code = &entry->second;
      }
      com_ptr<ID3D11PixelShader> shader;
      if (code)
      {
         if (FAILED(device->CreatePixelShader(code->data(), code->size(), nullptr, &shader)))
            reshade::log::message(reshade::log::level::error, "Blue Reflection: the limited copy of an interface shader was rejected");
         frame_shaders_created.fetch_add(1, std::memory_order_relaxed);
         if (created) *created = true;
      }
      const std::lock_guard lock(state.mutex);
      return state.limited_shaders.try_emplace(shader_hash, std::move(shader)).first->second;
   }

   // Call once per present. Creates shaders that the game loaded, before their first draw needs them. Those that a draw already created don't count.
   // Returns how many were created. Without this, "GetLimitedShader()" creates them at the first draw.
   inline uint32_t WarmupPendingShaders(ID3D11Device* device, DeviceState& state, uint32_t max_per_call = 4)
   {
      uint32_t count = 0;
      while (device && count < max_per_call)
      {
         uint32_t shader_hash;
         {
            const std::lock_guard lock(pending_mutex);
            if (pending_shaders.empty()) break;
            shader_hash = *pending_shaders.begin();
            pending_shaders.erase(pending_shaders.begin());
         }
         bool created = false;
         GetLimitedShader(device, state, shader_hash, &created);
         if (created) count++;
      }
      return count;
   }

   // Like "GetLimitedShader()": never call D3D11 with the lock held. The thread that presents can own D3D11's internal lock while it waits for ours
   inline bool CreateStates(ID3D11Device* device, DeviceState& state)
   {
      {
         const std::lock_guard lock(state.mutex);
         if (state.no_depth) return true;
      }
      com_ptr<ID3D11PixelShader> one, zero;
      com_ptr<ID3D11BlendState> blend_min, blend_max;
      com_ptr<ID3D11DepthStencilState> no_depth;
      D3D11_BLEND_DESC blend = {};
      blend.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN, D3D11_COLOR_WRITE_ENABLE_ALL };
      if (FAILED(device->CreateBlendState(&blend, &blend_min))) return false;
      blend.RenderTarget[0].BlendOp = blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
      if (FAILED(device->CreateBlendState(&blend, &blend_max))) return false;
      if (FAILED(device->CreatePixelShader(shader_code_one, sizeof(shader_code_one), nullptr, &one)) || FAILED(device->CreatePixelShader(shader_code_zero, sizeof(shader_code_zero), nullptr, &zero))) return false;
      const D3D11_DEPTH_STENCIL_DESC depth = {}; // All off: clipping more than what was drawn is harmless, as everything else is in range already
      if (FAILED(device->CreateDepthStencilState(&depth, &no_depth))) return false;
      const std::lock_guard lock(state.mutex);
      if (state.no_depth) return true;
      state.one = std::move(one);
      state.zero = std::move(zero);
      state.blend_min = std::move(blend_min);
      state.blend_max = std::move(blend_max);
      state.no_depth = std::move(no_depth);
      return true;
   }

   // With inputs and destination in 0-1: which side can the result of this blending leave the range on?
   inline void GetOverflow(D3D11_BLEND source, D3D11_BLEND dest, D3D11_BLEND_OP operation, bool& above, bool& below)
   {
      if (operation == D3D11_BLEND_OP_MIN || operation == D3D11_BLEND_OP_MAX) return;
      if (operation != D3D11_BLEND_OP_ADD)
      {
         below = true;
         return;
      }
      const auto complementary = [](D3D11_BLEND a, D3D11_BLEND b) { return (a == D3D11_BLEND_SRC_ALPHA && b == D3D11_BLEND_INV_SRC_ALPHA) || (a == D3D11_BLEND_DEST_ALPHA && b == D3D11_BLEND_INV_DEST_ALPHA) || (a == D3D11_BLEND_BLEND_FACTOR && b == D3D11_BLEND_INV_BLEND_FACTOR); };
      if (source != D3D11_BLEND_ZERO && dest != D3D11_BLEND_ZERO && !complementary(source, dest) && !complementary(dest, source)) above = true;
   }

   // Draws in place of the game if the target is the finished image
   inline bool Draw(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, uint32_t shader_hash, std::function<void()>* original_draw, DrawTargets* cached = nullptr, bool preserve_hdr_backbuffer = false, ID3D11PixelShader* override_limited = nullptr)
   {
      if (!original_draw || shader_hash == 0) return false;
      if (auto_texture_format_upgrade_shader_hashes.contains(shader_hash)) return false; // These write the finished image, our versions of them stay in range
      DrawTargets local;
      DrawTargets& targets = cached ? *cached : local;
      targets.Load(context);
      if (!targets.IsSingleTarget() || !targets.resources[0]) return false;
      bool is_back_buffer = false;
      {
         const std::shared_lock lock(device_data.mutex);
         is_back_buffer = device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(targets.resources[0].get()));
         if (!is_back_buffer && !device_data.resource_upgrades.mirror_views_to_mirror_resources.contains(reinterpret_cast<uint64_t>(targets.rtvs[0].get()))) return false;
      }

      com_ptr<ID3D11DepthStencilState> depth;
      UINT stencil_ref;
      context->OMGetDepthStencilState(&depth, &stencil_ref);
      D3D11_DEPTH_STENCIL_DESC depth_desc = CD3D11_DEPTH_STENCIL_DESC(CD3D11_DEFAULT());
      if (depth) depth->GetDesc(&depth_desc);
      if (targets.dsv && depth_desc.DepthEnable) return false; // Characters, drawn into the source of the reflections. "SaturateOutput" takes care of that
      if (!CreateStates(device, state)) return false;

      com_ptr<ID3D11BlendState> blend;
      FLOAT factor[4];
      UINT sample_mask;
      context->OMGetBlendState(&blend, factor, &sample_mask);
      D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(CD3D11_DEFAULT());
      if (blend) blend->GetDesc(&blend_desc);
      const auto& target = blend_desc.RenderTarget[0];

      com_ptr<ID3D11PixelShader> original;
      context->PSGetShader(&original, nullptr, nullptr);
      const com_ptr<ID3D11PixelShader> limited_holder = override_limited ? nullptr : GetLimitedShader(device, state, shader_hash);
      ID3D11PixelShader* const limited = override_limited ? override_limited : limited_holder.get();
      bool above = !limited, below = !limited;
      if (target.BlendEnable)
      {
         GetOverflow(target.SrcBlend, target.DestBlend, target.BlendOp, above, below);
         GetOverflow(target.SrcBlendAlpha, target.DestBlendAlpha, target.BlendOpAlpha, above, below);
      }
      // On the HDR scRGB back buffer, never clamp existing scene values > 1.0 down to 1.0 with blend_min!
      // The limited shader already keeps the UI element itself within [0, 1].
      if (is_back_buffer && preserve_hdr_backbuffer) above = false;

      if (limited) context->PSSetShader(limited, nullptr, 0);
      (*original_draw)();
      if (above || below)
      {
         context->OMSetDepthStencilState(state.no_depth.get(), 0);
         if (above)
         {
            context->PSSetShader(state.one.get(), nullptr, 0);
            context->OMSetBlendState(state.blend_min.get(), nullptr, sample_mask);
            (*original_draw)();
         }
         if (below)
         {
            context->PSSetShader(state.zero.get(), nullptr, 0);
            context->OMSetBlendState(state.blend_max.get(), nullptr, sample_mask);
            (*original_draw)();
         }
         context->OMSetBlendState(blend.get(), factor, sample_mask);
         context->OMSetDepthStencilState(depth.get(), stencil_ref);
         clipped_draws++;
      }
      context->PSSetShader(original.get(), nullptr, 0);
      return true;
   }
}
