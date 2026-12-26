#pragma once

#include "fg_camera.h"

#if ENABLE_XESS && ENABLE_D3D12_INTEROP

#include "../../../Core/interop/D3D12Interop.h"
#include "../../../Core/utils/system.h"
#include "xell/xell.h"
#include "xell/xell_d3d12.h"
#include "xess_fg/xefg_swapchain.h"
#include "xess_fg/xefg_swapchain_d3d12.h"
#include "xess_fg/xefg_swapchain_debug.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <vector>

namespace FrameGeneration
{
   // Intel XeSS Frame Generation (libxess_fg.dll + libxell.dll) inside a D3D11 host.
   // Uses a lightweight virtual IDXGIFactory7 / IDXGISwapChain4 backed by shared D3D11<->D3D12 textures
   // and XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION so XeSS-FG produces ONLY the interpolated
   // frame synchronously on the calling thread without touching the game's real DX11 swapchain or ReShade.
   // Expects RGBA8_UNORM (SDR) or R10G10B10A2_UNORM PQ/BT.2020 (HDR10) — XeSS-FG does not support scRGB FP16.
   class XeSSFgBackend
   {
   public:
      static constexpr const wchar_t* kXellDll = L"libxell.dll";
      static constexpr const wchar_t* kXefgDll = L"libxess_fg.dll";

