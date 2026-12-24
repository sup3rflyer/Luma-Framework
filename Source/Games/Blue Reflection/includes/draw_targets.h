#pragma once

// Shared lazily-populated render target cache for a single draw call in OnDrawOrDispatch,
// avoiding redundant OMGetRenderTargets / GetResource calls across HDROutput, OpaqueAlpha, and UnormRange.
struct DrawTargets
{
   com_array<ID3D11RenderTargetView, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs;
   com_array<ID3D11Resource, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> resources;
   com_ptr<ID3D11DepthStencilView> dsv;
   UINT max_slot = 0; // One past the highest non-null RTV slot
   UINT active_count = 0;
   bool loaded = false;

   void Load(ID3D11DeviceContext* context)
   {
      if (loaded) return;
      loaded = true;
      context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
      for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
      {
         if (rtvs[i])
         {
            rtvs[i]->GetResource(&resources[i]);
            max_slot = i + 1;
            active_count++;
         }
      }
   }

   bool IsSingleTarget() const
   {
      return rtvs[0] != nullptr && active_count == 1;
   }
};
