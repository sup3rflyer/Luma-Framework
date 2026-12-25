#pragma once

#include "constant_watch.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

// Lightweight Debug, Photo Mode, and HUD Overlap Fix utilities:
//  - Hide HUD / GUI toggle (F10 hotkey or ImGui checkbox): skips post-composite UI/HUD draws (0xE2A52FDE, 0x9458C19A, 0x44DEA51B)
//    while preserving the scene, HDR, fullscreen transitions, final copy, and ReShade overlay.
//  - School Map HUD Overlap Fix: when a fullscreen translucent modal backdrop (e.g. School Map grid) and its own bottom-right
//    control prompt draw on top of the field exploration bottom-right control guide, suppresses ONLY the pre-backdrop bottom-right
//    exploration prompt (leaving the bottom-left location banner, backdrop, and all post-backdrop modal UI untouched).
//  - Diagnostic HUD Dump (DevIPC "dump_hud", development builds only): writes every post-composite HUD draw of the next complete frame to hud_dump.tsv.
namespace DebugTools
{
   inline bool hide_hud = false;
   inline bool fix_school_map_hud = true;
   inline bool f10_was_down = false;
   inline std::atomic<uint32_t> skipped_hud_draws = 0;
   inline std::atomic<uint32_t> skipped_overlap_hud_draws = 0;

#if DEVELOPMENT
   // Diagnostic HUD dump state (Present thread requests -> Record thread captures 1 complete frame -> flushes TSV)
   inline std::atomic<int> hud_dump_state = 0; // 0 = idle, 1 = requested, 2 = recording
   inline std::mutex hud_dump_mutex;
   inline std::filesystem::path hud_dump_path = L"H:\\scratch\\blue-reflection\\ipc\\hud_dump.tsv";
   inline std::string last_hud_dump_path;
   inline std::atomic<uint32_t> last_hud_dump_count = 0;
#endif

   constexpr uint32_t menu_blur_hash = 0x60CE6F46u; // ipushading (7x7 Gaussian frozen menu background blur)

   constexpr bool IsHudShader(uint32_t shader_hash)
   {
      return shader_hash == 0xE2A52FDEu || shader_hash == 0x9458C19Au || shader_hash == 0x44DEA51Bu;
   }

   struct CleanSceneState
   {
      ID3D11Device* owner_device = nullptr;
      com_ptr<ID3D11Texture2D> tex;
      com_ptr<ID3D11ShaderResourceView> srv;
      UINT width = 0;
      UINT height = 0;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      uint64_t captured_frame = 0;
      const ID3D11Resource* source = nullptr; // The image that this is a copy of, only to compare
      bool captured_this_frame = false;
      bool valid = false;

      void Reset()
      {
         if (owner_device && tex)
            HDROutput::ReleaseSidecar(owner_device, tex.get());
         srv.reset();
         tex.reset();
         owner_device = nullptr;
         width = height = 0;
         format = DXGI_FORMAT_UNKNOWN;
         captured_frame = 0;
         captured_this_frame = false;
         valid = false;
      }
   };

   // Heap-allocated so CRT atexit never releases D3D11 COM pointers after driver teardown;
   // call OnDestroyDevice(device) during normal device destruction to release COM refs cleanly.
   inline CleanSceneState& CleanScene()
   {
      static CleanSceneState* s = new CleanSceneState();
      return *s;
   }

   inline uint64_t composite_frame = 0;
   inline bool backdrop_restored_this_frame = false;

   inline void OnCompositeDrawn()
   {
      composite_frame++;
   }

   inline void OnDestroyDevice(ID3D11Device* device)
   {
      auto& cs = CleanScene();
      if (!device || cs.owner_device == device)
         cs.Reset();
   }