      static std::filesystem::path GetAddonDir()
      {
         HMODULE mod = nullptr;
         GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetAddonDir), &mod);
         return System::GetModulePath(mod).parent_path();
      }

      static bool Probe(ID3D11Device* device, IDXGIAdapter* adapter, std::string* reason = nullptr)
      {
         const std::filesystem::path dir = GetAddonDir();
         std::error_code ec;
         if (!std::filesystem::exists(dir / kXellDll, ec) || !std::filesystem::exists(dir / kXefgDll, ec))
         {
            if (reason) *reason = "libxess_fg.dll or libxell.dll not found next to the addon.";
            return false;
         }
         // Verify Shader Model 6.4+ support on D3D12 (required by XeSS-FG on non-Intel GPUs; all Arc GPUs support SM 6.6+)
         D3D12Interop::Context probe_ctx;
         if (!D3D12Interop::Init(probe_ctx, device, adapter))
         {
            if (reason) *reason = "D3D12 interop is unavailable.";
            return false;
         }
         D3D12_FEATURE_DATA_SHADER_MODEL sm = { D3D_SHADER_MODEL_6_4 };
         const bool ok = SUCCEEDED(probe_ctx.device_12->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))
            && sm.HighestShaderModel >= D3D_SHADER_MODEL_6_4;
         D3D12Interop::Deinit(probe_ctx);
         if (!ok && reason) *reason = "Requires a GPU supporting Shader Model 6.4 or newer.";
         return ok;
      }

      GenStatus Generate(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIAdapter* adapter, HWND hwnd,
         ID3D11Texture2D* color_in, ID3D11Resource* depth_in, ID3D11Resource* mv_in, ID3D11Texture2D* output_out,
         uint32_t width, uint32_t height, uint32_t render_w, uint32_t render_h, DXGI_FORMAT format, bool is_hdr,
         float jitter_x, float jitter_y, const CameraFrame& cam, bool reset)
      {
         if (!hwnd) return GenStatus::Failed;
         if (!EnsureSession(device, adapter, hwnd, width, height, render_w, render_h, format, is_hdr)) return GenStatus::Failed;

         Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4;
         if (FAILED(context->QueryInterface(IID_PPV_ARGS(&ctx4)))) return GenStatus::Failed;

         // Wait on GPU for D3D12 app queue to finish reading previous frame's inputs
         if (app_fence_val_ > 0)
            ctx4->Wait(app_fence_.f11.Get(), app_fence_val_);

         context->CopyResource(tex_color_.resource_11.Get(), color_in);
         context->CopyResource(tex_depth_.resource_11.Get(), depth_in);
         context->CopyResource(tex_mv_.resource_11.Get(), mv_in);
         if (FAILED(ctx4->Signal(in_fence_.f11.Get(), ++in_fence_val_))) return GenStatus::Failed;
         context->Flush();

         const uint32_t fid = ++frame_id_;
         fn_.xellAddMarkerData(xell_, fid, XELL_SIMULATION_START);
         fn_.xellAddMarkerData(xell_, fid, XELL_SIMULATION_END);
         fn_.xellAddMarkerData(xell_, fid, XELL_RENDERSUBMIT_START);

         const UINT ai = fid % kAllocators;
         if (!WaitCpu(app_fence_.f12.Get(), alloc_vals_[ai])) return GenStatus::Failed;
         if (FAILED(allocs_[ai]->Reset()) || FAILED(cmd_list_->Reset(allocs_[ai].Get(), nullptr))) return GenStatus::Failed;

         Microsoft::WRL::ComPtr<ID3D12Resource> bb;
         if (FAILED(proxy_sc_->GetBuffer(proxy_sc_->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) return GenStatus::Failed;

         D3D12_RESOURCE_BARRIER b = {};
         b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         b.Transition = { bb.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST };
         cmd_list_->ResourceBarrier(1, &b);
         cmd_list_->CopyResource(bb.Get(), tex_color_.resource_12.Get());
         std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
         cmd_list_->ResourceBarrier(1, &b);

         const auto tag = [&](xefg_swapchain_resource_type_t type, ID3D12Resource* res, uint32_t w, uint32_t h) -> bool
         {
            xefg_swapchain_d3d12_resource_data_t rd = {};
            rd.type = type;
            rd.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
            rd.resourceSize = { w, h };
            rd.pResource = res;
            rd.incomingState = D3D12_RESOURCE_STATE_COMMON;
            return fn_.xefgSwapChainD3D12TagFrameResource(xefg_, nullptr, fid, &rd) >= 0;
         };
         if (!tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, tex_mv_.resource_12.Get(), render_w, render_h)
            || !tag(XEFG_SWAPCHAIN_RES_DEPTH, tex_depth_.resource_12.Get(), render_w, render_h)
            || FAILED(cmd_list_->Close()))
            return GenStatus::Failed;

         if (FAILED(interop_.command_queue->Wait(in_fence_.f12.Get(), in_fence_val_))) return GenStatus::Failed;
         ID3D12CommandList* lists[] = { cmd_list_.Get() };
         interop_.command_queue->ExecuteCommandLists(1, lists);

         xefg_swapchain_frame_constant_data_t fc = {};
         std::memcpy(fc.viewMatrix, cam.view, sizeof(fc.viewMatrix));
         std::memcpy(fc.projectionMatrix, cam.proj, sizeof(fc.projectionMatrix));
         fc.jitterOffsetX = jitter_x;
         fc.jitterOffsetY = jitter_y;
         fc.motionVectorScaleX = 1.f;
         fc.motionVectorScaleY = 1.f;
         fc.resetHistory = reset ? 1u : 0u;
         fc.frameRenderTime = 0.f;
         if (fn_.xefgSwapChainTagFrameConstants(xefg_, fid, &fc) < 0) return GenStatus::Failed;

         fn_.xellAddMarkerData(xell_, fid, XELL_RENDERSUBMIT_END);
         if (fn_.xefgSwapChainSetPresentId(xefg_, fid) < 0) return GenStatus::Failed;
         fn_.xellAddMarkerData(xell_, fid, XELL_PRESENT_START);

         const HRESULT phr = proxy_sc_->Present(0, DXGI_PRESENT_ALLOW_TEARING);
         fn_.xellAddMarkerData(xell_, fid, XELL_PRESENT_END);
         if (FAILED(phr)) return GenStatus::Failed;

         if (FAILED(interop_.command_queue->Signal(app_fence_.f12.Get(), ++app_fence_val_))) return GenStatus::Failed;
         alloc_vals_[ai] = app_fence_val_;

         xefg_swapchain_present_status_t st = {};
         if (fn_.xefgSwapChainGetLastPresentStatus(xefg_, &st) < 0) return GenStatus::Failed;

         const uint64_t seq_want = expected_presents_ + 1;
         expected_presents_ += st.framesPresented;

         // Reset or initial warmup frame (no previous history yet) returns framesPresented == 0 cleanly
         if (st.framesPresented == 0)
            return st.frameGenResult < 0 ? GenStatus::Failed : GenStatus::Skipped;

         PresentRecord rec = {};
         if (!bridge_.WaitSubmitted(seq_want, rec, 500)) return GenStatus::Failed;

         const bool generated = !reset && st.isFrameGenEnabled && st.frameGenResult == XEFG_SWAPCHAIN_RESULT_SUCCESS;
         if (generated)
         {
            if (FAILED(ctx4->Wait(bridge_.present_fence.f11.Get(), rec.seq))) return GenStatus::Failed;
            context->CopyResource(output_out, bridge_.buffers[rec.index].resource_11.Get());
         }
         {
            const std::lock_guard lock(bridge_.mutex);
            if (SUCCEEDED(ctx4->Signal(bridge_.consume_fence.f11.Get(), ++bridge_.consume_seq)))
               bridge_.consume_values[rec.index] = bridge_.consume_seq;
         }
         context->Flush();
         return generated ? GenStatus::Generated : (st.frameGenResult < 0 ? GenStatus::Failed : GenStatus::Skipped);
      }

      void Release()
      {
         DestroySession();
         // Keep libxell.dll and libxess_fg.dll loaded for the process lifetime so repeated backend switches never UAF static SDK state.
         if (wait_event_) { CloseHandle(wait_event_); wait_event_ = nullptr; }
      }

      const char* ProviderName() const { return provider_name_.empty() ? "XeSS-FG" : provider_name_.c_str(); }

   private:
      static constexpr UINT kAllocators = 4;

      struct SharedFence
      {
         Microsoft::WRL::ComPtr<ID3D12Fence> f12;
         Microsoft::WRL::ComPtr<ID3D11Fence> f11;
      };

      struct SharedBuf
      {
         Microsoft::WRL::ComPtr<ID3D11Texture2D> resource_11;
         Microsoft::WRL::ComPtr<ID3D12Resource> resource_12;
      };

      struct PresentRecord
      {
         uint64_t seq = 0;
         UINT index = 0;
      };

      struct Bridge
      {
         ID3D11Device* d11 = nullptr;
         ID3D12Device* d12 = nullptr;
         Microsoft::WRL::ComPtr<IDXGIFactory7> real_factory;
         SharedFence present_fence;
         SharedFence consume_fence;
         std::mutex mutex;
         std::condition_variable cv;
         std::deque<PresentRecord> records;
         uint64_t seq = 0;
         std::vector<SharedBuf> buffers;
         std::vector<uint64_t> consume_values;
         uint64_t consume_seq = 0;
         HANDLE wait_event = nullptr;

         bool CreateSharedBuf(UINT w, UINT h, DXGI_FORMAT fmt, SharedBuf& out) const
         {
            out = {};
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = w;
            d.Height = h;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = fmt;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
            d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
            Microsoft::WRL::ComPtr<IDXGIResource> res;
            HANDLE hnd = nullptr;
            if (FAILED(d11->CreateTexture2D(&d, nullptr, &out.resource_11))
               || FAILED(out.resource_11.As(&res))
               || FAILED(res->GetSharedHandle(&hnd))
               || FAILED(d12->OpenSharedHandle(hnd, IID_PPV_ARGS(&out.resource_12))))
            {
               out = {};
               return false;
            }
            return true;
         }

         bool WaitSubmitted(uint64_t want, PresentRecord& out, DWORD timeout_ms)
         {
            std::unique_lock lock(mutex);
            if (!cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return seq >= want; })) return false;
            for (const auto& r : records)
               if (r.seq == want) { out = r; return true; }
            return false;
         }

         void WaitPresentIdle() const
         {
            if (!present_fence.f12 || seq == 0 || present_fence.f12->GetCompletedValue() >= seq) return;
            if (wait_event && SUCCEEDED(present_fence.f12->SetEventOnCompletion(seq, wait_event)))
               WaitForSingleObject(wait_event, 2000);
         }
      };

      class VirtualSwapChain final : public IDXGISwapChain4
      {
      public:
         VirtualSwapChain(Bridge& br, IDXGIFactory* parent, ID3D12CommandQueue* queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1& desc)
            : b_(br), parent_(parent), queue_(queue), hwnd_(hwnd), desc_(desc)
         {
            parent_->AddRef();
            latency_sem_ = CreateSemaphoreW(nullptr, LONG(max_latency_), 16, nullptr);
            RebuildBuffers();
         }

         ~VirtualSwapChain()
         {
            b_.WaitPresentIdle();
            b_.buffers.clear();
            if (latency_sem_) CloseHandle(latency_sem_);
            parent_->Release();
         }

         HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** o) override
         {
            if (!o) return E_POINTER;
            const bool ok = r == __uuidof(IUnknown) || r == __uuidof(IDXGIObject) || r == __uuidof(IDXGIDeviceSubObject)
               || r == __uuidof(IDXGISwapChain) || r == __uuidof(IDXGISwapChain1) || r == __uuidof(IDXGISwapChain2)
               || r == __uuidof(IDXGISwapChain3) || r == __uuidof(IDXGISwapChain4);
            *o = ok ? this : nullptr;
            if (ok) AddRef();
            return ok ? S_OK : E_NOINTERFACE;
         }
         ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
         ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --refs_; if (!r) delete this; return r; }
         HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
         HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
         HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return DXGI_ERROR_NOT_FOUND; }
         HRESULT STDMETHODCALLTYPE GetParent(REFIID r, void** o) override { return parent_->QueryInterface(r, o); }
         HRESULT STDMETHODCALLTYPE GetDevice(REFIID r, void** o) override { return b_.d12->QueryInterface(r, o); }
         HRESULT STDMETHODCALLTYPE Present(UINT s, UINT f) override { return DoPresent(s, f); }
         HRESULT STDMETHODCALLTYPE GetBuffer(UINT i, REFIID r, void** o) override
         {
            if (i >= b_.buffers.size() || !b_.buffers[i].resource_12) return DXGI_ERROR_INVALID_CALL;
            return b_.buffers[i].resource_12->QueryInterface(r, o);
         }
         HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL f, IDXGIOutput*) override { return f ? DXGI_ERROR_NOT_CURRENTLY_AVAILABLE : S_OK; }
         HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* f, IDXGIOutput** o) override { if (f) *f = FALSE; if (o) *o = nullptr; return S_OK; }
         HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override
         {
            *d = {};
            d->BufferDesc.Width = desc_.Width;
            d->BufferDesc.Height = desc_.Height;
            d->BufferDesc.Format = desc_.Format;
            d->SampleDesc = desc_.SampleDesc;
            d->BufferUsage = desc_.BufferUsage;
            d->BufferCount = desc_.BufferCount;
            d->OutputWindow = hwnd_;
            d->Windowed = TRUE;
            d->SwapEffect = desc_.SwapEffect;
            d->Flags = desc_.Flags;
            return S_OK;
         }
         HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) override
         {
            b_.WaitPresentIdle();
            if (n) desc_.BufferCount = n;
            if (w) desc_.Width = w;
            if (h) desc_.Height = h;
            if (f != DXGI_FORMAT_UNKNOWN) desc_.Format = f;
            desc_.Flags = fl;
            return RebuildBuffers() ? S_OK : E_OUTOFMEMORY;
         }
         HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return S_OK; }
         HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** o) override
         {
            if (!b_.real_factory) return DXGI_ERROR_UNSUPPORTED;
            const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY);
            Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
            for (UINT i = 0; b_.real_factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == S_OK; i++)
            {
               Microsoft::WRL::ComPtr<IDXGIOutput> x;
               for (UINT j = 0; a->EnumOutputs(j, x.ReleaseAndGetAddressOf()) == S_OK; j++)
               {
                  DXGI_OUTPUT_DESC od = {};
                  if (SUCCEEDED(x->GetDesc(&od)) && od.Monitor == mon) { *o = x.Detach(); return S_OK; }
               }
            }
            return DXGI_ERROR_UNSUPPORTED;
         }
         HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override { *s = {}; s->PresentCount = UINT(b_.seq); return S_OK; }
         HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* c) override { *c = UINT(b_.seq); return S_OK; }
         HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* d) override { *d = desc_; return S_OK; }
         HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* d) override { *d = {}; d->Windowed = TRUE; return S_OK; }
         HRESULT STDMETHODCALLTYPE GetHwnd(HWND* h) override { *h = hwnd_; return S_OK; }
         HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void** o) override { *o = nullptr; return DXGI_ERROR_INVALID_CALL; }
         HRESULT STDMETHODCALLTYPE Present1(UINT s, UINT f, const DXGI_PRESENT_PARAMETERS*) override { return DoPresent(s, f); }
         BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
         HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** o) override { *o = nullptr; return S_OK; }
         HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* c) override { bg_ = *c; return S_OK; }
         HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* c) override { *c = bg_; return S_OK; }
         HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION r) override { rot_ = r; return S_OK; }
         HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* r) override { *r = rot_; return S_OK; }
         HRESULT STDMETHODCALLTYPE SetSourceSize(UINT, UINT) override { return S_OK; }
         HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* w, UINT* h) override { *w = desc_.Width; *h = desc_.Height; return S_OK; }
         HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT n) override { max_latency_ = n; return S_OK; }
         HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* n) override { *n = max_latency_; return S_OK; }
         HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
         {
            HANDLE h = nullptr;
            DuplicateHandle(GetCurrentProcess(), latency_sem_, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
            return h;
         }
         HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override { return S_OK; }
         HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* m) override { *m = { 1, 0, 0, 1, 0, 0 }; return S_OK; }
         UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { const std::lock_guard lock(b_.mutex); return cur_; }
         HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE c, UINT* s) override
         {
            const bool ok = desc_.Format == DXGI_FORMAT_R10G10B10A2_UNORM
               ? (c == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 || c == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
               : c == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            *s = ok ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0;
            return S_OK;
         }
         HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override { return S_OK; }
         HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl, const UINT*, IUnknown* const*) override { return ResizeBuffers(n, w, h, f, fl); }
         HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE, UINT, void*) override { return S_OK; }

      private:
         bool RebuildBuffers()
         {
            b_.buffers.clear();
            b_.buffers.resize(desc_.BufferCount);
            for (UINT i = 0; i < desc_.BufferCount; i++)
               if (!b_.CreateSharedBuf(desc_.Width, desc_.Height, desc_.Format, b_.buffers[i])) return false;
            b_.consume_values.assign(desc_.BufferCount, 0);
            cur_ = 0;
            return true;
         }

         HRESULT DoPresent(UINT, UINT flags)
         {
            if (flags & DXGI_PRESENT_TEST) return S_OK;
            {
               const std::lock_guard lock(b_.mutex);
               PresentRecord rec = { b_.seq + 1, cur_ };
               const HRESULT hr = queue_->Signal(b_.present_fence.f12.Get(), rec.seq);
               if (FAILED(hr)) return hr;
               cur_ = (cur_ + 1) % desc_.BufferCount;
               if (b_.consume_values[cur_] > 0)
                  queue_->Wait(b_.consume_fence.f12.Get(), b_.consume_values[cur_]);
               b_.seq = rec.seq;
               b_.records.push_back(rec);
               if (b_.records.size() > 32) b_.records.pop_front();
            }
            b_.cv.notify_all();
            ReleaseSemaphore(latency_sem_, 1, nullptr);
            return S_OK;
         }

         std::atomic<ULONG> refs_{ 1 };
         Bridge& b_;
         IDXGIFactory* parent_ = nullptr;
         Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
         HWND hwnd_ = nullptr;
         DXGI_SWAP_CHAIN_DESC1 desc_ = {};
         UINT cur_ = 0;
         HANDLE latency_sem_ = nullptr;
         UINT max_latency_ = 3;
         DXGI_RGBA bg_ = {};
         DXGI_MODE_ROTATION rot_ = DXGI_MODE_ROTATION_IDENTITY;
      };

      class VirtualFactory final : public IDXGIFactory7
      {
      public:
         explicit VirtualFactory(Bridge& br) : b_(br) {}

         HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** o) override
         {
            if (!o) return E_POINTER;
            const bool ok = r == __uuidof(IUnknown) || r == __uuidof(IDXGIObject)
               || r == __uuidof(IDXGIFactory) || r == __uuidof(IDXGIFactory1) || r == __uuidof(IDXGIFactory2)
               || r == __uuidof(IDXGIFactory3) || r == __uuidof(IDXGIFactory4) || r == __uuidof(IDXGIFactory5)
               || r == __uuidof(IDXGIFactory6) || r == __uuidof(IDXGIFactory7);
            *o = ok ? this : nullptr;
            if (ok) AddRef();
            return ok ? S_OK : E_NOINTERFACE;
         }
         ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
         ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --refs_; if (!r) delete this; return r; }
