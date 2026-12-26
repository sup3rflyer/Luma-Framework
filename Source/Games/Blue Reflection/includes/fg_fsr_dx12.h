#pragma once

#include "fg_camera.h"

#if ENABLE_FSR4 && ENABLE_D3D12_INTEROP

#include "../../../Core/interop/D3D12Interop.h"
#include "../../../Core/utils/system.h"
#include "ffx_api/ffx_api.h"
// Avoid struct name clash with legacy FSR 3 SDK's ffx_interface.h ("FfxFrameGenerationConfig")
#define FfxFrameGenerationConfig FfxApiFrameGenerationConfig
#include "ffx_api/ffx_framegeneration.h"
#undef FfxFrameGenerationConfig
#include "ffx_api/dx12/ffx_api_dx12.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <filesystem>
#include <format>
#include <string>

namespace FrameGeneration
{
   // AMD FidelityFX SDK 2.4 DX12 Frame Generation (texture-to-texture, no swapchain takeover).
   // Runs FSR 4.0.2 ML FG natively on AMD RDNA 4 GPUs and FSR 3.1.6 on all other DX12 GPUs,
   // directly in scRGB FP16 HDR or RGBA8 SDR.
   class FsrDx12Backend
   {
   public:
      static constexpr const wchar_t* kLoaderDll = L"amd_fidelityfx_loader_dx12.dll";
      static constexpr const wchar_t* kFgDll = L"amd_fidelityfx_framegeneration_dx12.dll";