   inline void CaptureCleanSceneBeforeHud(ID3D11Device* device, ID3D11DeviceContext* ctx)
   {
      auto& cs = CleanScene();
      if (!device || !ctx || cs.captured_this_frame) return;

      com_ptr<ID3D11RenderTargetView> rtv0;
      ctx->OMGetRenderTargets(1, &rtv0, nullptr);
      if (!rtv0) return;

      com_ptr<ID3D11Resource> res;
      rtv0->GetResource(&res);
      if (!res) return;

      com_ptr<ID3D11Texture2D> src_tex;
      if (FAILED(res->QueryInterface(&src_tex)) || !src_tex) return;

      D3D11_TEXTURE2D_DESC desc = {};
      src_tex->GetDesc(&desc);
      if (desc.Width < 640u || desc.Height < 360u || desc.SampleDesc.Count != 1u) return;

      if (cs.owner_device != device || !cs.tex || !cs.srv ||
          cs.width != desc.Width || cs.height != desc.Height || cs.format != desc.Format)
      {
         cs.Reset();
         D3D11_TEXTURE2D_DESC dst_desc = {};
         dst_desc.Width = desc.Width;
         dst_desc.Height = desc.Height;
         dst_desc.MipLevels = 1;
         dst_desc.ArraySize = 1;
         dst_desc.Format = desc.Format;
         dst_desc.SampleDesc.Count = 1;
         dst_desc.Usage = D3D11_USAGE_DEFAULT;
         dst_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

         com_ptr<ID3D11Texture2D> new_tex;
         if (FAILED(device->CreateTexture2D(&dst_desc, nullptr, &new_tex)) || !new_tex) return;

         D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
         srv_desc.Format = (desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) ? DXGI_FORMAT_B8G8R8A8_UNORM
            : (desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) ? DXGI_FORMAT_R8G8B8A8_UNORM
            : (desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) ? DXGI_FORMAT_R16G16B16A16_FLOAT
            : desc.Format;
         srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         srv_desc.Texture2D.MipLevels = 1;
         com_ptr<ID3D11ShaderResourceView> new_srv;
         if (FAILED(device->CreateShaderResourceView(new_tex.get(), &srv_desc, &new_srv)) || !new_srv) return;

         cs.owner_device = device;
         cs.tex = std::move(new_tex);
         cs.srv = std::move(new_srv);
         cs.width = desc.Width;
         cs.height = desc.Height;
         cs.format = desc.Format;
      }

      ctx->CopyResource(cs.tex.get(), src_tex.get());
      HDROutput::CopySidecar(device, ctx, src_tex.get(), cs.tex.get(), true);
      cs.captured_frame = composite_frame;
      cs.source = res.get();
      cs.captured_this_frame = true;
      cs.valid = true;
   }

   // Replaces the game's frozen menu background snapshot (which has exploration HUD baked in) with our clean
   // HUD-free 3D scene right before ipushading (0x60CE6F46) blurs it for the School Map / Pause Menu / FreeSpace.
   struct MenuBackdropScope
   {
      ID3D11DeviceContext* context = nullptr;
      com_ptr<ID3D11ShaderResourceView> saved_srv0;

