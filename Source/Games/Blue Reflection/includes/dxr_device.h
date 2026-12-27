#pragma once

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

// D3D11 <-> D3D12 DXR 1.1 Interop Bridge:
//  - Dynamically loads d3d12.dll (zero hard DLL dependency on non-DX12 systems)
//  - Matches the exact DXGI adapter LUID of the game's ID3D11Device
//  - Verifies D3D12_RAYTRACING_TIER_1_1 (Inline RayQuery in SM 6.5 compute shaders)
//  - Provides GPU-to-GPU shared timeline fences (ID3D11Fence <-> ID3D12Fence) with zero CPU stalls
//  - Provides NT-handle shared Texture2D interop (D3D11 <-> D3D12) and ring-buffered command allocators
namespace DXR
{
   using Microsoft::WRL::ComPtr;

   static constexpr uint32_t kFramesInFlight = 6; // 2 batches/frame (PreLight + Refl) -> 3 full frames in flight without CPU stalls
   static constexpr uint32_t kDescPerFrame = 320; // Shader-visible CBV/SRV/UAV descriptors per frame slot (12-SRV stride across all denoise passes)
   static constexpr uint32_t kMaxBindlessTex = 1024;
   static constexpr uint32_t kBindlessBase = kFramesInFlight * kDescPerFrame;

   struct MipSlice
   {
      uint32_t width = 0;
      uint32_t height = 0;
      uint32_t row_pitch = 0;
      std::vector<uint8_t> data;
   };

   struct MipInitView
   {
      const void* data = nullptr;
      uint32_t row_pitch = 0;
   };

   struct SharedTexture
   {
      ComPtr<ID3D11Texture2D> tex11;
      ComPtr<ID3D11ShaderResourceView> srv11;
      ComPtr<ID3D11RenderTargetView> rtv11;
      ComPtr<ID3D11UnorderedAccessView> uav11;
      ComPtr<ID3D12Resource> tex12;
      UINT width = 0, height = 0;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      D3D12_RESOURCE_STATES state12 = D3D12_RESOURCE_STATE_COMMON;

      void Reset()
      {
         tex11.Reset(); srv11.Reset(); rtv11.Reset(); uav11.Reset(); tex12.Reset();
         width = height = 0;
         format = DXGI_FORMAT_UNKNOWN;
         state12 = D3D12_RESOURCE_STATE_COMMON;
      }
   };

   struct Buffer12
   {
      ComPtr<ID3D12Resource> res;
      uint64_t size = 0;
      D3D12_GPU_VIRTUAL_ADDRESS gpu_va = 0;
      void* mapped = nullptr;

      void Reset()
      {
         if (res && mapped) { res->Unmap(0, nullptr); mapped = nullptr; }
         res.Reset();
         size = 0;
         gpu_va = 0;
      }
   };

   struct BarrierBatch
   {
      static constexpr uint32_t kMaxBarriers = 32;
      ID3D12GraphicsCommandList* cmd = nullptr;
      D3D12_RESOURCE_BARRIER barriers[kMaxBarriers] = {};
      uint32_t count = 0;

      explicit BarrierBatch(ID3D12GraphicsCommandList* c = nullptr) : cmd(c) {}
      ~BarrierBatch() { Flush(); }

      void Transition(ID3D12Resource* res, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES target)
      {
         if (!res || cur == target) return;
         if (count >= kMaxBarriers) Flush();
         D3D12_RESOURCE_BARRIER& b = barriers[count++];
         b = {};
         b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         b.Transition.pResource = res;
         b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         b.Transition.StateBefore = cur;
         b.Transition.StateAfter = target;
         cur = target;
      }

      void UAV(ID3D12Resource* res = nullptr)
      {
         if (count >= kMaxBarriers) Flush();
         D3D12_RESOURCE_BARRIER& b = barriers[count++];
         b = {};
         b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
         b.UAV.pResource = res;
      }

      void Flush(ID3D12GraphicsCommandList* override_cmd = nullptr)
      {
         ID3D12GraphicsCommandList* target = override_cmd ? override_cmd : cmd;
         if (count > 0 && target)
         {
            target->ResourceBarrier(count, barriers);
            count = 0;
         }
      }
   };