#define XEFG_FWD(name, params, args) HRESULT STDMETHODCALLTYPE name params override { return b_.real_factory ? b_.real_factory->name args : E_NOINTERFACE; }
         XEFG_FWD(SetPrivateData, (REFGUID g, UINT s, const void* d), (g, s, d))
         XEFG_FWD(SetPrivateDataInterface, (REFGUID g, const IUnknown* u), (g, u))
         XEFG_FWD(GetPrivateData, (REFGUID g, UINT* s, void* d), (g, s, d))
         XEFG_FWD(GetParent, (REFIID r, void** o), (r, o))
         XEFG_FWD(EnumAdapters, (UINT i, IDXGIAdapter** a), (i, a))
         XEFG_FWD(MakeWindowAssociation, (HWND h, UINT f), (h, f))
         XEFG_FWD(GetWindowAssociation, (HWND* h), (h))
         XEFG_FWD(CreateSoftwareAdapter, (HMODULE m, IDXGIAdapter** a), (m, a))
         XEFG_FWD(EnumAdapters1, (UINT i, IDXGIAdapter1** a), (i, a))
         XEFG_FWD(GetSharedResourceAdapterLuid, (HANDLE h, LUID* l), (h, l))
         XEFG_FWD(RegisterStereoStatusWindow, (HWND h, UINT m, DWORD* c), (h, m, c))
         XEFG_FWD(RegisterStereoStatusEvent, (HANDLE h, DWORD* c), (h, c))
         XEFG_FWD(RegisterOcclusionStatusWindow, (HWND h, UINT m, DWORD* c), (h, m, c))
         XEFG_FWD(RegisterOcclusionStatusEvent, (HANDLE h, DWORD* c), (h, c))
         XEFG_FWD(EnumAdapterByLuid, (LUID l, REFIID r, void** o), (l, r, o))
         XEFG_FWD(EnumWarpAdapter, (REFIID r, void** o), (r, o))
         XEFG_FWD(CheckFeatureSupport, (DXGI_FEATURE f, void* d, UINT s), (f, d, s))
         XEFG_FWD(EnumAdapterByGpuPreference, (UINT i, DXGI_GPU_PREFERENCE p, REFIID r, void** o), (i, p, r, o))
         XEFG_FWD(RegisterAdaptersChangedEvent, (HANDLE h, DWORD* c), (h, c))
         XEFG_FWD(UnregisterAdaptersChangedEvent, (DWORD c), (c))