      MenuBackdropScope(ID3D11Device* device, ID3D11DeviceContext* ctx, uint32_t shader_hash, bool after_composite)
      {
         if (!fix_school_map_hud || after_composite || shader_hash != menu_blur_hash) return;
         auto& cs = CleanScene();
         if (!device || !ctx || !cs.valid || cs.captured_frame != composite_frame || cs.owner_device != device || !cs.tex || !cs.srv) return;

         // Verify bound PS t0 matches clean_scene width/height/format before swapping t0 or restoring RT0
         com_ptr<ID3D11ShaderResourceView> cur_srv0;
         ctx->PSGetShaderResources(0, 1, &cur_srv0);
         if (!cur_srv0) return;

         bool srv0_matches = false;
         {
            com_ptr<ID3D11Resource> srv_res;
            cur_srv0->GetResource(&srv_res);
            com_ptr<ID3D11Texture2D> srv_tex;
            if (srv_res && SUCCEEDED(srv_res->QueryInterface(&srv_tex)) && srv_tex)
            {
               D3D11_TEXTURE2D_DESC sdesc = {};
               srv_tex->GetDesc(&sdesc);
               srv0_matches = (sdesc.Width == cs.width && sdesc.Height == cs.height &&
                               sdesc.Format == cs.format && sdesc.SampleDesc.Count == 1u);
            }
         }
         if (!srv0_matches) return;

         // Overwrite RT0 once per frame (which draw 0 blitted with the dirty HUD-baked snapshot) if format & size match
         if (!backdrop_restored_this_frame)
         {
            com_ptr<ID3D11RenderTargetView> rtv0;
            ctx->OMGetRenderTargets(1, &rtv0, nullptr);
            if (rtv0)
            {
               com_ptr<ID3D11Resource> res;
               rtv0->GetResource(&res);
               com_ptr<ID3D11Texture2D> rt_tex;
               if (res && SUCCEEDED(res->QueryInterface(&rt_tex)) && rt_tex)
               {
                  D3D11_TEXTURE2D_DESC rdesc = {};
                  rt_tex->GetDesc(&rdesc);
                  if (rdesc.Width == cs.width && rdesc.Height == cs.height &&
                      rdesc.Format == cs.format && rdesc.SampleDesc.Count == 1u)
                  {
                     ctx->CopyResource(rt_tex.get(), cs.tex.get());
                     HDROutput::CopySidecar(device, ctx, cs.tex.get(), rt_tex.get(), true);
                     backdrop_restored_this_frame = true;
                  }
               }
            }
         }

         // Keep the clean-scene HDR sidecar alive while the frozen menu stays open so PropagateFullscreen succeeds
         HDROutput::TouchSidecar(device, cs.tex.get());
         // Bind our clean HUD-free scene to PS t0 so ipushading's 7x7 Gaussian blur also reads the clean scene
         saved_srv0 = std::move(cur_srv0);
         ID3D11ShaderResourceView* clean_srv = cs.srv.get();
         ctx->PSSetShaderResources(0, 1, &clean_srv);
         context = ctx;
         skipped_overlap_hud_draws.fetch_add(1, std::memory_order_relaxed);
      }

      ~MenuBackdropScope()
      {
         if (context)
         {
            ID3D11ShaderResourceView* orig = saved_srv0.get();
            context->PSSetShaderResources(0, 1, &orig);
         }
      }
   };

#if DEVELOPMENT
   struct HudDrawInfo
   {
      bool has_bbox = false;
      bool blend_enable = false;
      UINT tex_w = 0, tex_h = 0;
      float x0 = 0.f, y0 = 0.f, x1 = 0.f, y1 = 0.f;
      float cx = 0.f, cy = 0.f;
      float ndc_w = 0.f, ndc_h = 0.f;
      float screen_coverage = 0.f;
      float alpha = 1.f;
      const char* src = "none";
   };

   struct HudDumpRow
   {
      uint32_t idx = 0;
      uint32_t ps_hash = 0;
      uint32_t vs_hash = 0;
      uint32_t vertex_count = 0;
      uint32_t index_count = 0;
      HudDrawInfo info = {};
      const char* flags = "";
      bool skipped = false;
   };
#endif

   struct HudFrameState
   {
      uint32_t draw_index = 0;
      bool seen_pre_br_prompt = false;
      bool seen_backdrop = false;
      uint32_t backdrop_draw_index = 0;
      bool seen_post_br_prompt = false;

      // 1-frame hysteresis carried over from previous completed frame
      bool prev_frame_overlap = false;
      uint32_t prev_backdrop_draw_index = 0;

#if DEVELOPMENT
      std::vector<HudDumpRow> dump_rows;
#endif
   };
   inline HudFrameState frame_state;

#if DEVELOPMENT
   inline bool RequestHudDump(const std::filesystem::path& output_path = {})
   {
      if (hud_dump_state.load(std::memory_order_acquire) != 0) return false;
      {
         const std::lock_guard lock(hud_dump_mutex);
         hud_dump_path = output_path.empty() ? std::filesystem::path(L"H:\\scratch\\blue-reflection\\ipc\\hud_dump.tsv") : output_path;
      }
      hud_dump_state.store(1, std::memory_order_release);
      return true;
   }

