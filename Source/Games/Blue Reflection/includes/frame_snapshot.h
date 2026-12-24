#pragma once

#if DEVELOPMENT

#include <fstream>

// When "Print Screen" is pressed (so together with ReShade's screenshot), saves what the interesting passes of the next frame read (buffers and constants),
// and the state of every draw of that frame. This allows to reproduce and fix the effects outside of the game, with real inputs. Freezes the game for a moment.
// Only active if there's a "luma-snapshots.txt" next to the addon, with the path of the folder to write to. Read the files with "tools/snapshot.py".
namespace FrameSnapshot
{
   struct Pass
   {
      uint32_t shader_hash;
      const char* name;
      uint32_t srv_mask; // Textures to save
      uint32_t max_draws; // Constants are saved for this many draws, textures for the first one only
      bool shared_inputs = false; // These passes run after the GBuffer is complete and don't change each other's inputs, so each input is saved once
   };
   constexpr Pass passes[] = {
      { 0xC5461D91u, "shadowcaster", 0, 8 },
      { 0x0BB63901u, "hbao1", 0x1, 1 },
      { 0xDEA3D80Au, "hbao2", 0x15, 1 },
      { 0x4E06C8C4u, "aoapply", 0x3, 1 },
      { 0x2E6CAA73u, "wid", 0x6F, 1 },
      { 0x130D9397u, "ds-cll", 0xFFFF, 1, true },
      { 0x6BBA544Au, "dschara-cll", 0xFFFF, 2, true },
      { 0x7F0FD154u, "dscharas4-cll", 0xFFFF, 2, true },
      { 0xEDA3AD64u, "outline", 0, 32 },
      { 0xDFA0C330u, "noise", 0, 1 },
      { 0x25A4CF48u, "cloudheight", 0x1, 1 },
      { 0x27591952u, "cloudplane", 0x1, 1 },
      { 0xF6D20502u, "heightfog", 0x2, 1 },
      { 0xFCBACB51u, "heightfog2", 0x2, 1 },
      { 0xA13896DCu, "dof-coc", 0x7, 1 },
      { 0xC67CFC05u, "dof-down", 0x3, 1 },
      { 0x3E7C3954u, "dof-blur", 0x3, 1 },
      { 0x170B9B40u, "dof-hex", 0x3, 1 },
      { 0x3CC880F7u, "shaft-mask", 0x3, 1 },
      { 0x14C5B4F2u, "shaft-blur", 0x1, 1 },
      { 0xA8705B8Eu, "shaft-radial1", 0x1, 1 },
      { 0x732D11CDu, "shaft-radial2", 0x1, 1 },
      { 0x30BF4818u, "rlr", 0x7, 1 },
      { 0x04C34C60u, "mrlr", 0x30, 1 },
      { 0x72486A64u, "composite", 0x1FFF, 1 },
   };

   struct Saved
   {
      std::string name;
      com_ptr<ID3D11Resource> staging;
      uint32_t width = 0, height = 0, pixel_size = 0; // "width" is the size in bytes for constant buffers
   };

   enum class State { Idle, Recording, Waiting };
   inline std::recursive_mutex mutex;
   inline State state = State::Idle;
   inline std::filesystem::path root; // Empty: disabled
   inline uint32_t wait_frames = 0, draw_index = 0;
   inline int test_frame = -1;
   inline std::vector<Saved> saved;
   inline std::unordered_set<void*> saved_once;
   inline std::unordered_map<uint32_t, uint32_t> draws;
   inline std::ostringstream trace;
   inline bool key_was_down = false;
   inline bool remote_trigger = false;
   inline std::string custom_tag;
   inline std::string last_written_folder;
   inline std::function<void(const std::filesystem::path&)> extra_writer;

   inline bool TriggerRemote(const std::string& tag = "")
   {
      if (root.empty()) return false;
      const std::lock_guard lock(mutex);
      if (state != State::Idle) return false;
      custom_tag = tag;
      remote_trigger = true;
      return true;
   }

   inline bool IsIdle()
   {
      const std::lock_guard lock(mutex);
      return state == State::Idle && !remote_trigger;
   }

   inline bool IsRecording()
   {
      if (root.empty()) return false;
      const std::lock_guard lock(mutex);
      return state == State::Recording;
   }