   struct Device
   {
      HMODULE d3d12_dll = nullptr;
      ComPtr<ID3D12Device5> dev12;
      ComPtr<ID3D12CommandQueue> queue12;
      ComPtr<ID3D12GraphicsCommandList4> cmd12;
      ComPtr<ID3D12CommandAllocator> allocs[kFramesInFlight];
      D3D12_COMMAND_LIST_TYPE queue_type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
      uint64_t alloc_fence_val[kFramesInFlight] = {};
      uint32_t frame_slot = 0;

      // GPU-to-GPU shared timeline fence (D3D11 <-> D3D12)
      ComPtr<ID3D12Fence> fence12;
      ComPtr<ID3D11Fence> fence11;
      HANDLE fence_event = nullptr;
      std::atomic<uint64_t> fence_value = 0;

      // Shader-visible CBV/SRV/UAV heap (ring-buffered slices of kDescPerFrame)
      ComPtr<ID3D12DescriptorHeap> srv_heap;
      UINT srv_desc_size = 0;

      // Shared root signature for all DXR compute shaders:
      //   Param 0: Root CBV (b0)
      //   Param 1: Root SRV (t0 - TLAS AccelerationStructure)
      //   Param 2: Descriptor Table SRV (t1..t16, space0, 16 descriptors)
      //   Param 3: Descriptor Table UAV (u0..u7, space0, 8 descriptors)
      //   Param 4: Descriptor Table SRV (t0..t1023, space1, persistent bindless diffuse textures)
      //   Static Samplers: s0 = Point Clamp, s1 = Linear Clamp, s2 = Linear Wrap
      ComPtr<ID3D12RootSignature> root_sig;

      std::atomic<bool> ready = false;
      std::atomic<bool> failed = false;
      std::string adapter_name;
      mutable std::mutex status_mutex;
      std::string status_message = "Not initialized";

      void SetStatus(const std::string& msg)
      {
         const std::lock_guard lock(status_mutex);
         status_message = msg;
      }

      std::string GetStatus() const
      {
         const std::lock_guard lock(status_mutex);
         return status_message;
      }

      bool CheckDeviceAlive()
      {
         if (!ready || !dev12 || !fence12) return false;
         const UINT64 completed = fence12->GetCompletedValue();
         if (completed == UINT64_MAX || FAILED(dev12->GetDeviceRemovedReason()))
         {
            ready = false;
            failed = true;
            SetStatus("D3D12 device removed; DXR disabled");
            return false;
         }
         return true;
      }

      ~Device() { Shutdown(); }

      void Shutdown()
      {
         if (ready && queue12 && fence12 && fence_event)
         {
            const uint64_t wait_val = ++fence_value;
            if (SUCCEEDED(queue12->Signal(fence12.Get(), wait_val)))
            {
               if (fence12->GetCompletedValue() < wait_val)
               {
                  fence12->SetEventOnCompletion(wait_val, fence_event);
                  WaitForSingleObject(fence_event, 2000);
               }
            }
         }
         root_sig.Reset();
         srv_heap.Reset();
         cmd12.Reset();
         for (auto& a : allocs) a.Reset();
         fence11.Reset();
         fence12.Reset();
         queue12.Reset();
         dev12.Reset();
         if (fence_event) { CloseHandle(fence_event); fence_event = nullptr; }
         ready = false;
      }

      bool Init(ID3D11Device* dev11, bool enable_debug_layer = false)
      {
         if (ready) return true;
         if (failed || !dev11) return false;

         d3d12_dll = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
         if (!d3d12_dll) d3d12_dll = LoadLibraryW(L"d3d12.dll");
         if (!d3d12_dll) { failed = true; SetStatus("d3d12.dll unavailable"); return false; }

         using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
         using PFN_D3D12GetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
         using PFN_D3D12SerializeRootSignature = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
         using PFN_D3D12SerializeVersionedRootSignature = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
         auto fnCreateDevice = reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(d3d12_dll, "D3D12CreateDevice"));
         auto fnSerializeRS = reinterpret_cast<PFN_D3D12SerializeRootSignature>(GetProcAddress(d3d12_dll, "D3D12SerializeRootSignature"));
         auto fnSerializeVersionedRS = reinterpret_cast<PFN_D3D12SerializeVersionedRootSignature>(GetProcAddress(d3d12_dll, "D3D12SerializeVersionedRootSignature"));
         if (!fnCreateDevice || !fnSerializeRS) { failed = true; SetStatus("d3d12 entry points missing"); return false; }