   inline bool IsHudDumpPending()
   {
      return hud_dump_state.load(std::memory_order_acquire) != 0;
   }

   inline std::string GetLastHudDumpPath()
   {
      const std::lock_guard lock(hud_dump_mutex);
      return last_hud_dump_path;
   }

   inline void FlushHudDump(const std::vector<HudDumpRow>& rows)
   {
      std::filesystem::path dst;
      {
         const std::lock_guard lock(hud_dump_mutex);
         dst = hud_dump_path;
      }
      if (dst.empty()) return;

      std::error_code ec;
      std::filesystem::create_directories(dst.parent_path(), ec);
      const auto tmp = dst.parent_path() / (dst.filename().string() + ".tmp");

      std::ostringstream oss;
      oss << "idx\tps_hash\tvs_hash\tt0_w\tt0_h\tblend_en\tvcount\ticount\tndc_x0\tndc_y0\tndc_x1\tndc_y1\tcx\tcy\tcov\talpha\tsrc\tflags\tskipped\n";
      oss << std::fixed << std::setprecision(4);
      for (const HudDumpRow& r : rows)
      {
         oss << r.idx << '\t'
             << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << r.ps_hash << '\t'
             << "0x" << std::setw(8) << std::setfill('0') << r.vs_hash << std::dec << std::setfill(' ') << '\t'
             << r.info.tex_w << '\t' << r.info.tex_h << '\t'
             << (r.info.blend_enable ? 1 : 0) << '\t'
             << r.vertex_count << '\t' << r.index_count << '\t'
             << r.info.x0 << '\t' << r.info.y0 << '\t' << r.info.x1 << '\t' << r.info.y1 << '\t'
             << r.info.cx << '\t' << r.info.cy << '\t'
             << r.info.screen_coverage << '\t'
             << r.info.alpha << '\t'
             << r.info.src << '\t'
             << r.flags << '\t'
             << (r.skipped ? 1 : 0) << '\n';
      }

      const std::string content = oss.str();
      {
         std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
         if (!out) return;
         out.write(content.data(), content.size());
      }
      MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);