      static std::filesystem::path GetAddonDir()
      {
         HMODULE mod = nullptr;
         GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetAddonDir), &mod);
         return System::GetModulePath(mod).parent_path();
      }

      static bool Probe()
      {
         const std::filesystem::path dir = GetAddonDir();
         std::error_code ec;
         return std::filesystem::exists(dir / kLoaderDll, ec) && std::filesystem::exists(dir / kFgDll, ec);
      }

      GenStatus Generate(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIAdapter* adapter,
         ID3D11Texture2D* color_in, ID3D11Resource* depth_in, ID3D11Resource* mv_in, ID3D11Texture2D* output_out,
         uint32_t width, uint32_t height, uint32_t render_w, uint32_t render_h, DXGI_FORMAT format,
         float jitter_x, float jitter_y, float frame_ms, float white_nits, const CameraFrame& cam, uint64_t frame_id, bool reset)
      {
         if (!EnsureInitialized(device, adapter)) return GenStatus::Failed;
         if (!EnsureContext(width, height, render_w, render_h, format)) return GenStatus::Failed;

         if (!D3D12Interop::UpdateSharedTexture(interop_, tex_color_, width, height, format, false)
            || !D3D12Interop::UpdateSharedTexture(interop_, tex_depth_, render_w, render_h, DXGI_FORMAT_R32_FLOAT, false)
            || !D3D12Interop::UpdateSharedTexture(interop_, tex_mv_, render_w, render_h, DXGI_FORMAT_R16G16_FLOAT, false)
            || !D3D12Interop::UpdateSharedTexture(interop_, tex_output_, width, height, format, false))
            return GenStatus::Failed;

         context->CopyResource(tex_color_.resource_11.Get(), color_in);
         context->CopyResource(tex_depth_.resource_11.Get(), depth_in);
         context->CopyResource(tex_mv_.resource_11.Get(), mv_in);

         ID3D12GraphicsCommandList* const list = D3D12Interop::BeginCommandList(interop_, context);
         if (!list) return GenStatus::Failed;

         D3D12_RESOURCE_BARRIER barriers[4] = {};
         ID3D12Resource* const resources[4] = {
            tex_color_.resource_12.Get(), tex_depth_.resource_12.Get(),
            tex_mv_.resource_12.Get(), tex_output_.resource_12.Get()
         };
         for (int i = 0; i < 4; i++)
         {
            barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[i].Transition = { resources[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
               D3D12_RESOURCE_STATE_COMMON,
               i < 3 ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST };
         }
         list->ResourceBarrier(4, barriers);

         const FfxApiRect2D rect = { 0, 0, int32_t(width), int32_t(height) };
         constexpr uint32_t dispatch_flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;

         // Must be called every frame when operating without a swapchain, otherwise FFX silently outputs a copy of presentColor
         ffxConfigureDescFrameGeneration cfg = {};
         cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
         cfg.swapChain = nullptr;
         cfg.frameGenerationEnabled = true;
         cfg.flags = dispatch_flags;
         cfg.generationRect = rect;
         cfg.frameID = frame_id;
         const ffxReturnCode_t rc_cfg = ffx_configure_(&ffx_ctx_, &cfg.header);

         ffxDispatchDescFrameGenerationPrepareV2 prep = {};
         prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
         prep.frameID = frame_id;
         prep.flags = dispatch_flags;
         prep.commandList = list;
         prep.renderSize = { render_w, render_h };
         prep.jitterOffset = { jitter_x, jitter_y };
         prep.motionVectorScale = { 1.f, 1.f };
         prep.frameTimeDelta = frame_ms;
         prep.reset = reset;
         prep.cameraNear = cam.near_m;
         prep.cameraFar = cam.far_m;
         prep.cameraFovAngleVertical = cam.fov;
         prep.viewSpaceToMetersFactor = 1.f; // cam.near_m / far_m / pos are already in meters
         prep.depth = ffxApiGetResourceDX12(tex_depth_.resource_12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
         prep.motionVectors = ffxApiGetResourceDX12(tex_mv_.resource_12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
         for (int i = 0; i < 3; i++)
         {
            prep.cameraPosition[i] = cam.pos[i];
            prep.cameraUp[i] = cam.up[i];
            prep.cameraRight[i] = cam.right[i];
            prep.cameraForward[i] = cam.fwd[i];
         }
         const ffxReturnCode_t rc_prep = ffx_dispatch_(&ffx_ctx_, &prep.header);

         ffxDispatchDescFrameGeneration gen = {};
         gen.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
         gen.commandList = list;
         gen.presentColor = ffxApiGetResourceDX12(tex_color_.resource_12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
         gen.outputs[0] = ffxApiGetResourceDX12(private_output_.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
         gen.numGeneratedFrames = 1;
         gen.reset = reset;
         gen.backbufferTransferFunction = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
         gen.minMaxLuminance[0] = 0.f;
         gen.minMaxLuminance[1] = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? (std::max)(white_nits, 200.f) : 200.f;
         gen.generationRect = rect;
         gen.frameID = frame_id;
         const ffxReturnCode_t rc_gen = ffx_dispatch_(&ffx_ctx_, &gen.header);

         // Copy private D3D12 output into shared texture (avoids simultaneous-access UAV hazard under GPU validation)
         D3D12_RESOURCE_BARRIER copy_bar = {};
         copy_bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         copy_bar.Transition = { private_output_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
         list->ResourceBarrier(1, &copy_bar);
         list->CopyResource(tex_output_.resource_12.Get(), private_output_.Get());
         std::swap(copy_bar.Transition.StateBefore, copy_bar.Transition.StateAfter);
         list->ResourceBarrier(1, &copy_bar);

         for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
         list->ResourceBarrier(4, barriers);

         if (!D3D12Interop::ExecuteCommandList(interop_, context)) return GenStatus::Failed;
         if (rc_cfg != FFX_API_RETURN_OK || rc_prep != FFX_API_RETURN_OK || rc_gen != FFX_API_RETURN_OK)
         {
            if (logged_errors_++ < 5)
               reshade::log::message(reshade::log::level::error, std::format("Blue Reflection: FSR DX12 FG failed (cfg={}, prep={}, gen={})", rc_cfg, rc_prep, rc_gen).c_str());
            return GenStatus::Failed;
         }
         if (reset) return GenStatus::Skipped;
         context->CopyResource(output_out, tex_output_.resource_11.Get());
         return GenStatus::Generated;
      }

      void Release()
      {
         if (interop_.device_12)
         {
            if (!D3D12Interop::WaitForIdle(interop_))
            {
               ffx_ctx_ = nullptr;
               private_output_.Reset();
               interop_ = {};
               return;
            }
            DestroyContext();
            tex_color_ = {};
            tex_depth_ = {};
            tex_mv_ = {};
            tex_output_ = {};
            D3D12Interop::Deinit(interop_);
         }
         // Never FreeLibrary amd_fidelityfx_loader_dx12.dll / amd_fidelityfx_framegeneration_dx12.dll:
         // the loader caches internal provider pointers across the process lifetime (same as Core FSR 4).
         logged_errors_ = 0;
      }

      const char* ProviderName() const { return provider_name_.empty() ? "FSR DX12" : provider_name_.c_str(); }

   private:
      bool LoadDlls()
      {
         if (ffx_create_) return true;
         const std::filesystem::path dir = GetAddonDir();
         if (!fg_mod_) fg_mod_ = LoadLibraryExW((dir / kFgDll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
         if (!loader_mod_ && fg_mod_) loader_mod_ = LoadLibraryExW((dir / kLoaderDll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
         if (!loader_mod_) return false;
         ffx_create_ = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(loader_mod_, "ffxCreateContext"));
         ffx_destroy_ = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(loader_mod_, "ffxDestroyContext"));
         ffx_configure_ = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(loader_mod_, "ffxConfigure"));
         ffx_query_ = reinterpret_cast<PfnFfxQuery>(GetProcAddress(loader_mod_, "ffxQuery"));
         ffx_dispatch_ = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(loader_mod_, "ffxDispatch"));
         if (!ffx_create_ || !ffx_destroy_ || !ffx_configure_ || !ffx_query_ || !ffx_dispatch_)
         {
            ffx_create_ = nullptr;
            return false;
         }
         return true;
      }

      bool EnsureInitialized(ID3D11Device* device, IDXGIAdapter* adapter)
      {
         if (interop_.device_12 && interop_.device_11.Get() == device && ffx_create_) return true;
         Release();
         if (!LoadDlls()) return false;
         if (!D3D12Interop::Init(interop_, device, adapter))
         {
            Release();
            return false;
         }
         return true;
      }

      void DestroyContext()
      {
         if (ffx_ctx_ && ffx_destroy_) ffx_destroy_(&ffx_ctx_, nullptr);
         ffx_ctx_ = nullptr;
         private_output_.Reset();
         width_ = height_ = render_w_ = render_h_ = 0;
         format_ = DXGI_FORMAT_UNKNOWN;
      }

      bool EnsureContext(uint32_t width, uint32_t height, uint32_t render_w, uint32_t render_h, DXGI_FORMAT format)
      {
         if (ffx_ctx_ && private_output_ && width_ == width && height_ == height && render_w_ == render_w && render_h_ == render_h && format_ == format)
            return true;
         if (!D3D12Interop::WaitForIdle(interop_)) return false;
         DestroyContext();

         D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
         D3D12_RESOURCE_DESC pd = {};
         pd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
         pd.Width = width;
         pd.Height = height;
         pd.DepthOrArraySize = 1;
         pd.MipLevels = 1;
         pd.Format = format;
         pd.SampleDesc.Count = 1;
         pd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
         if (FAILED(interop_.device_12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&private_output_))))
            return false;

         ffxCreateContextDescFrameGenerationVersion ver = {};
         ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
         ver.version = FFX_FRAMEGENERATION_VERSION;

         ffxCreateBackendDX12Desc be = {};
         be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
         be.device = interop_.device_12.Get();
         be.header.pNext = &ver.header;

         ffxCreateContextDescFrameGeneration desc = {};
         desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
         desc.header.pNext = &be.header;
         desc.displaySize = { width, height };
         desc.maxRenderSize = { render_w, render_h };
         desc.backBufferFormat = ffxApiGetSurfaceFormatDX12(format);
         desc.flags = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0;

         const ffxReturnCode_t rc = ffx_create_(&ffx_ctx_, &desc.header, nullptr);
         if (rc != FFX_API_RETURN_OK || !ffx_ctx_)
         {
            reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: FSR DX12 FG create failed (rc={})", rc).c_str());
            DestroyContext();
            return false;
         }

         ffxQueryGetProviderVersion pv = {};
         pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
         if (ffx_query_(&ffx_ctx_, &pv.header) == FFX_API_RETURN_OK && pv.versionName && pv.versionName[0])
            provider_name_ = std::string("FSR ") + pv.versionName;
         else
            provider_name_ = "FSR DX12";

         width_ = width;
         height_ = height;
         render_w_ = render_w;
         render_h_ = render_h;
         format_ = format;
         reshade::log::message(reshade::log::level::info, std::format("Blue Reflection: initialized AMD {} Frame Generation ({}x{}, depth/MV {}x{})", provider_name_, width, height, render_w, render_h).c_str());
         return true;
      }

      D3D12Interop::Context interop_;
      D3D12Interop::SharedTexture tex_color_, tex_depth_, tex_mv_, tex_output_;
      Microsoft::WRL::ComPtr<ID3D12Resource> private_output_;
      HMODULE fg_mod_ = nullptr;
      HMODULE loader_mod_ = nullptr;
      PfnFfxCreateContext ffx_create_ = nullptr;
      PfnFfxDestroyContext ffx_destroy_ = nullptr;
      PfnFfxConfigure ffx_configure_ = nullptr;
      PfnFfxQuery ffx_query_ = nullptr;
      PfnFfxDispatch ffx_dispatch_ = nullptr;
      ffxContext ffx_ctx_ = nullptr;
      std::string provider_name_;
      uint32_t width_ = 0, height_ = 0, render_w_ = 0, render_h_ = 0;
      DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
      unsigned int logged_errors_ = 0;
   };
}

#endif
