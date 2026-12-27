#pragma once

#include "fg_camera.h"

#if ENABLE_NGX && ENABLE_D3D12_INTEROP

#include "../../../Core/interop/D3D12Interop.h"
#include "../../../Core/utils/system.h"
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_dlssg_d3d.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <filesystem>
#include <format>
#include <string>

namespace FrameGeneration
{
   // NVIDIA DLSS Frame Generation (DLSS-G) via direct NGX D3D12 texture-to-texture API (no Streamline).
   // Expects SDR (RGBA8_UNORM) or PQ/BT.2020 HDR (RGBA16F or R10G10B10A2_UNORM) — raw scRGB FP16 is clamped by NGX.
   class DlssGBackend
   {
   public:
      static constexpr const char* kProjectId = "d8238c51-1f2f-438d-a309-38c16e33c716";
      static constexpr const char* kEngineVersion = "1.0";
      static constexpr UINT kVendorNvidia = 0x10DE;

      static std::filesystem::path GetAddonDir()
      {
         HMODULE mod = nullptr;
         GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetAddonDir), &mod);
         return System::GetModulePath(mod).parent_path();
      }

      static std::wstring GetDataDir()
      {
         wchar_t temp[MAX_PATH] = {};
         const DWORD len = GetTempPathW(MAX_PATH, temp);
         if (len > 0 && len < MAX_PATH)
         {
            std::filesystem::path dir = std::filesystem::path(temp) / L"Luma-NGX-DLSSG";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (!ec) return dir.wstring();
         }
         return GetAddonDir().wstring();
      }

      // Lightweight probe: checks NVIDIA GPU, nvngx_dlssg.dll next to addon, and NGX hardware/HAGS requirements (zero VRAM).
      static bool Probe(IDXGIAdapter* adapter, std::string* reason = nullptr)
      {
         if (!adapter)
         {
            if (reason) *reason = "No adapter";
            return false;
         }
         DXGI_ADAPTER_DESC desc = {};
         if (FAILED(adapter->GetDesc(&desc)) || desc.VendorId != kVendorNvidia)
         {
            if (reason) *reason = "Requires an NVIDIA RTX 40/50 GPU.";
            return false;
         }
         const std::filesystem::path addon_dir = GetAddonDir();
         std::error_code ec;
         if (!std::filesystem::exists(addon_dir / L"nvngx_dlssg.dll", ec))
         {
            if (reason) *reason = "nvngx_dlssg.dll not found next to the addon.";
            return false;
         }

         const std::wstring dir_str = addon_dir.wstring();
         const std::wstring data_str = GetDataDir();
         const wchar_t* paths[1] = { dir_str.c_str() };
         NVSDK_NGX_FeatureCommonInfo common = {};
         common.PathListInfo.Path = paths;
         common.PathListInfo.Length = 1;

         NVSDK_NGX_FeatureDiscoveryInfo disc = {};
         disc.SDKVersion = NVSDK_NGX_Version_API;
         disc.FeatureID = NVSDK_NGX_Feature_FrameGeneration;
         disc.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
         disc.Identifier.v.ProjectDesc.ProjectId = kProjectId;
         disc.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
         disc.Identifier.v.ProjectDesc.EngineVersion = kEngineVersion;
         disc.ApplicationDataPath = data_str.c_str();
         disc.FeatureInfo = &common;

         NVSDK_NGX_FeatureRequirement req = {};
         const NVSDK_NGX_Result res = NVSDK_NGX_D3D12_GetFeatureRequirements(adapter, &disc, &req);
         if (NVSDK_NGX_FAILED(res) || req.FeatureSupported != NVSDK_NGX_FeatureSupportResult_Supported)
         {
            if (reason)
            {
               if (NVSDK_NGX_SUCCEED(res) && (req.FeatureSupported & NVSDK_NGX_FeatureSupportResult_AdapterUnsupported))
                  *reason = "Requires an NVIDIA RTX 40/50 series GPU.";
               else if (NVSDK_NGX_SUCCEED(res) && (req.FeatureSupported & NVSDK_NGX_FeatureSupportResult_OSVersionBelowMinimumSupported))
                  *reason = "Requires Windows 10 2004+ with Hardware-accelerated GPU Scheduling (HAGS) enabled.";
               else if (NVSDK_NGX_SUCCEED(res) && (req.FeatureSupported & NVSDK_NGX_FeatureSupportResult_DriverVersionUnsupported))
                  *reason = "Update the NVIDIA driver to use DLSS Frame Generation.";
               else
                  *reason = "DLSS Frame Generation is unavailable (requires RTX 40/50 and Windows HAGS).";
            }
            return false;
         }
         return true;
      }

      GenStatus Generate(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIAdapter* adapter,
         ID3D11Texture2D* color_in, ID3D11Resource* depth_in, ID3D11Resource* mv_in, ID3D11Texture2D* output_out,
         uint32_t width, uint32_t height, uint32_t render_w, uint32_t render_h, DXGI_FORMAT format, bool is_hdr,
         float jitter_x, float jitter_y, const CameraFrame& cam, bool reset, bool mvecs_dilated = false,
         float depth_scale_override = 0.f, float min_sep = 18.f, float near_far_override = 0.f)
      {
         if (!EnsureInitialized(device, adapter)) return GenStatus::Failed;
         if (!EnsureFeature(context, width, height, render_w, render_h, format)) return GenStatus::Failed;

         if (!D3D12Interop::UpdateSharedTexture(interop_, tex_color_, width, height, format, false)
            || !D3D12Interop::UpdateSharedTexture(interop_, tex_depth_, render_w, render_h, DXGI_FORMAT_R32_FLOAT, false)
            || !D3D12Interop::UpdateSharedTexture(interop_, tex_mv_, render_w, render_h, DXGI_FORMAT_R16G16_FLOAT, false)
            || !D3D12Interop::UpdateSharedTexture(interop_, tex_output_, width, height, format, true))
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
               i < 3 ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
         }
         list->ResourceBarrier(4, barriers);

         NVSDK_NGX_D3D12_DLSSG_Eval_Params eval = {};
         eval.pBackbuffer = tex_color_.resource_12.Get();
         eval.pDepth = tex_depth_.resource_12.Get();
         eval.pMVecs = tex_mv_.resource_12.Get();
         eval.pOutputInterpFrame = tex_output_.resource_12.Get();

         NVSDK_NGX_DLSSG_Opt_Eval_Params opt = {};
         opt.multiFrameCount = 1;
         opt.multiFrameIndex = 1;
         std::memcpy(opt.cameraViewToClip, cam.proj, sizeof(opt.cameraViewToClip));
         std::memcpy(opt.clipToCameraView, cam.inv_proj, sizeof(opt.clipToCameraView));
         opt.clipToLensClip[0][0] = opt.clipToLensClip[1][1] = opt.clipToLensClip[2][2] = opt.clipToLensClip[3][3] = 1.f;
         std::memcpy(opt.clipToPrevClip, cam.clip_to_prev, sizeof(opt.clipToPrevClip));
         std::memcpy(opt.prevClipToClip, cam.prev_to_clip, sizeof(opt.prevClipToClip));
         opt.jitterOffset[0] = jitter_x;
         opt.jitterOffset[1] = jitter_y;
         // Proven empirically in dlssg_proto: MV-texture pixel units (previous - current, +y down) require scale (1, 1)
         opt.mvecScale[0] = 1.f;
         opt.mvecScale[1] = 1.f;
         for (int i = 0; i < 3; i++)
         {
            opt.cameraPos[i] = cam.pos[i];
            opt.cameraUp[i] = cam.up[i];
            opt.cameraRight[i] = cam.right[i];
            opt.cameraFwd[i] = cam.fwd[i];
         }
         opt.cameraNear = cam.near_m;
         opt.cameraFar = cam.far_m;
         opt.cameraFOV = cam.fov;
         opt.cameraAspectRatio = cam.aspect;
         opt.colorBuffersHDR = is_hdr;
         opt.depthInverted = false;
         opt.cameraMotionIncluded = true;
         opt.reset = reset;
         opt.motionVectorsInvalidValue = -FLT_MAX;
         opt.motionVectorsDilated = mvecs_dilated;
         opt.minRelativeLinearDepthObjectSeparation = min_sep;
         opt.mvecsSubrectSize = { render_w, render_h };
         opt.depthSubrectSize = { render_w, render_h };
         opt.backbufferSubrectSize = { width, height };
         opt.outputInterpSubrectSize = { width, height };

         // Blue Reflection uses near_m ~= 0.5m (~10x larger than typical 0.05m games), so DLSS-G's internal
         // lin_depth = 1/(1-d) ~= z/near_m is ~10x smaller than expected (~15.5 character vs ~17.7-21.4 floor vs ~483 skyline),
         // causing DLSS-G to treat characters and background floors/walls as one contiguous surface (< 40.0 default threshold).
         // Rescale lin_depth into canonical z/0.05m space so foreground silhouettes isolate cleanly without outline/trail smearing.
         const float depth_scale = (depth_scale_override > 0.f) ? depth_scale_override : std::clamp(cam.near_m / 0.05f, 1.f, 20.f);
         NVSDK_NGX_Parameter_SetF(params_, NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_Scale, depth_scale);
         if (near_far_override > 0.f)
            NVSDK_NGX_Parameter_SetF(params_, NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_NearFarPartition, near_far_override);
         NVSDK_NGX_Parameter_SetUI(params_, NVSDK_NGX_DLSSG_Parameter_MvecJittered, 0u);

         const NVSDK_NGX_Result res = NGX_D3D12_EVALUATE_DLSSG(list, feature_, params_, &eval, &opt);

         for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
         list->ResourceBarrier(4, barriers);

         if (!D3D12Interop::ExecuteCommandList(interop_, context)) return GenStatus::Failed;
         if (NVSDK_NGX_FAILED(res))
         {
            if (logged_errors_++ < 5)
               reshade::log::message(reshade::log::level::error, std::format("Blue Reflection: DLSS-G evaluate failed (0x{:08X})", unsigned(res)).c_str());
            return GenStatus::Failed;
         }
         if (reset) return GenStatus::Skipped;
         context->CopyResource(output_out, tex_output_.resource_11.Get());
         return GenStatus::Generated;
      }

      void Release()
      {
         if (!interop_.device_12) return;
         if (!D3D12Interop::WaitForIdle(interop_))
         {
            // GPU is stuck: leak safely instead of hanging/crashing
            feature_ = nullptr;
            params_ = nullptr;
            caps_ = nullptr;
            ngx_init_ = false;
            interop_ = {};
            return;
         }
         ReleaseFeature();
         if (caps_)
         {
            NVSDK_NGX_D3D12_DestroyParameters(caps_);
            caps_ = nullptr;
         }
         if (ngx_init_)
         {
            NVSDK_NGX_D3D12_Shutdown1(interop_.device_12.Get());
            ngx_init_ = false;
         }
         tex_color_ = {};
         tex_depth_ = {};
         tex_mv_ = {};
         tex_output_ = {};
         D3D12Interop::Deinit(interop_);
         logged_errors_ = 0;
      }

      const char* ProviderName() const { return "DLSS-G"; }

   private:
      static void NVSDK_CONV NgxLogCallback(const char*, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {}

      bool EnsureInitialized(ID3D11Device* device, IDXGIAdapter* adapter)
      {
         if (ngx_init_ && interop_.device_11.Get() == device) return true;
         Release();
         if (!D3D12Interop::Init(interop_, device, adapter)) return false;

         const std::wstring dir_str = GetAddonDir().wstring();
         const std::wstring data_str = GetDataDir();
         const wchar_t* paths[1] = { dir_str.c_str() };
         NVSDK_NGX_FeatureCommonInfo common = {};
         common.PathListInfo.Path = paths;
         common.PathListInfo.Length = 1;
         // NGX rejects DisableOtherLoggingSinks=true without a LoggingCallback (0xBAD00005)
         common.LoggingInfo.LoggingCallback = &NgxLogCallback;
         common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
         common.LoggingInfo.DisableOtherLoggingSinks = true;

         NVSDK_NGX_Result res = NVSDK_NGX_D3D12_Init_with_ProjectID(
            kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion,
            data_str.c_str(), interop_.device_12.Get(), &common, NVSDK_NGX_Version_API);
         if (NVSDK_NGX_FAILED(res))
         {
            reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: DLSS-G NGX D3D12 init failed (0x{:08X})", unsigned(res)).c_str());
            D3D12Interop::Deinit(interop_);
            return false;
         }
         ngx_init_ = true;

         res = NVSDK_NGX_D3D12_GetCapabilityParameters(&caps_);
         int available = 0;
         if (NVSDK_NGX_FAILED(res) || !caps_ || NVSDK_NGX_FAILED(caps_->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available)) || available == 0)
         {
            reshade::log::message(reshade::log::level::warning, "Blue Reflection: DLSS-G reports unavailable on this system (requires RTX 40/50 + HAGS)");
            Release();
            return false;
         }
         reshade::log::message(reshade::log::level::info, "Blue Reflection: initialized NVIDIA DLSS Frame Generation (direct NGX D3D12)");
         return true;
      }

      void ReleaseFeature()
      {
         if (feature_)
         {
            NVSDK_NGX_D3D12_ReleaseFeature(feature_);
            feature_ = nullptr;
         }
         if (params_)
         {
            NVSDK_NGX_D3D12_DestroyParameters(params_);
            params_ = nullptr;
         }
         width_ = height_ = render_w_ = render_h_ = 0;
         format_ = DXGI_FORMAT_UNKNOWN;
      }

      bool EnsureFeature(ID3D11DeviceContext* context, uint32_t width, uint32_t height, uint32_t render_w, uint32_t render_h, DXGI_FORMAT format)
      {
         if (feature_ && width_ == width && height_ == height && render_w_ == render_w && render_h_ == render_h && format_ == format)
            return true;
         if (!D3D12Interop::WaitForIdle(interop_)) return false;
         ReleaseFeature();

         NVSDK_NGX_Result res = NVSDK_NGX_D3D12_AllocateParameters(&params_);
         if (NVSDK_NGX_FAILED(res) || !params_) return false;

         NVSDK_NGX_DLSSG_Create_Params create = {};
         create.Width = width;
         create.Height = height;
         create.NativeBackbufferFormat = format;
         create.RenderWidth = render_w;
         create.RenderHeight = render_h;

         ID3D12GraphicsCommandList* const list = D3D12Interop::BeginCommandList(interop_, context);
         if (!list) { ReleaseFeature(); return false; }

         res = NGX_D3D12_CREATE_DLSSG(list, 1, 1, &feature_, params_, &create);
         const bool exec_ok = D3D12Interop::ExecuteCommandList(interop_, context) && D3D12Interop::WaitForIdle(interop_);
         if (NVSDK_NGX_FAILED(res) || !feature_ || !exec_ok)
         {
            reshade::log::message(reshade::log::level::error, std::format("Blue Reflection: DLSS-G create feature failed ({}x{}, render {}x{}, fmt {}, res 0x{:08X})", width, height, render_w, render_h, int(format), unsigned(res)).c_str());
            ReleaseFeature();
            return false;
         }
         width_ = width;
         height_ = height;
         render_w_ = render_w;
         render_h_ = render_h;
         format_ = format;
         reshade::log::message(reshade::log::level::info, std::format("Blue Reflection: DLSS-G context ready ({}x{}, depth/MV {}x{}, fmt {})", width, height, render_w, render_h, int(format)).c_str());
         return true;
      }

      D3D12Interop::Context interop_;
      D3D12Interop::SharedTexture tex_color_, tex_depth_, tex_mv_, tex_output_;
      NVSDK_NGX_Parameter* caps_ = nullptr;
      NVSDK_NGX_Parameter* params_ = nullptr;
      NVSDK_NGX_Handle* feature_ = nullptr;
      bool ngx_init_ = false;
      uint32_t width_ = 0, height_ = 0, render_w_ = 0, render_h_ = 0;
      DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
      unsigned int logged_errors_ = 0;
   };
}

#endif