   inline void Init(const std::filesystem::path& addon_folder)
   {
      std::ifstream config(addon_folder / "luma-snapshots.txt");
      std::string line;
      if (!std::getline(config, line)) return;
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      std::error_code error;
      if (std::filesystem::is_directory(line, error)) root = line;
      char frame[16]; // For tests: saves this frame without a key press
      if (GetEnvironmentVariableA("LUMA_SNAPSHOT_FRAME", frame, sizeof(frame)) != 0) test_frame = std::atoi(frame);
   }

   inline uint32_t PixelSize(DXGI_FORMAT format)
   {
      if (format >= DXGI_FORMAT_R32G32B32A32_TYPELESS && format <= DXGI_FORMAT_R32G32B32A32_SINT) return 16;
      if (format >= DXGI_FORMAT_R16G16B16A16_TYPELESS && format <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) return 8;
      if ((format >= DXGI_FORMAT_R10G10B10A2_TYPELESS && format <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) || (format >= DXGI_FORMAT_B8G8R8A8_UNORM && format <= DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)) return 4;
      if (format >= DXGI_FORMAT_R8G8_TYPELESS && format <= DXGI_FORMAT_R16_SINT) return 2;
      if (format >= DXGI_FORMAT_R8_TYPELESS && format <= DXGI_FORMAT_A8_UNORM) return 1;
      return 0; // Compressed, or not used by the game
   }

