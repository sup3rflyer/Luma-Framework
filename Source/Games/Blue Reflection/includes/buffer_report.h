#pragma once

#if DEVELOPMENT

#include <fstream>

// Writes down every engine buffer that each pass reads and writes (format, view format, size, blending), once per unique combination, while the game is played.
// Off unless the environment has BR_BUFFER_REPORT=1 (or "enabled" is set while the game runs): asking for the state of every draw costs a lot.
// Output: "%TEMP%\luma-blue-reflection\buffers-<pid>.tsv". Summarize it with "tools/buffer_report.py".
namespace BufferReport
{
   inline bool enabled = [] { char value[4] = {}; return GetEnvironmentVariableA("BR_BUFFER_REPORT", value, sizeof(value)) == 1 && value[0] == '1'; }();
   inline std::mutex mutex;
   inline std::unordered_set<uint64_t> seen;
   inline std::ofstream file;

   inline uint64_t Mix(uint64_t hash, uint64_t value)
   {
      hash ^= value + 0x9E3779B97F4A7C15ull + (hash << 6) + (hash >> 2);
      return hash;
   }

   struct Entry
   {
      char type;
      uint32_t slot;
      D3D11_TEXTURE2D_DESC desc;
      DXGI_FORMAT view_format;
      bool back_buffer;
   };