         if (enable_debug_layer)
         {
            auto fnGetDebug = reinterpret_cast<PFN_D3D12GetDebugInterface>(GetProcAddress(d3d12_dll, "D3D12GetDebugInterface"));
            if (fnGetDebug)
            {
               ComPtr<ID3D12Debug> dbg;
               if (SUCCEEDED(fnGetDebug(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
            }
         }

         // Match exact adapter LUID of the game's D3D11 device
         ComPtr<IDXGIDevice> dxgi_dev;
         ComPtr<IDXGIAdapter> adapter;
         DXGI_ADAPTER_DESC desc = {};
         if (FAILED(dev11->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || FAILED(dxgi_dev->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc)))
         {
            failed = true; SetStatus("Failed to query D3D11 DXGI adapter"); return false;
         }
         {
            char buf[256] = {};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, buf, sizeof(buf) - 1, nullptr, nullptr);
            adapter_name = buf;
         }

         // Obtain a native System32 DXGI factory so we never bind ReShade's proxy dxgi.dll or require dxgi.lib
         HMODULE sys_dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
         using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
         auto fnCreateFactory = sys_dxgi ? reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(sys_dxgi, "CreateDXGIFactory1")) : nullptr;

         ComPtr<IDXGIFactory4> factory;
         ComPtr<IDXGIAdapter1> adapter12;
         IUnknown* target_adapter = adapter.Get();
         if (fnCreateFactory && SUCCEEDED(fnCreateFactory(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(desc.AdapterLuid, IID_PPV_ARGS(&adapter12))))
            target_adapter = adapter12.Get();

         if (FAILED(fnCreateDevice(target_adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev12))))
         {
            failed = true; SetStatus("D3D12CreateDevice (ID3D12Device5) failed"); return false;
         }

         D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5 = {};
         if (FAILED(dev12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5))) || opts5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
         {
            failed = true; SetStatus("GPU lacks DXR Tier 1.1 (RayQuery)"); return false;
         }