   // Saves a raw D3D11 Texture2D (e.g. DXR shared intermediate buffers) into the active snapshot folder
   inline void SaveTexture2D(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture, const std::string& name)
   {
      if (root.empty() || !device || !context || !texture) return;
      const std::lock_guard lock(mutex);
      if (state != State::Recording) return;
      D3D11_TEXTURE2D_DESC desc = {};
      texture->GetDesc(&desc);
      const UINT pixel_size = UINT(PixelSize(desc.Format));
      if (pixel_size == 0 || desc.SampleDesc.Count != 1) return;
      D3D11_TEXTURE2D_DESC staging_desc = desc;
      staging_desc.MipLevels = staging_desc.ArraySize = 1;
      staging_desc.Usage = D3D11_USAGE_STAGING;
      staging_desc.BindFlags = 0;
      staging_desc.MiscFlags = 0;
      staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      com_ptr<ID3D11Texture2D> staging;
      if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, &staging))) return;
      context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, texture, 0, nullptr);
      saved.push_back({ name + "_" + std::to_string(desc.Width) + "x" + std::to_string(desc.Height) + "_f" + std::to_string(desc.Format) + ".raw", com_ptr<ID3D11Resource>(staging.get()), desc.Width, desc.Height, pixel_size });
   }

   inline void SaveTexture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11ShaderResourceView* srv, const std::string& name, bool once)
   {
      com_ptr<ID3D11Resource> resource;
      srv->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      if (!resource || FAILED(resource->QueryInterface(&texture))) return;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      const bool gpu_written = (desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_DEPTH_STENCIL)) != 0;
      if (desc.SampleDesc.Count != 1 || (!gpu_written && (desc.Width > 512 || desc.Height > 512))) return; // Skip material textures, keep lookup tables
      once |= (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0; // Scene depth and shadow maps are complete by the time they are read
      if (once && !saved_once.insert(resource.get()).second)
      {
         trace << "# " << name << " was saved before\n";
         return;
      }
      const UINT pixel_size = UINT(PixelSize(desc.Format));
      if (pixel_size == 0) return; // Compressed
      D3D11_TEXTURE2D_DESC staging_desc = desc;
      staging_desc.MipLevels = staging_desc.ArraySize = 1;
      staging_desc.Usage = D3D11_USAGE_STAGING;
      staging_desc.BindFlags = 0;
      staging_desc.MiscFlags = 0;
      staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      com_ptr<ID3D11Texture2D> staging;
      if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, &staging))) return;
      context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, resource.get(), 0, nullptr);
      D3D11_SHADER_RESOURCE_VIEW_DESC view_desc;
      srv->GetDesc(&view_desc);
      saved.push_back({ name + "_" + std::to_string(desc.Width) + "x" + std::to_string(desc.Height) + "_f" + std::to_string(view_desc.Format) + ".raw", com_ptr<ID3D11Resource>(staging.get()), desc.Width, desc.Height, pixel_size });
   }

   inline void SaveBuffer(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Buffer* buffer, const std::string& name)
   {
      D3D11_BUFFER_DESC desc;
      buffer->GetDesc(&desc);
      const D3D11_BUFFER_DESC staging_desc = { desc.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
      com_ptr<ID3D11Buffer> staging;
      if (FAILED(device->CreateBuffer(&staging_desc, nullptr, &staging))) return;
      context->CopyResource(staging.get(), buffer);
      saved.push_back({ name + ".cb", com_ptr<ID3D11Resource>(staging.get()), desc.ByteWidth, 1, 1 });
   }

   // One line per draw: targets, blending, depth and rasterizer state, and the sampler of each bound texture
   inline void Trace(ID3D11DeviceContext* context, uint32_t shader_hash, bool compute)
   {
      char text[160];
      std::snprintf(text, sizeof(text), "%u\t%s\t%08X\t", draw_index, compute ? "cs" : "ps", shader_hash);
      trace << text;
      if (compute) { trace << '\n'; return; }
      com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      com_ptr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
      for (auto& rtv : rtvs)
      {
         if (!rtv) continue;
         com_ptr<ID3D11Resource> resource;
         rtv->GetResource(&resource);
         D3D11_RENDER_TARGET_VIEW_DESC desc;
         rtv->GetDesc(&desc);
         std::snprintf(text, sizeof(text), "%p:f%d ", resource.get(), int(desc.Format));
         trace << text;
      }
      trace << '\t';
      com_ptr<ID3D11BlendState> blend;
      context->OMGetBlendState(&blend, nullptr, nullptr);
      D3D11_BLEND_DESC blend_desc = {};
      if (blend) blend->GetDesc(&blend_desc);
      trace << (blend ? BufferReport::DescribeBlend(blend_desc.RenderTarget[0]) : "-") << '\t' << (blend ? uint32_t(blend_desc.RenderTarget[0].RenderTargetWriteMask) : 15u) << '\t';
      com_ptr<ID3D11DepthStencilState> depth;
      context->OMGetDepthStencilState(&depth, nullptr);
      D3D11_DEPTH_STENCIL_DESC depth_desc = { TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS };
      if (depth) depth->GetDesc(&depth_desc);
      trace << (!dsv ? "none" : !depth_desc.DepthEnable ? "off" : depth_desc.DepthWriteMask ? "write" : "read") << ',' << int(depth_desc.DepthFunc) << '\t';
      com_ptr<ID3D11RasterizerState> raster;
      context->RSGetState(&raster);
      D3D11_RASTERIZER_DESC raster_desc = { D3D11_FILL_SOLID, D3D11_CULL_BACK };
      if (raster) raster->GetDesc(&raster_desc);
      trace << int(raster_desc.CullMode) << ',' << raster_desc.DepthBias << ',' << raster_desc.SlopeScaledDepthBias << '\t';
      com_ptr<ID3D11SamplerState> samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
      com_ptr<ID3D11ShaderResourceView> srvs[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
      context->PSGetSamplers(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT, &samplers[0]);
      context->PSGetShaderResources(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT, &srvs[0]);
      for (uint32_t i = 0; i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT; i++)
      {
         if (!samplers[i] || !srvs[i]) continue;
         D3D11_SAMPLER_DESC desc;
         samplers[i]->GetDesc(&desc);
         std::snprintf(text, sizeof(text), "s%u:filter%X,aniso%u,bias%g,max%g ", i, uint32_t(desc.Filter), desc.MaxAnisotropy, desc.MipLODBias, desc.MaxLOD);
         trace << text;
      }
      trace << '\n';
   }

   inline void OnPass(ID3D11Device* device, ID3D11DeviceContext* context, uint32_t shader_hash, bool compute)
   {
      if (root.empty()) return;
      const std::lock_guard lock(mutex);
      if (state != State::Recording) return;
      Trace(context, shader_hash, compute);
      draw_index++;
      if (compute) return;
      for (const Pass& pass : passes)
      {
         if (pass.shader_hash != shader_hash) continue;
         const uint32_t draw = draws[shader_hash]++;
         if (draw >= pass.max_draws) return;
         const std::string name = std::string(pass.name) + (draw ? "-" + std::to_string(draw) : "");
         com_ptr<ID3D11Buffer> buffers[2], vertex_buffer;
         context->PSGetConstantBuffers(0, 2, &buffers[0]);
         context->VSGetConstantBuffers(0, 1, &vertex_buffer);
         for (uint32_t i = 0; i < 2; i++)
            if (buffers[i]) SaveBuffer(device, context, buffers[i].get(), name + "_b" + std::to_string(i));
         if (vertex_buffer) SaveBuffer(device, context, vertex_buffer.get(), name + "_vs_b0");
         if (draw != 0) return;
         com_ptr<ID3D11ShaderResourceView> srvs[16];
         context->PSGetShaderResources(0, 16, &srvs[0]);
         for (uint32_t i = 0; i < 16; i++)
            if (srvs[i] && (pass.srv_mask & (1u << i))) SaveTexture(device, context, srvs[i].get(), name + "_t" + std::to_string(i), pass.shared_inputs);
         return;
      }
   }

   inline void Write(ID3D11DeviceContext* context)
   {
      const auto time = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
      tm local;
      localtime_s(&local, &time);
      char folder_name[32];
      std::strftime(folder_name, sizeof(folder_name), "%Y-%m-%d %H-%M-%S", &local);
      std::string fname = folder_name;
      if (!custom_tag.empty()) fname += "_" + custom_tag;
      const auto folder = root / fname;
      last_written_folder = folder.string();
      custom_tag.clear();
      std::error_code error;
      std::filesystem::create_directories(folder, error);
      size_t total = 0;
      for (const Saved& item : saved)
      {
         D3D11_MAPPED_SUBRESOURCE mapped;
         if (FAILED(context->Map(item.staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) continue;
         std::ofstream out(folder / item.name, std::ios::binary);
         const size_t row = size_t(item.width) * item.pixel_size;
         if (item.height > 1 && mapped.RowPitch == row) out.write(static_cast<const char*>(mapped.pData), row * item.height);
         else for (uint32_t y = 0; y < item.height; y++) out.write(static_cast<const char*>(mapped.pData) + size_t(y) * mapped.RowPitch, row);
         context->Unmap(item.staging.get(), 0);
         total += row * item.height;
      }
      std::ofstream(folder / "trace.tsv") << "draw\tstage\tshader\ttargets\tblend\twrite_mask\tdepth\tcull,bias,slope\tsamplers\n" << trace.str();
      if (extra_writer) extra_writer(folder);
      const std::string message = "Blue Reflection: frame snapshot saved, " + std::to_string(saved.size()) + " files, " + std::to_string(total >> 20) + " MB, " + std::to_string(draw_index) + " draws";
      reshade::log::message(reshade::log::level::info, message.c_str());
   }

   inline void OnPresent(ID3D11Device* device, uint32_t frame)
   {
      if (root.empty()) return;
      const std::lock_guard lock(mutex);
      const bool key_down = (GetAsyncKeyState(VK_SNAPSHOT) & 0x8000) != 0;
      const bool by_remote = remote_trigger;
      remote_trigger = false;
      const bool triggered = by_remote || (key_down && !key_was_down) || (test_frame >= 0 && frame >= uint32_t(test_frame));
      key_was_down = key_down;
      if (state == State::Idle && triggered)
      {
         test_frame = -1;
         DWORD process = 0;
         GetWindowThreadProcessId(GetForegroundWindow(), &process);
         std::error_code error;
         if (!by_remote && key_down && process != GetCurrentProcessId()) return;
         if (std::filesystem::space(root, error).available < (20ull << 30)) return;
         state = State::Recording;
      }
      else if (state == State::Recording)
      {
         state = State::Waiting;
         wait_frames = 3; // Let the GPU finish
      }
      else if (state == State::Waiting && --wait_frames == 0)
      {
         com_ptr<ID3D11DeviceContext> context;
         device->GetImmediateContext(&context);
         Write(context.get());
         saved.clear();
         saved_once.clear();
         draws.clear();
         trace.str("");
         draw_index = 0;
         state = State::Idle;
      }
   }
}

#endif // DEVELOPMENT