      {
         const std::lock_guard lock(hud_dump_mutex);
         last_hud_dump_path = dst.string();
      }
      last_hud_dump_count.store(uint32_t(rows.size()), std::memory_order_release);
   }

   inline bool ProjectLayoutPoint(const float* mW2P, const float* mL2W, float lx, float ly, float lz, float& out_x, float& out_y)
   {
      // Exact match to layout vs_5_0 (all 32 variants):
      // cb0[2..5] = row_major float4x4 mW2P (offset 32), cb0[6..8] = float4 mL2W[3] (offset 96)
      const float wx = mL2W[0] * lx + mL2W[1] * ly + mL2W[2] * lz + mL2W[3];
      const float wy = mL2W[4] * lx + mL2W[5] * ly + mL2W[6] * lz + mL2W[7];
      const float wz = mL2W[8] * lx + mL2W[9] * ly + mL2W[10] * lz + mL2W[11];
      const float cx = wx * mW2P[0] + wy * mW2P[4] + wz * mW2P[8] + mW2P[12];
      const float cy = wx * mW2P[1] + wy * mW2P[5] + wz * mW2P[9] + mW2P[13];
      const float cw = wx * mW2P[3] + wy * mW2P[7] + wz * mW2P[11] + mW2P[15];
      if (!std::isfinite(cw) || std::fabs(cw) < 1e-6f) return false;
      out_x = cx / cw;
      out_y = cy / cw;
      return std::isfinite(out_x) && std::isfinite(out_y);
   }

   inline void QueryT0Dimensions(ID3D11DeviceContext* ctx, UINT& out_w, UINT& out_h)
   {
      out_w = out_h = 0;
      com_ptr<ID3D11ShaderResourceView> srv0;
      ctx->PSGetShaderResources(0, 1, &srv0);
      if (!srv0) return;
      com_ptr<ID3D11Resource> res;
      srv0->GetResource(&res);
      if (!res) return;
      com_ptr<ID3D11Texture2D> tex;
      if (FAILED(res->QueryInterface(&tex))) return;
      D3D11_TEXTURE2D_DESC desc = {};
      tex->GetDesc(&desc);
      out_w = desc.Width;
      out_h = desc.Height;
   }

   inline HudDrawInfo InspectHudDraw(ID3D11DeviceContext* ctx, uint32_t shader_hash, uint32_t vertex_count, uint32_t index_count, uint32_t first_vertex, bool indexed, bool dumping)
   {
      HudDrawInfo info = {};
      if (!ctx) return info;

      com_ptr<ID3D11BlendState> blend;
      FLOAT blend_factor[4];
      UINT sample_mask = 0xFFFFFFFFu;
      ctx->OMGetBlendState(&blend, blend_factor, &sample_mask);
      if (blend)
      {
         D3D11_BLEND_DESC bdesc = {};
         blend->GetDesc(&bdesc);
         info.blend_enable = bdesc.RenderTarget[0].BlendEnable != FALSE;
      }

      if (dumping) QueryT0Dimensions(ctx, info.tex_w, info.tex_h);

      com_ptr<ID3D11Buffer> vs_cb0;
      ctx->VSGetConstantBuffers(0, 1, &vs_cb0);
      float cb[36] = {}; // cDiff (0..3), cAmb (4..7), mW2P (8..23, offset 32), mL2W[3] (24..35, offset 96)
      if (!vs_cb0 || !ConstantWatch::Get(vs_cb0.get(), sizeof(cb), cb)) return info;

      info.alpha = cb[3] * cb[7];
      const float* const mW2P = cb + 8;
      const float* const mL2W = cb + 24;

      float ox = 0.f, oy = 0.f, px = 0.f, py = 0.f, qx = 0.f, qy = 0.f;
      if (!ProjectLayoutPoint(mW2P, mL2W, 0.f, 0.f, 0.f, ox, oy)) return info;
      if (!ProjectLayoutPoint(mW2P, mL2W, 1.f, 0.f, 0.f, px, py)) return info;
      if (!ProjectLayoutPoint(mW2P, mL2W, 0.f, 1.f, 0.f, qx, qy)) return info;

      const float ux = px - ox, uy = py - oy;
      const float vx = qx - ox, vy = qy - oy;
      const float span_x = std::fabs(ux) + std::fabs(vx);
      const float span_y = std::fabs(uy) + std::fabs(vy);

      // When local units are pixel-scale (or dumping), check if the bound dynamic VB is in ConstantWatch for exact quad corners
      bool got_vb_bounds = false;
      if (dumping || (span_x < 0.05f && span_y < 0.05f))
      {
         com_ptr<ID3D11Buffer> vb0;
         UINT stride = 0, vb_offset = 0;
         ctx->IAGetVertexBuffers(0, 1, &vb0, &stride, &vb_offset);
         if (vb0 && stride >= 12 && stride <= 128)
         {
            D3D11_BUFFER_DESC vdesc = {};
            vb0->GetDesc(&vdesc);
            const bool safe_indexed = !indexed || (first_vertex == 0 && vdesc.ByteWidth <= 8u * stride);
            if (safe_indexed && vdesc.Usage == D3D11_USAGE_DYNAMIC && vdesc.ByteWidth <= ConstantWatch::size && vdesc.ByteWidth >= vb_offset + 12u)
            {
               alignas(16) std::byte vb_data[ConstantWatch::size];
               if (ConstantWatch::Get(vb0.get(), vdesc.ByteWidth, vb_data))
               {
                  const UINT base_byte = vb_offset + (indexed ? 0u : first_vertex * stride);
                  if (base_byte + 12u <= vdesc.ByteWidth)
                  {
                     const UINT avail_verts = (vdesc.ByteWidth - base_byte) / stride;
                     const UINT want_verts = vertex_count > 0 ? vertex_count : (index_count > 0 ? index_count : avail_verts);
                     const UINT nverts = (std::min)({ avail_verts, want_verts, 64u });
                     float min_x = 1e9f, min_y = 1e9f, max_x = -1e9f, max_y = -1e9f;
                     UINT projected = 0;
                     for (UINT i = 0; i < nverts; i++)
                     {
                        float pos[3];
                        std::memcpy(pos, vb_data + base_byte + i * stride, sizeof(pos));
                        float nx = 0.f, ny = 0.f;
                        if (ProjectLayoutPoint(mW2P, mL2W, pos[0], pos[1], pos[2], nx, ny))
                        {
                           min_x = (std::min)(min_x, nx);
                           min_y = (std::min)(min_y, ny);
                           max_x = (std::max)(max_x, nx);
                           max_y = (std::max)(max_y, ny);
                           projected++;
                        }
                     }
                     if (projected >= 3)
                     {
                        info.x0 = min_x;
                        info.y0 = min_y;
                        info.x1 = max_x;
                        info.y1 = max_y;
                        info.src = "vb";
                        got_vb_bounds = true;
                     }
                  }
               }
            }
         }
      }

      if (!got_vb_bounds)
      {
         if (span_x >= 0.02f || span_y >= 0.02f)
         {
            // Unit-quad mL2W scaling: check whether local quad is centered [-0.5, 0.5] or corner-anchored [0, 1]
            const float cx0 = ox - 0.5f * span_x, cx1 = ox + 0.5f * span_x;
            const float cy0 = oy - 0.5f * span_y, cy1 = oy + 0.5f * span_y;
            const float ax0 = (std::min)({ ox, ox + ux, ox + vx, ox + ux + vx });
            const float ax1 = (std::max)({ ox, ox + ux, ox + vx, ox + ux + vx });
            const float ay0 = (std::min)({ oy, oy + uy, oy + vy, oy + uy + vy });
            const float ay1 = (std::max)({ oy, oy + uy, oy + vy, oy + uy + vy });
            const auto out_of_ndc = [](float a, float b)
            {
               return (std::max)(0.f, -1.05f - a) + (std::max)(0.f, b - 1.05f);
            };
            const float c_err = out_of_ndc(cx0, cx1) + out_of_ndc(cy0, cy1);
            const float a_err = out_of_ndc(ax0, ax1) + out_of_ndc(ay0, ay1);
            if (a_err + 0.05f < c_err)
            {
               info.x0 = ax0; info.y0 = ay0; info.x1 = ax1; info.y1 = ay1;
            }
            else
            {
               info.x0 = cx0; info.y0 = cy0; info.x1 = cx1; info.y1 = cy1;
            }
            info.src = "cb";
         }
         else
         {
            // Pixel-scale local space with unscaled mL2W: origin (ox, oy) is exact widget anchor
            info.x0 = info.x1 = ox;
            info.y0 = info.y1 = oy;
            info.src = "cb_pt";
            if (!dumping && shader_hash != 0x9458C19Au) QueryT0Dimensions(ctx, info.tex_w, info.tex_h);
            // Only expand from texture dimensions for clear fullscreen non-square backdrops anchored at center or top-left
            if (info.tex_w >= 960u && info.tex_h >= 540u && info.tex_w != info.tex_h)
            {
               const float ew = float(info.tex_w) * span_x;
               const float eh = float(info.tex_h) * span_y;
               if (std::fabs(ox) < 0.15f && std::fabs(oy) < 0.15f)
               {
                  info.x0 = ox - 0.5f * ew; info.x1 = ox + 0.5f * ew;
                  info.y0 = oy - 0.5f * eh; info.y1 = oy + 0.5f * eh;
                  info.src = "cb_tex";
               }
               else if (ox < -0.85f && oy > 0.85f)
               {
                  info.x0 = ox; info.x1 = ox + ew;
                  info.y0 = oy - eh; info.y1 = oy;
                  info.src = "cb_tex";
               }
            }
         }
      }

      info.has_bbox = true;
      info.cx = 0.5f * (info.x0 + info.x1);
      info.cy = 0.5f * (info.y0 + info.y1);
      info.ndc_w = info.x1 - info.x0;
      info.ndc_h = info.y1 - info.y0;
      const float ix = (std::max)(0.f, (std::min)(info.x1, 1.f) - (std::max)(info.x0, -1.f));
      const float iy = (std::max)(0.f, (std::min)(info.y1, 1.f) - (std::max)(info.y0, -1.f));
      info.screen_coverage = (ix * iy) * 0.25f;
      return info;
   }