#undef XEFG_FWD
         BOOL STDMETHODCALLTYPE IsCurrent() override { return b_.real_factory ? b_.real_factory->IsCurrent() : TRUE; }
         BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return FALSE; }
         void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD c) override { if (b_.real_factory) b_.real_factory->UnregisterStereoStatus(c); }
         void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD c) override { if (b_.real_factory) b_.real_factory->UnregisterOcclusionStatus(c); }
         UINT STDMETHODCALLTYPE GetCreationFlags() override { return b_.real_factory ? b_.real_factory->GetCreationFlags() : 0; }
         HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**) override { return DXGI_ERROR_INVALID_CALL; }
         HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**) override { return DXGI_ERROR_INVALID_CALL; }
         HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**) override { return DXGI_ERROR_INVALID_CALL; }
         HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* dev, HWND h, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1** o) override
         {
            Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
            if (!dev || !d || !o || FAILED(dev->QueryInterface(IID_PPV_ARGS(&q)))) return DXGI_ERROR_INVALID_CALL;
            *o = new VirtualSwapChain(b_, this, q.Get(), h, *d);
            return S_OK;
         }

      private:
         std::atomic<ULONG> refs_{ 1 };
         Bridge& b_;
      };

      struct ApiTable
      {
         decltype(&xellD3D12CreateContext) xellD3D12CreateContext = nullptr;
         decltype(&xellDestroyContext) xellDestroyContext = nullptr;
         decltype(&xellSetSleepMode) xellSetSleepMode = nullptr;
         decltype(&xellAddMarkerData) xellAddMarkerData = nullptr;
         decltype(&xellGetVersion) xellGetVersion = nullptr;
         decltype(&xefgSwapChainGetVersion) xefgSwapChainGetVersion = nullptr;
         decltype(&xefgSwapChainD3D12CreateContext) xefgSwapChainD3D12CreateContext = nullptr;
         decltype(&xefgSwapChainSetLatencyReduction) xefgSwapChainSetLatencyReduction = nullptr;
         decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) xefgSwapChainD3D12InitFromSwapChainDesc = nullptr;
         decltype(&xefgSwapChainD3D12GetSwapChainPtr) xefgSwapChainD3D12GetSwapChainPtr = nullptr;
         decltype(&xefgSwapChainSetEnabled) xefgSwapChainSetEnabled = nullptr;
         decltype(&xefgSwapChainD3D12TagFrameResource) xefgSwapChainD3D12TagFrameResource = nullptr;
         decltype(&xefgSwapChainTagFrameConstants) xefgSwapChainTagFrameConstants = nullptr;
         decltype(&xefgSwapChainSetPresentId) xefgSwapChainSetPresentId = nullptr;
         decltype(&xefgSwapChainGetLastPresentStatus) xefgSwapChainGetLastPresentStatus = nullptr;
         decltype(&xefgSwapChainEnableDebugFeature) xefgSwapChainEnableDebugFeature = nullptr;
         decltype(&xefgSwapChainDestroy) xefgSwapChainDestroy = nullptr;
      };

      bool LoadDlls()
      {
         if (xefg_mod_ && xell_mod_) return true;
         const std::filesystem::path dir = GetAddonDir();
         // Load libxell.dll first so libxess_fg.dll finds its exports in the process
         xell_mod_ = LoadLibraryExW((dir / kXellDll).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
         if (!xell_mod_) return false;
         xefg_mod_ = LoadLibraryExW((dir / kXefgDll).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
         if (!xefg_mod_) { FreeLibrary(xell_mod_); xell_mod_ = nullptr; return false; }

         auto load_xell = [&](auto& fn, const char* name) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(xell_mod_, name)); return fn != nullptr; };
         auto load_xefg = [&](auto& fn, const char* name) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(xefg_mod_, name)); return fn != nullptr; };

         const bool ok =
            load_xell(fn_.xellD3D12CreateContext, "xellD3D12CreateContext")
            && load_xell(fn_.xellDestroyContext, "xellDestroyContext")
            && load_xell(fn_.xellSetSleepMode, "xellSetSleepMode")
            && load_xell(fn_.xellAddMarkerData, "xellAddMarkerData")
            && load_xell(fn_.xellGetVersion, "xellGetVersion")
            && load_xefg(fn_.xefgSwapChainGetVersion, "xefgSwapChainGetVersion")
            && load_xefg(fn_.xefgSwapChainD3D12CreateContext, "xefgSwapChainD3D12CreateContext")
            && load_xefg(fn_.xefgSwapChainSetLatencyReduction, "xefgSwapChainSetLatencyReduction")
            && load_xefg(fn_.xefgSwapChainD3D12InitFromSwapChainDesc, "xefgSwapChainD3D12InitFromSwapChainDesc")
            && load_xefg(fn_.xefgSwapChainD3D12GetSwapChainPtr, "xefgSwapChainD3D12GetSwapChainPtr")
            && load_xefg(fn_.xefgSwapChainSetEnabled, "xefgSwapChainSetEnabled")
            && load_xefg(fn_.xefgSwapChainD3D12TagFrameResource, "xefgSwapChainD3D12TagFrameResource")
            && load_xefg(fn_.xefgSwapChainTagFrameConstants, "xefgSwapChainTagFrameConstants")
            && load_xefg(fn_.xefgSwapChainSetPresentId, "xefgSwapChainSetPresentId")
            && load_xefg(fn_.xefgSwapChainGetLastPresentStatus, "xefgSwapChainGetLastPresentStatus")
            && load_xefg(fn_.xefgSwapChainEnableDebugFeature, "xefgSwapChainEnableDebugFeature")
            && load_xefg(fn_.xefgSwapChainDestroy, "xefgSwapChainDestroy");
         if (!ok) { Release(); return false; }

         xefg_swapchain_version_t ver = {};
         fn_.xefgSwapChainGetVersion(&ver);
         provider_name_ = std::format("XeSS-FG {}.{}.{}", ver.major, ver.minor, ver.patch);
         return true;
      }

      bool MakeSharedFence(ID3D11Device5* d11_5, SharedFence& out) const
      {
         HANDLE h = nullptr;
         if (FAILED(interop_.device_12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&out.f12)))
            || FAILED(interop_.device_12->CreateSharedHandle(out.f12.Get(), nullptr, GENERIC_ALL, nullptr, &h)))
            return false;
         const HRESULT hr = d11_5->OpenSharedFence(h, IID_PPV_ARGS(&out.f11));
         CloseHandle(h);
         return SUCCEEDED(hr);
      }

      bool WaitCpu(ID3D12Fence* fence, uint64_t val)
      {
         if (!fence || val == 0 || fence->GetCompletedValue() >= val) return true;
         if (!wait_event_) wait_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
         if (!wait_event_ || FAILED(fence->SetEventOnCompletion(val, wait_event_))) return false;
         return WaitForSingleObject(wait_event_, 2000) == WAIT_OBJECT_0;
      }

      void DestroySession()
      {
         if (interop_.command_queue && app_fence_.f12)
         {
            interop_.command_queue->Signal(app_fence_.f12.Get(), ++app_fence_val_);
            WaitCpu(app_fence_.f12.Get(), app_fence_val_);
         }
         bridge_.WaitPresentIdle();
         proxy_sc_.Reset();
         if (xefg_ && fn_.xefgSwapChainDestroy) { fn_.xefgSwapChainDestroy(xefg_); xefg_ = nullptr; }
         if (xell_ && fn_.xellDestroyContext) { fn_.xellDestroyContext(xell_); xell_ = nullptr; }
         if (vf_) { vf_->Release(); vf_ = nullptr; }

         cmd_list_.Reset();
         for (auto& a : allocs_) a.Reset();
         for (auto& v : alloc_vals_) v = 0;
         in_fence_ = {};
         app_fence_ = {};
         in_fence_val_ = app_fence_val_ = 0;
         expected_presents_ = 0;
         tex_color_ = {};
         tex_depth_ = {};
         tex_mv_ = {};
         bridge_.buffers.clear();
         bridge_.consume_values.clear();
         bridge_.records.clear();
         bridge_.present_fence = {};
         bridge_.consume_fence = {};
         bridge_.real_factory.Reset();
         bridge_.seq = 0;
         bridge_.consume_seq = 0;
         bridge_.d11 = nullptr;
         bridge_.d12 = nullptr;
         if (interop_.device_12) D3D12Interop::Deinit(interop_);
         width_ = height_ = render_w_ = render_h_ = 0;
         format_ = DXGI_FORMAT_UNKNOWN;
         is_hdr_ = false;
      }

      bool EnsureSession(ID3D11Device* device, IDXGIAdapter* adapter, HWND hwnd,
         uint32_t width, uint32_t height, uint32_t render_w, uint32_t render_h, DXGI_FORMAT format, bool is_hdr)
      {
         if (proxy_sc_ && interop_.device_11.Get() == device && width_ == width && height_ == height
            && render_w_ == render_w && render_h_ == render_h && format_ == format && is_hdr_ == is_hdr)
            return true;

         DestroySession();
         if (!LoadDlls()) return false;
         if (!D3D12Interop::Init(interop_, device, adapter)) return false;

         Microsoft::WRL::ComPtr<ID3D11Device5> d11_5;
         if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d11_5)))) { DestroySession(); return false; }

         if (!wait_event_) wait_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
         bridge_.d11 = device;
         bridge_.d12 = interop_.device_12.Get();
         bridge_.wait_event = wait_event_;
         if (interop_.adapter)
            interop_.adapter->GetParent(IID_PPV_ARGS(&bridge_.real_factory));

         if (!MakeSharedFence(d11_5.Get(), bridge_.present_fence)
            || !MakeSharedFence(d11_5.Get(), bridge_.consume_fence)
            || !MakeSharedFence(d11_5.Get(), in_fence_)
            || !MakeSharedFence(d11_5.Get(), app_fence_))
         {
            DestroySession();
            return false;
         }

         for (auto& a : allocs_)
            if (FAILED(interop_.device_12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
            { DestroySession(); return false; }
         if (FAILED(interop_.device_12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs_[0].Get(), nullptr, IID_PPV_ARGS(&cmd_list_)))
            || FAILED(cmd_list_->Close()))
         { DestroySession(); return false; }

         if (!D3D12Interop::UpdateSharedTexture(interop_, tex_color_, width, height, format, false)
            || !D3D12Interop::UpdateSharedTexture(interop_, tex_depth_, render_w, render_h, DXGI_FORMAT_R32_FLOAT, false)
            || !D3D12Interop::UpdateSharedTexture(interop_, tex_mv_, render_w, render_h, DXGI_FORMAT_R16G16_FLOAT, false))
         { DestroySession(); return false; }

         if (fn_.xellD3D12CreateContext(interop_.device_12.Get(), &xell_) < 0 || !xell_)
         { DestroySession(); return false; }
         xell_sleep_params_t sp = {};
         sp.bLowLatencyMode = 1;
         fn_.xellSetSleepMode(xell_, &sp);

         if (fn_.xefgSwapChainD3D12CreateContext(interop_.device_12.Get(), &xefg_) < 0 || !xefg_)
         { DestroySession(); return false; }
         if (fn_.xefgSwapChainSetLatencyReduction(xefg_, xell_) < 0)
         { DestroySession(); return false; }

         DXGI_SWAP_CHAIN_DESC1 sd = {};
         sd.Width = width;
         sd.Height = height;
         sd.Format = format;
         sd.SampleDesc.Count = 1;
         sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
         sd.BufferCount = 3;
         sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
         sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

         xefg_swapchain_d3d12_init_params_t ip = {};
         ip.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_NONE;
         ip.maxInterpolatedFrames = 1;
         ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_NONE;

         vf_ = new VirtualFactory(bridge_);
         const xefg_swapchain_result_t init_res = fn_.xefgSwapChainD3D12InitFromSwapChainDesc(
            xefg_, hwnd, &sd, nullptr, interop_.command_queue.Get(), vf_, &ip);
         if (init_res < 0 || fn_.xefgSwapChainD3D12GetSwapChainPtr(xefg_, IID_PPV_ARGS(&proxy_sc_)) < 0 || !proxy_sc_)
         {
            reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: XeSS-FG init failed ({})", int(init_res)).c_str());
            DestroySession();
            return false;
         }

         if (is_hdr)
            proxy_sc_->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);

         // Produce ONLY the interpolated frame synchronously on the caller's thread (zero background pacer stalls)
         fn_.xefgSwapChainEnableDebugFeature(xefg_, XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION, 1, nullptr);
         if (fn_.xefgSwapChainSetEnabled(xefg_, 1) < 0)
         {
            DestroySession();
            return false;
         }

         width_ = width;
         height_ = height;
         render_w_ = render_w;
         render_h_ = render_h;
         format_ = format;
         is_hdr_ = is_hdr;
         reshade::log::message(reshade::log::level::info, std::format("Blue Reflection: initialized Intel {} ({}x{}, depth/MV {}x{}, {})", provider_name_, width, height, render_w, render_h, is_hdr ? "HDR10 PQ" : "SDR").c_str());
         return true;
      }

      D3D12Interop::Context interop_;
      D3D12Interop::SharedTexture tex_color_, tex_depth_, tex_mv_;
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocs_[kAllocators];
      uint64_t alloc_vals_[kAllocators] = {};
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd_list_;
      SharedFence in_fence_, app_fence_;
      uint64_t in_fence_val_ = 0, app_fence_val_ = 0;
      HANDLE wait_event_ = nullptr;

      Bridge bridge_;
      VirtualFactory* vf_ = nullptr;
      Microsoft::WRL::ComPtr<IDXGISwapChain4> proxy_sc_;
      HMODULE xell_mod_ = nullptr;
      HMODULE xefg_mod_ = nullptr;
      ApiTable fn_;
      xell_context_handle_t xell_ = nullptr;
      xefg_swapchain_handle_t xefg_ = nullptr;
      std::string provider_name_;
      uint32_t frame_id_ = 100;
      uint64_t expected_presents_ = 0;
      uint32_t width_ = 0, height_ = 0, render_w_ = 0, render_h_ = 0;
      DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
      bool is_hdr_ = false;
   };
}

#endif