   inline bool Describe(ID3D11View* view, DXGI_FORMAT view_format, char type, uint32_t slot, DeviceData& device_data, Entry& entry)
   {
      com_ptr<ID3D11Resource> resource;
      view->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      if (!resource || FAILED(resource->QueryInterface(&texture)))
         return false;
      entry = { type, slot, {}, view_format, false };
      texture->GetDesc(&entry.desc);
      const std::shared_lock lock(device_data.mutex);
      entry.back_buffer = device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(resource.get()));
      return true;
   }

   // "source factor, destination factor, operation" for colour and alpha, as D3D11 enum values
   inline std::string DescribeBlend(const D3D11_RENDER_TARGET_BLEND_DESC& desc)
   {
      if (!desc.BlendEnable) return "-";
      return std::to_string(desc.SrcBlend) + ',' + std::to_string(desc.DestBlend) + ',' + std::to_string(desc.BlendOp) + '/' + std::to_string(desc.SrcBlendAlpha) + ',' + std::to_string(desc.DestBlendAlpha) + ',' + std::to_string(desc.BlendOpAlpha);
   }

   inline void OnPass(ID3D11DeviceContext* context, DeviceData& device_data, uint32_t shader_hash, bool compute)
   {
      if (!enabled) return;
      std::vector<Entry> entries;
      Entry entry;
      bool blending = false;
      std::string blend[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      std::fill(std::begin(blend), std::end(blend), "-");
      uint32_t write_mask[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      std::fill(std::begin(write_mask), std::end(write_mask), uint32_t(D3D11_COLOR_WRITE_ENABLE_ALL));
      D3D11_VIEWPORT viewport = {};
      if (!compute)
      {
         com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         com_ptr<ID3D11DepthStencilView> dsv;
         context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
         for (uint32_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
         {
            if (!rtvs[i]) continue;
            D3D11_RENDER_TARGET_VIEW_DESC desc;
            rtvs[i]->GetDesc(&desc);
            if (Describe(rtvs[i].get(), desc.Format, 'R', i, device_data, entry)) entries.push_back(entry);
         }
         if (dsv)
         {
            D3D11_DEPTH_STENCIL_VIEW_DESC desc;
            dsv->GetDesc(&desc);
            if (Describe(dsv.get(), desc.Format, 'D', 0, device_data, entry)) entries.push_back(entry);
         }
         UINT viewports = 1;
         context->RSGetViewports(&viewports, &viewport);
         com_ptr<ID3D11BlendState> blend_state;
         context->OMGetBlendState(&blend_state, nullptr, nullptr);
         if (blend_state)
         {
            D3D11_BLEND_DESC desc;
            blend_state->GetDesc(&desc);
            blending = desc.RenderTarget[0].BlendEnable;
            for (uint32_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
            {
               const auto& target = desc.RenderTarget[desc.IndependentBlendEnable ? i : 0];
               blend[i] = DescribeBlend(target);
               write_mask[i] = target.RenderTargetWriteMask;
            }
         }
      }
      else
      {
         com_ptr<ID3D11UnorderedAccessView> uavs[D3D11_PS_CS_UAV_REGISTER_COUNT];
         context->CSGetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, &uavs[0]);
         for (uint32_t i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; i++)
         {
            if (!uavs[i]) continue;
            D3D11_UNORDERED_ACCESS_VIEW_DESC desc;
            uavs[i]->GetDesc(&desc);
            if (Describe(uavs[i].get(), desc.Format, 'U', i, device_data, entry)) entries.push_back(entry);
         }
      }

      uint64_t key = Mix(shader_hash, uint64_t(compute) | uint64_t(blending) << 1);
      for (uint32_t i = 0; i < 2; i++)
         key = Mix(key, std::hash<std::string>()(blend[i]) ^ write_mask[i]);
      key = Mix(key, uint64_t(viewport.Width) << 32 | uint64_t(viewport.Height));
      for (const Entry& e : entries)
         key = Mix(key, uint64_t(e.desc.Format) | uint64_t(e.view_format) << 8 | uint64_t(e.desc.Width) << 16 | uint64_t(e.desc.Height) << 32 | uint64_t(e.slot) << 48 | uint64_t(e.type) << 52 | uint64_t(e.back_buffer) << 60);
      {
         const std::lock_guard lock(mutex);
         if (!seen.insert(key).second) return;
      }

      // Only the inputs that the GPU writes too (skips material textures)
      com_ptr<ID3D11ShaderResourceView> srvs[24];
      if (compute) context->CSGetShaderResources(0, 24, &srvs[0]);
      else context->PSGetShaderResources(0, 24, &srvs[0]);
      for (uint32_t i = 0; i < 24; i++)
      {
         if (!srvs[i]) continue;
         D3D11_SHADER_RESOURCE_VIEW_DESC desc;
         srvs[i]->GetDesc(&desc);
         if (Describe(srvs[i].get(), desc.Format, 'S', i, device_data, entry) && (entry.desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_DEPTH_STENCIL)) != 0) entries.push_back(entry);
      }

      const std::lock_guard lock(mutex);
      if (!file.is_open())
      {
         std::error_code error;
         const auto folder = std::filesystem::temp_directory_path(error) / "luma-blue-reflection";
         std::filesystem::create_directories(folder, error);
         file.open(folder / ("buffers-" + std::to_string(GetCurrentProcessId()) + ".tsv"));
         file << "frame\tstage\tshader\ttype\tslot\twidth\theight\tlayers\tmips\tsamples\tformat\tview_format\tbind_flags\tblending\tback_buffer\tblend_state\twrite_mask\tviewport\n";
      }
      char hash[16];
      std::snprintf(hash, sizeof(hash), "%08X", shader_hash);
      for (const Entry& e : entries)
      {
         file << cb_luma_global_settings.FrameIndex << '\t' << (compute ? "cs" : "ps") << '\t' << hash << '\t' << e.type << '\t' << e.slot << '\t' << e.desc.Width << '\t' << e.desc.Height << '\t' << e.desc.ArraySize << '\t'
              << e.desc.MipLevels << '\t' << e.desc.SampleDesc.Count << '\t' << GetFormatNameSafe(e.desc.Format) << '\t' << GetFormatNameSafe(e.view_format) << '\t' << e.desc.BindFlags << '\t' << blending << '\t' << e.back_buffer << '\t'
              << (e.type == 'R' ? blend[e.slot] : "-") << '\t' << (e.type == 'R' ? write_mask[e.slot] : 15u) << '\t' << uint32_t(viewport.Width) << 'x' << uint32_t(viewport.Height) << '\n';
      }
      file.flush();
   }
}

#endif // DEVELOPMENT