         // Prefer Direct queue (same 3D hardware engine as D3D11) to avoid WDDM cross-engine fence bubbles
         // (Async Compute caused 0.8-1.8 ms random refl_resume_delay & ContactShadow SM contention on RTX 5090).
         queue_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
         D3D12_COMMAND_QUEUE_DESC qd = {};
         qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
         qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
         if (FAILED(dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue12))))
         {
            queue_type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
            qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
            if (FAILED(dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue12))))
            {
               failed = true; SetStatus("CreateCommandQueue failed"); return false;
            }
         }

         for (uint32_t i = 0; i < kFramesInFlight; i++)
         {
            if (FAILED(dev12->CreateCommandAllocator(queue_type, IID_PPV_ARGS(&allocs[i]))))
            {
               failed = true; SetStatus("CreateCommandAllocator failed"); return false;
            }
         }

         if (FAILED(dev12->CreateCommandList(0, queue_type, allocs[0].Get(), nullptr, IID_PPV_ARGS(&cmd12))))
         {
            failed = true; SetStatus("CreateCommandList failed"); return false;
         }
         cmd12->Close();

         // Create shared timeline fence between D3D12 and D3D11
         if (FAILED(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12))))
         {
            failed = true; SetStatus("CreateFence (shared) failed"); return false;
         }
         HANDLE shared_fence = nullptr;
         if (FAILED(dev12->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr, &shared_fence)))
         {
            failed = true; SetStatus("CreateSharedHandle for fence failed"); return false;
         }
         ComPtr<ID3D11Device5> dev11_5;
         HRESULT hr_open = dev11->QueryInterface(IID_PPV_ARGS(&dev11_5));
         if (SUCCEEDED(hr_open))
            hr_open = dev11_5->OpenSharedFence(shared_fence, IID_PPV_ARGS(&fence11));
         CloseHandle(shared_fence);
         if (FAILED(hr_open) || !fence11)
         {
            failed = true; SetStatus("ID3D11Device5::OpenSharedFence failed"); return false;
         }

         fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
         if (!fence_event) { failed = true; SetStatus("CreateEvent failed"); return false; }

         D3D12_DESCRIPTOR_HEAP_DESC hd = {};
         hd.NumDescriptors = kBindlessBase + kMaxBindlessTex;
         hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
         hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
         if (FAILED(dev12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srv_heap))))
         {
            failed = true; SetStatus("CreateDescriptorHeap failed"); return false;
         }
         srv_desc_size = dev12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

         // Pre-initialize all 1024 persistent bindless texture slots with valid null Texture2D SRVs (zero GPU submit, zero Debug Layer warnings)
         for (uint32_t i = 0; i < kMaxBindlessTex; i++)
            WriteBindlessSRV(i, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, 1);

         // Unified compute root signature for all DXR passes
         D3D12_STATIC_SAMPLER_DESC samplers[3] = {};
         for (int i = 0; i < 3; i++)
         {
            samplers[i].Filter = (i == 0) ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            const D3D12_TEXTURE_ADDRESS_MODE addr = (i == 2) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = addr;
            samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
            samplers[i].ShaderRegister = UINT(i);
            samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
         }

         ComPtr<ID3DBlob> sig_blob, err_blob;
         D3D12_FEATURE_DATA_ROOT_SIGNATURE rs_feat = { D3D_ROOT_SIGNATURE_VERSION_1_1 };
         const bool use_rs11 = fnSerializeVersionedRS && SUCCEEDED(dev12->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE, &rs_feat, sizeof(rs_feat))) && rs_feat.HighestVersion >= D3D_ROOT_SIGNATURE_VERSION_1_1;
         HRESULT hr_ser = E_FAIL;
         if (use_rs11)
         {
            D3D12_DESCRIPTOR_RANGE1 srv_range = {};
            srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srv_range.NumDescriptors = 16;
            srv_range.BaseShaderRegister = 1; // t1..t16, space0
            srv_range.RegisterSpace = 0;
            srv_range.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
            srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_DESCRIPTOR_RANGE1 uav_range = {};
            uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uav_range.NumDescriptors = 8;
            uav_range.BaseShaderRegister = 0; // u0..u7, space0
            uav_range.RegisterSpace = 0;
            uav_range.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
            uav_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_DESCRIPTOR_RANGE1 bindless_range = {};
            bindless_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            bindless_range.NumDescriptors = kMaxBindlessTex;
            bindless_range.BaseShaderRegister = 0; // t0..t1023, space1
            bindless_range.RegisterSpace = 1;
            bindless_range.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
            bindless_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_ROOT_PARAMETER1 params[5] = {};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = { 0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE }; // b0
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[1].Descriptor = { 0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE }; // t0 (TLAS)
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &srv_range };
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[3].DescriptorTable = { 1, &uav_range };
            params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[4].DescriptorTable = { 1, &bindless_range };
            params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrsd = {};
            vrsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            vrsd.Desc_1_1.NumParameters = 5;
            vrsd.Desc_1_1.pParameters = params;
            vrsd.Desc_1_1.NumStaticSamplers = 3;
            vrsd.Desc_1_1.pStaticSamplers = samplers;
            hr_ser = fnSerializeVersionedRS(&vrsd, &sig_blob, &err_blob);
         }
         else
         {
            D3D12_DESCRIPTOR_RANGE srv_range = {};
            srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srv_range.NumDescriptors = 16;
            srv_range.BaseShaderRegister = 1; // t1..t16, space0
            srv_range.RegisterSpace = 0;
            srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_DESCRIPTOR_RANGE uav_range = {};
            uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uav_range.NumDescriptors = 8;
            uav_range.BaseShaderRegister = 0; // u0..u7, space0
            uav_range.RegisterSpace = 0;
            uav_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_DESCRIPTOR_RANGE bindless_range = {};
            bindless_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            bindless_range.NumDescriptors = kMaxBindlessTex;
            bindless_range.BaseShaderRegister = 0; // t0..t1023, space1
            bindless_range.RegisterSpace = 1;
            bindless_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_ROOT_PARAMETER params[5] = {};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = { 0, 0 }; // b0
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[1].Descriptor = { 0, 0 }; // t0 (TLAS)
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &srv_range };
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[3].DescriptorTable = { 1, &uav_range };
            params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[4].DescriptorTable = { 1, &bindless_range };
            params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsd = {};
            rsd.NumParameters = 5;
            rsd.pParameters = params;
            rsd.NumStaticSamplers = 3;
            rsd.pStaticSamplers = samplers;
            hr_ser = fnSerializeRS(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob);
         }

         if (FAILED(hr_ser) ||
             FAILED(dev12->CreateRootSignature(0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), IID_PPV_ARGS(&root_sig))))
         {
            failed = true; SetStatus("CreateRootSignature failed"); return false;
         }

         ready = true;
         SetStatus("DXR 1.1 Active (" + adapter_name + (queue_type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? ", AsyncCompute)" : ", Direct)"));
         return true;
      }

      // Creates a D3D11 Texture2D shared via NT handle into D3D12
      bool CreateSharedTexture(ID3D11Device* dev11, UINT w, UINT h, DXGI_FORMAT fmt, UINT bind11, SharedTexture& out)
      {
         if (!ready || !dev11 || w == 0 || h == 0) return false;
         if (out.tex11 && out.tex12 && out.width == w && out.height == h && out.format == fmt) return true;
         out.Reset();

         D3D11_TEXTURE2D_DESC td = {};
         td.Width = w;
         td.Height = h;
         td.MipLevels = 1;
         td.ArraySize = 1;
         td.Format = fmt;
         td.SampleDesc.Count = 1;
         td.Usage = D3D11_USAGE_DEFAULT;
         td.BindFlags = bind11;
         td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

         if (FAILED(dev11->CreateTexture2D(&td, nullptr, &out.tex11))) return false;
         if ((bind11 & D3D11_BIND_SHADER_RESOURCE) && FAILED(dev11->CreateShaderResourceView(out.tex11.Get(), nullptr, &out.srv11))) return false;
         if ((bind11 & D3D11_BIND_RENDER_TARGET) && FAILED(dev11->CreateRenderTargetView(out.tex11.Get(), nullptr, &out.rtv11))) return false;
         if ((bind11 & D3D11_BIND_UNORDERED_ACCESS) && FAILED(dev11->CreateUnorderedAccessView(out.tex11.Get(), nullptr, &out.uav11))) return false;

         ComPtr<IDXGIResource1> res1;
         HANDLE shared = nullptr;
         if (FAILED(out.tex11.As(&res1)) || FAILED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &shared)))
         {
            out.Reset();
            return false;
         }
         const HRESULT hr = dev12->OpenSharedHandle(shared, IID_PPV_ARGS(&out.tex12));
         CloseHandle(shared);
         if (FAILED(hr))
         {
            out.Reset();
            return false;
         }
         out.width = w;
         out.height = h;
         out.format = fmt;
         out.state12 = D3D12_RESOURCE_STATE_COMMON;
         return true;
      }

      bool CreateBuffer12(uint64_t bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init_state, Buffer12& out, bool keep_mapped = false)
      {
         if (!ready || bytes == 0) return false;
         bytes = (bytes + 255ull) & ~255ull;
         if (out.res && out.size >= bytes) return true;
         out.Reset();

         D3D12_HEAP_PROPERTIES hp = {};
         hp.Type = heap;
         D3D12_RESOURCE_DESC rd = {};
         rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
         rd.Width = bytes;
         rd.Height = 1;
         rd.DepthOrArraySize = 1;
         rd.MipLevels = 1;
         rd.Format = DXGI_FORMAT_UNKNOWN;
         rd.SampleDesc.Count = 1;
         rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
         rd.Flags = flags;

         if (FAILED(dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, nullptr, IID_PPV_ARGS(&out.res))))
            return false;
         out.size = bytes;
         out.gpu_va = out.res->GetGPUVirtualAddress();
         if (keep_mapped && heap == D3D12_HEAP_TYPE_UPLOAD)
         {
            D3D12_RANGE none = { 0, 0 };
            if (FAILED(out.res->Map(0, &none, &out.mapped))) { out.Reset(); return false; }
         }
         return true;
      }

      bool CreateComputePipeline(const void* dxil_bytes, size_t dxil_size, ComPtr<ID3D12PipelineState>& out_pso)
      {
         if (!ready || !dxil_bytes || dxil_size == 0) return false;
         D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
         pd.pRootSignature = root_sig.Get();
         pd.CS = { dxil_bytes, dxil_size };
         return SUCCEEDED(dev12->CreateComputePipelineState(&pd, IID_PPV_ARGS(&out_pso)));
      }

      bool LoadComputePipelineFromFile(const std::filesystem::path& path, ComPtr<ID3D12PipelineState>& out_pso)
      {
         std::ifstream f(path, std::ios::binary | std::ios::ate);
         if (!f) return false;
         const auto sz = f.tellg();
         if (sz <= 0) return false;
         std::vector<uint8_t> buf(static_cast<size_t>(sz));
         f.seekg(0);
         if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) return false;
         return CreateComputePipeline(buf.data(), buf.size(), out_pso);
      }

      bool WaitForAllocator(uint32_t slot)
      {
         if (!CheckDeviceAlive()) return false;
         const uint64_t val = alloc_fence_val[slot];
         if (val == 0) return true;
         const ULONGLONG deadline = GetTickCount64() + 2000ull;
         while (fence12->GetCompletedValue() < val)
         {
            if (!CheckDeviceAlive()) return false;
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) return fence12->GetCompletedValue() >= val;
            const DWORD rem = DWORD(deadline - now < 2000ull ? deadline - now : 2000ull);
            if (FAILED(fence12->SetEventOnCompletion(val, fence_event))) return CheckDeviceAlive();
            WaitForSingleObject(fence_event, rem);
         }
         return true;
      }

      // Begins a D3D12 command batch (waits only if the ring-buffer slot from kFramesInFlight ago is still busy)
      bool BeginCommands()
      {
         if (!CheckDeviceAlive()) return false;
         frame_slot = (frame_slot + 1) % kFramesInFlight;
         if (!WaitForAllocator(frame_slot)) return false;
         if (FAILED(allocs[frame_slot]->Reset())) return false;
         if (FAILED(cmd12->Reset(allocs[frame_slot].Get(), nullptr))) return false;
         ID3D12DescriptorHeap* heaps[] = { srv_heap.Get() };
         cmd12->SetDescriptorHeaps(1, heaps);
         cmd12->SetComputeRootSignature(root_sig.Get());
         BindBindlessTable();
         return true;
      }

      D3D12_CPU_DESCRIPTOR_HANDLE BindlessCpuHandle(uint32_t slot) const
      {
         D3D12_CPU_DESCRIPTOR_HANDLE h = srv_heap->GetCPUDescriptorHandleForHeapStart();
         h.ptr += SIZE_T(kBindlessBase + slot) * srv_desc_size;
         return h;
      }

      D3D12_GPU_DESCRIPTOR_HANDLE BindlessTableGPU() const
      {
         D3D12_GPU_DESCRIPTOR_HANDLE h = srv_heap->GetGPUDescriptorHandleForHeapStart();
         h.ptr += UINT64(kBindlessBase) * srv_desc_size;
         return h;
      }

      void BindBindlessTable() const
      {
         if (cmd12 && srv_heap)
            cmd12->SetComputeRootDescriptorTable(4, BindlessTableGPU());
      }

      void WriteBindlessSRV(uint32_t slot, ID3D12Resource* tex, DXGI_FORMAT srv_fmt, uint32_t mip_levels)
      {
         if (!dev12 || !srv_heap || slot >= kMaxBindlessTex) return;
         D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
         d.Format = tex ? srv_fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
         d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
         d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
         d.Texture2D.MipLevels = tex ? (mip_levels > 0 ? mip_levels : 1u) : 1u;
         dev12->CreateShaderResourceView(tex, &d, BindlessCpuHandle(slot));
      }

      // Creates a DEFAULT Texture2D with full mip chain and records CopyTextureRegion + COPY_DEST -> NON_PIXEL_SHADER_RESOURCE
      // on cmd12 (100% legal on D3D12_COMMAND_LIST_TYPE_COMPUTE!). Caller keeps out_upload alive for kFramesInFlight frames.
      bool CreateAndUploadTexture2D(DXGI_FORMAT res_fmt, DXGI_FORMAT /*srv_fmt*/, uint32_t w, uint32_t h, const std::vector<MipSlice>& mips, ComPtr<ID3D12Resource>& out_tex, ComPtr<ID3D12Resource>& out_upload)
      {
         if (!ready || !dev12 || !cmd12 || w == 0 || h == 0 || mips.empty() || mips.size() > 16) return false;
         const UINT mip_count = UINT(mips.size());

         D3D12_RESOURCE_DESC td = {};
         td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
         td.Width = w;
         td.Height = h;
         td.DepthOrArraySize = 1;
         td.MipLevels = UINT16(mip_count);
         td.Format = res_fmt;
         td.SampleDesc.Count = 1;
         td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
         td.Flags = D3D12_RESOURCE_FLAG_NONE;

         D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[16] = {};
         UINT num_rows[16] = {};
         UINT64 row_sizes[16] = {};
         UINT64 total_bytes = 0;
         dev12->GetCopyableFootprints(&td, 0, mip_count, 0, layouts, num_rows, row_sizes, &total_bytes);
         if (total_bytes == 0) return false;

         D3D12_HEAP_PROPERTIES hp_def = {};
         hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
         ComPtr<ID3D12Resource> tex;
         if (FAILED(dev12->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex))))
            return false;

         D3D12_HEAP_PROPERTIES hp_up = {};
         hp_up.Type = D3D12_HEAP_TYPE_UPLOAD;
         D3D12_RESOURCE_DESC ud = {};
         ud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
         ud.Width = (total_bytes + 255ull) & ~255ull;
         ud.Height = 1;
         ud.DepthOrArraySize = 1;
         ud.MipLevels = 1;
         ud.Format = DXGI_FORMAT_UNKNOWN;
         ud.SampleDesc.Count = 1;
         ud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

         ComPtr<ID3D12Resource> up;
         if (FAILED(dev12->CreateCommittedResource(&hp_up, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up))))
            return false;

         void* mapped = nullptr;
         D3D12_RANGE none = { 0, 0 };
         if (FAILED(up->Map(0, &none, &mapped)) || !mapped) return false;
         auto* dst_base = static_cast<uint8_t*>(mapped);
         for (UINT m = 0; m < mip_count; m++)
         {
            const auto& ms = mips[m];
            const UINT rows = num_rows[m];
            const size_t copy_bytes = size_t(row_sizes[m]);
            const size_t dst_pitch = size_t(layouts[m].Footprint.RowPitch);
            const size_t src_pitch = size_t(ms.row_pitch);
            uint8_t* dst_mip = dst_base + layouts[m].Offset;
            for (UINT r = 0; r < rows; r++)
            {
               const size_t src_off = size_t(r) * src_pitch;
               const size_t avail = (src_off < ms.data.size()) ? (ms.data.size() - src_off) : 0;
               const size_t n = avail < copy_bytes ? avail : copy_bytes;
               if (n > 0) std::memcpy(dst_mip + size_t(r) * dst_pitch, ms.data.data() + src_off, n);
               if (n < copy_bytes) std::memset(dst_mip + size_t(r) * dst_pitch + n, 0, copy_bytes - n);
            }
         }
         up->Unmap(0, nullptr);

         for (UINT m = 0; m < mip_count; m++)
         {
            D3D12_TEXTURE_COPY_LOCATION dst_loc = {};
            dst_loc.pResource = tex.Get();
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = m;

            D3D12_TEXTURE_COPY_LOCATION src_loc = {};
            src_loc.pResource = up.Get();
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint = layouts[m];

            cmd12->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
         }

         D3D12_RESOURCE_BARRIER b = {};
         b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         b.Transition.pResource = tex.Get();
         b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
         b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
         cmd12->ResourceBarrier(1, &b);

         out_tex = std::move(tex);
         out_upload = std::move(up);
         return true;
      }

      // GPU-side D3D11 -> D3D12 fence handoff (must be called on D3D11 immediate context!)
      // Flushes D3D11 immediately so the GPU starts D3D11 work while CPU records cmd12.
      bool SyncD3D11ToD3D12(ID3D11DeviceContext* immediate_ctx)
      {
         if (!CheckDeviceAlive() || !immediate_ctx) return false;
         ComPtr<ID3D11DeviceContext4> ctx4;
         if (FAILED(immediate_ctx->QueryInterface(IID_PPV_ARGS(&ctx4)))) return false;
         const uint64_t val = ++fence_value;
         if (FAILED(ctx4->Signal(fence11.Get(), val))) return false;
         immediate_ctx->Flush();
         return SUCCEEDED(queue12->Wait(fence12.Get(), val));
      }

      // Submits recorded D3D12 work on queue12 and signals fence12 WITHOUT blocking D3D11 (allows async overlap!)
      bool ExecuteAndSignal(uint64_t& out_fence_val)
      {
         out_fence_val = 0;
         if (!CheckDeviceAlive()) return false;
         if (FAILED(cmd12->Close())) return false;
         ID3D12CommandList* lists[] = { cmd12.Get() };
         queue12->ExecuteCommandLists(1, lists);
         const uint64_t val = ++fence_value;
         if (FAILED(queue12->Signal(fence12.Get(), val))) return CheckDeviceAlive();
         alloc_fence_val[frame_slot] = val;
         out_fence_val = val;
         return true;
      }

      // GPU-side D3D12 -> D3D11 fence wait (paired with ExecuteAndSignal)
      bool WaitOnD3D11(ID3D11DeviceContext* immediate_ctx, uint64_t val)
      {
         if (!CheckDeviceAlive() || !immediate_ctx) return false;
         if (val == 0) return true;
         ComPtr<ID3D11DeviceContext4> ctx4;
         if (FAILED(immediate_ctx->QueryInterface(IID_PPV_ARGS(&ctx4)))) return false;
         if (FAILED(ctx4->Wait(fence11.Get(), val))) return false;
         immediate_ctx->Flush();
         return true;
      }

      // Submits recorded D3D12 work and performs immediate GPU-side D3D12 -> D3D11 fence handoff
      bool ExecuteAndSyncToD3D11(ID3D11DeviceContext* immediate_ctx)
      {
         uint64_t val = 0;
         if (!ExecuteAndSignal(val)) return false;
         return WaitOnD3D11(immediate_ctx, val);
      }

      // CPU wait for standalone tests / resource teardown / hot-reload; returns true iff GPU reached the fence
      bool FlushGPU(ID3D11DeviceContext* imm = nullptr)
      {
         if (imm) imm->Flush();
         if (!CheckDeviceAlive()) return false;
         const uint64_t val = ++fence_value;
         if (FAILED(queue12->Signal(fence12.Get(), val))) return false;
         const ULONGLONG deadline = GetTickCount64() + 5000ull;
         while (fence12->GetCompletedValue() < val)
         {
            if (!CheckDeviceAlive()) return false;
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) return fence12->GetCompletedValue() >= val;
            const DWORD rem = DWORD(deadline - now < 5000ull ? deadline - now : 5000ull);
            if (FAILED(fence12->SetEventOnCompletion(val, fence_event))) return CheckDeviceAlive();
            WaitForSingleObject(fence_event, rem);
         }
         return true;
      }

      D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle(uint32_t local_idx) const
      {
         D3D12_CPU_DESCRIPTOR_HANDLE h = srv_heap->GetCPUDescriptorHandleForHeapStart();
         h.ptr += SIZE_T(frame_slot * kDescPerFrame + local_idx) * srv_desc_size;
         return h;
      }

      D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle(uint32_t local_idx) const
      {
         D3D12_GPU_DESCRIPTOR_HANDLE h = srv_heap->GetGPUDescriptorHandleForHeapStart();
         h.ptr += UINT64(frame_slot * kDescPerFrame + local_idx) * srv_desc_size;
         return h;
      }

      void Transition(ID3D12Resource* res, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES target)
      {
         if (!res || cur == target) return;
         D3D12_RESOURCE_BARRIER b = {};
         b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         b.Transition.pResource = res;
         b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         b.Transition.StateBefore = cur;
         b.Transition.StateAfter = target;
         cmd12->ResourceBarrier(1, &b);
         cur = target;
      }

      void UAVBarrier(ID3D12Resource* res = nullptr)
      {
         D3D12_RESOURCE_BARRIER b = {};
         b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
         b.UAV.pResource = res;
         cmd12->ResourceBarrier(1, &b);
      }
   };
}