#endif // DEVELOPMENT

   inline void PollHotkeys()
   {
      const bool down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
      if (down && !f10_was_down)
         hide_hud = !hide_hud;
      f10_was_down = down;
   }

   inline void ResetFrameOnRecordThread()
   {
      CleanScene().captured_this_frame = false;
      backdrop_restored_this_frame = false;
      frame_state.draw_index = 0;
      frame_state.seen_pre_br_prompt = false;
      frame_state.seen_backdrop = false;
      frame_state.backdrop_draw_index = 0;
      frame_state.seen_post_br_prompt = false;

#if DEVELOPMENT
      const int dump_st = hud_dump_state.load(std::memory_order_acquire);
      if (dump_st == 2)
      {
         FlushHudDump(frame_state.dump_rows);
         frame_state.dump_rows.clear();
         hud_dump_state.store(0, std::memory_order_release);
      }
      else if (dump_st == 1)
      {
         frame_state.dump_rows.clear();
         hud_dump_state.store(2, std::memory_order_release);
      }
#endif
   }

   inline void OnEndOfFrame()
   {
      ResetFrameOnRecordThread();
   }

   inline bool ShouldSkipHud(ID3D11Device* device, ID3D11DeviceContext* ctx, uint32_t shader_hash, bool after_composite, uint32_t vs_hash = 0, uint32_t vertex_count = 0, uint32_t index_count = 0, uint32_t first_vertex = 0, bool indexed = false)
   {
      if (!after_composite || !IsHudShader(shader_hash)) return false;

      // Capture the clean, HUD-free 3D render target right before the first HUD draw of each 3D frame.
      // Frozen-scene menus (School Map, Pause Menu, FreeSpace) use this clean scene as their backdrop
      // so exploration bottom-right control prompts never bake in and overlap the menu's own prompts.
      if (frame_state.draw_index == 0u && (fix_school_map_hud || FrameGeneration::IsGenerating()))
      {
         CaptureCleanSceneBeforeHud(device, ctx);
      }

      [[maybe_unused]] const uint32_t cur_idx = frame_state.draw_index++;
#if DEVELOPMENT
      if (hud_dump_state.load(std::memory_order_relaxed) == 2)
      {
         const HudDrawInfo info = InspectHudDraw(ctx, shader_hash, vertex_count, index_count, first_vertex, indexed, true);
         frame_state.dump_rows.push_back({ cur_idx, shader_hash, vs_hash, vertex_count, index_count, info, hide_hud ? "SKIP_HIDE" : "", hide_hud });
      }
#endif
      if (!hide_hud) return false;
      skipped_hud_draws++;
      return true;
   }

   // Backward-compatible 2-arg overload
   inline bool ShouldSkipHud(uint32_t shader_hash, bool after_composite)
   {
      return ShouldSkipHud(nullptr, nullptr, shader_hash, after_composite);
   }
}
