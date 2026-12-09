/**************************************************************************
 *
 * Copyright 2012-2021 VMware, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDERS, AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 **************************************************************************/

/*
 * Device.cpp --
 *    Functions that provide the 3D device functionality.
 */


#include "Draw.h"
#include "DxgiFns.h"
#include "InputAssembly.h"
#include "OutputMerger.h"
#include "Query.h"
#include "Rasterizer.h"
#include "Resource.h"
#include "Shader.h"
#include "State.h"
#include "Format.h"

#include <float.h>

#include "Debug.h"

#include "util/u_sampler.h"
#include "util/u_framebuffer.h"

#include <stddef.h>
#include <vector>

EXTERN_C struct pipe_screen *
d3d10_create_screen(void *adapter, void *device, const void *callbacks);

EXTERN_C void *
d3d10_get_present_context(struct pipe_screen *screen);


static void APIENTRY DestroyDevice(D3D10DDI_HDEVICE hDevice);
static void APIENTRY RelocateDeviceFuncs(D3D10DDI_HDEVICE hDevice,
                                __in struct D3D10DDI_DEVICEFUNCS *pDeviceFunctions);
#if SUPPORT_D3D10_1
static void APIENTRY RelocateDeviceFuncs1(D3D10DDI_HDEVICE hDevice,
                                __in struct D3D10_1DDI_DEVICEFUNCS *pDeviceFunctions);
#endif
#if SUPPORT_D3D11
static void APIENTRY RelocateDeviceFuncs11(D3D10DDI_HDEVICE hDevice,
                                __in struct D3D11DDI_DEVICEFUNCS *pDeviceFunctions);
static void APIENTRY SetRenderTargets11(
   D3D10DDI_HDEVICE hDevice,
   const D3D10DDI_HRENDERTARGETVIEW *phRenderTargetView,
   UINT RTargets, UINT ClearTargets,
   D3D10DDI_HDEPTHSTENCILVIEW hDepthStencilView,
   const D3D11DDI_HUNORDEREDACCESSVIEW *phUnorderedAccessView,
   const UINT *pUAVInitialCounts,
   UINT UAVStartSlot, UINT NumUAVs, UINT UAVRangeStart, UINT UAVRangeSize);
static SIZE_T APIENTRY CalcPrivateResourceSize11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATERESOURCE *pCreateResource);
static void APIENTRY CreateResource11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATERESOURCE *pCreateResource,
   D3D10DDI_HRESOURCE hResource, D3D10DDI_HRTRESOURCE hRTResource);
static SIZE_T APIENTRY CalcPrivateShaderResourceViewSize11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATESHADERRESOURCEVIEW *pCreateShaderResourceView);
static void APIENTRY CreateShaderResourceView11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATESHADERRESOURCEVIEW *pCreateShaderResourceView,
   D3D10DDI_HSHADERRESOURCEVIEW hShaderResourceView,
   D3D10DDI_HRTSHADERRESOURCEVIEW hRTShaderResourceView);
static SIZE_T APIENTRY CalcPrivateDepthStencilViewSize11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *pCreateDepthStencilView);
static void APIENTRY CreateDepthStencilView11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *pCreateDepthStencilView,
   D3D10DDI_HDEPTHSTENCILVIEW hDepthStencilView,
   D3D10DDI_HRTDEPTHSTENCILVIEW hRTDepthStencilView);
static SIZE_T APIENTRY CalcPrivateGeometryShaderWithStreamOutput11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pCreateData,
   const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures);
static void APIENTRY CreateGeometryShaderWithStreamOutput11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pCreateData,
   D3D10DDI_HSHADER hShader, D3D10DDI_HRTSHADER hRTShader,
   const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures);
static void APIENTRY SetResourceMinLOD(
   D3D10DDI_HDEVICE hDevice,
   D3D10DDI_HRESOURCE hResource,
   FLOAT MinLOD);
#endif
static void APIENTRY Flush(D3D10DDI_HDEVICE hDevice);
static void APIENTRY CheckFormatSupport(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format,
                               __out UINT *pFormatCaps);
static void APIENTRY CheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDevice,
                                          DXGI_FORMAT Format,
                                          UINT SampleCount,
                                          __out UINT *pNumQualityLevels);
static void APIENTRY SetTextFilterSize(D3D10DDI_HDEVICE hDevice, UINT Width, UINT Height);


#if SUPPORT_D3D11
static D3D10DDIARG_CREATERESOURCE
ResourceArgs10(const D3D11DDIARG_CREATERESOURCE *pCreateResource)
{
   D3D10DDIARG_CREATERESOURCE args = {};
   args.pMipInfoList = pCreateResource->pMipInfoList;
   args.pInitialDataUP = pCreateResource->pInitialDataUP;
   args.ResourceDimension = pCreateResource->ResourceDimension;
   args.Usage = pCreateResource->Usage;
   args.BindFlags = pCreateResource->BindFlags;
   args.MapFlags = pCreateResource->MapFlags;
   args.MiscFlags = pCreateResource->MiscFlags;
   args.Format = pCreateResource->Format;
   args.SampleDesc = pCreateResource->SampleDesc;
   args.MipLevels = pCreateResource->MipLevels;
   args.ArraySize = pCreateResource->ArraySize;
   args.pPrimaryDesc = pCreateResource->pPrimaryDesc;
   return args;
}


static D3D10_1DDIARG_CREATESHADERRESOURCEVIEW
ShaderResourceViewArgs10_1(
   const D3D11DDIARG_CREATESHADERRESOURCEVIEW *pCreateShaderResourceView)
{
   D3D10_1DDIARG_CREATESHADERRESOURCEVIEW args = {};
   args.hDrvResource = pCreateShaderResourceView->hDrvResource;
   args.Format = pCreateShaderResourceView->Format;
   args.ResourceDimension = pCreateShaderResourceView->ResourceDimension;

   switch (args.ResourceDimension) {
   case D3D10DDIRESOURCE_BUFFER:
      args.Buffer = pCreateShaderResourceView->Buffer;
      break;
   case D3D10DDIRESOURCE_TEXTURE1D:
      args.Tex1D = pCreateShaderResourceView->Tex1D;
      break;
   case D3D10DDIRESOURCE_TEXTURE2D:
      args.Tex2D = pCreateShaderResourceView->Tex2D;
      break;
   case D3D10DDIRESOURCE_TEXTURE3D:
      args.Tex3D = pCreateShaderResourceView->Tex3D;
      break;
   case D3D10DDIRESOURCE_TEXTURECUBE:
      args.TexCube = pCreateShaderResourceView->TexCube;
      break;
   default:
      break;
   }

   return args;
}


static D3D10DDIARG_CREATEDEPTHSTENCILVIEW
DepthStencilViewArgs10(
   const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *pCreateDepthStencilView)
{
   D3D10DDIARG_CREATEDEPTHSTENCILVIEW args = {};
   args.hDrvResource = pCreateDepthStencilView->hDrvResource;
   args.Format = pCreateDepthStencilView->Format;
   args.ResourceDimension = pCreateDepthStencilView->ResourceDimension;

   switch (args.ResourceDimension) {
   case D3D10DDIRESOURCE_TEXTURE1D:
      args.Tex1D = pCreateDepthStencilView->Tex1D;
      break;
   case D3D10DDIRESOURCE_TEXTURE2D:
      args.Tex2D = pCreateDepthStencilView->Tex2D;
      break;
   case D3D10DDIRESOURCE_TEXTURECUBE:
      args.TexCube = pCreateDepthStencilView->TexCube;
      break;
   default:
      break;
   }

   return args;
}


static bool
GeometryShaderWithStreamOutputIsD3D10Compatible(
   const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pCreateData)
{
   if ((pCreateData->NumEntries && !pCreateData->pOutputStreamDecl) ||
       (pCreateData->NumStrides && !pCreateData->BufferStridesInBytes))
      return false;

   if (pCreateData->NumStrides > PIPE_MAX_SO_BUFFERS ||
       (pCreateData->RasterizedStream != 0 &&
        pCreateData->RasterizedStream != D3D11_SO_NO_RASTERIZED_STREAM))
      return false;

   for (UINT i = 0; i < pCreateData->NumEntries; ++i) {
      if (pCreateData->pOutputStreamDecl[i].Stream != 0)
         return false;
   }

   return true;
}
#endif


/*
 * ----------------------------------------------------------------------
 *
 * CalcPrivateDeviceSize --
 *
 *    The CalcPrivateDeviceSize function determines the size of a memory
 *    region that the user-mode display driver requires from the Microsoft
 *    Direct3D runtime to store frequently-accessed data.
 *
 * ----------------------------------------------------------------------
 */

#if SUPPORT_D3D11
/*
 * The D3D11.1 dispatch table changes the argument shape of a few D3D11 entries;
 * these adapters convert to the D3D11 shapes the frontend already implements.
 */
class StageSignatures10
{
public:
   explicit StageSignatures10(const D3D11_1DDIARG_STAGE_IO_SIGNATURES *pSignatures)
      : present(pSignatures != NULL)
   {
      memset(&args, 0, sizeof args);
      if (!pSignatures)
         return;
      Copy(pSignatures->pInputSignature, pSignatures->NumInputSignatureEntries, input);
      Copy(pSignatures->pOutputSignature, pSignatures->NumOutputSignatureEntries, output);
      args.pInputSignature = input.empty() ? NULL : input.data();
      args.NumInputSignatureEntries = (UINT)input.size();
      args.pOutputSignature = output.empty() ? NULL : output.data();
      args.NumOutputSignatureEntries = (UINT)output.size();
   }

   explicit StageSignatures10(const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *pSignatures)
      : present(pSignatures != NULL)
   {
      memset(&args, 0, sizeof args);
      memset(&tessellation, 0, sizeof tessellation);
      if (!pSignatures)
         return;
      Copy(pSignatures->pInputSignature, pSignatures->NumInputSignatureEntries, input);
      Copy(pSignatures->pOutputSignature, pSignatures->NumOutputSignatureEntries, output);
      Copy(pSignatures->pPatchConstantSignature, pSignatures->NumPatchConstantSignatureEntries, patch);
      tessellation.pInputSignature = input.empty() ? NULL : input.data();
      tessellation.NumInputSignatureEntries = (UINT)input.size();
      tessellation.pOutputSignature = output.empty() ? NULL : output.data();
      tessellation.NumOutputSignatureEntries = (UINT)output.size();
      tessellation.pPatchConstantSignature = patch.empty() ? NULL : patch.data();
      tessellation.NumPatchConstantSignatureEntries = (UINT)patch.size();
   }

   const D3D10DDIARG_STAGE_IO_SIGNATURES *Stage() const { return present ? &args : NULL; }
   const D3D11DDIARG_TESSELLATION_IO_SIGNATURES *Tessellation() const { return present ? &tessellation : NULL; }

private:
   static void Copy(const D3D11_1DDIARG_SIGNATURE_ENTRY2 *pEntries, UINT Count,
                    std::vector<D3D10DDIARG_SIGNATURE_ENTRY> &out)
   {
      if (!pEntries)
         Count = 0;
      out.resize(Count);
      for (UINT i = 0; i < Count; ++i) {
         out[i].SystemValue = pEntries[i].SystemValue;
         out[i].Register = pEntries[i].Register;
         out[i].Mask = pEntries[i].Mask;
      }
   }

   bool present;
   std::vector<D3D10DDIARG_SIGNATURE_ENTRY> input, output, patch;
   D3D10DDIARG_STAGE_IO_SIGNATURES args;
   D3D11DDIARG_TESSELLATION_IO_SIGNATURES tessellation;
};


static SIZE_T APIENTRY
CalcPrivateShaderSize11_1(D3D10DDI_HDEVICE hDevice, const UINT *pCode,
                          const D3D11_1DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   return CalcPrivateShaderSize(hDevice, pCode, signatures.Stage());
}


static void APIENTRY
CreateVertexShader11_1(D3D10DDI_HDEVICE hDevice, const UINT *pCode, D3D10DDI_HSHADER hShader,
                       D3D10DDI_HRTSHADER hRTShader,
                       const D3D11_1DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   CreateVertexShader(hDevice, pCode, hShader, hRTShader, signatures.Stage());
}


static void APIENTRY
CreateGeometryShader11_1(D3D10DDI_HDEVICE hDevice, const UINT *pCode, D3D10DDI_HSHADER hShader,
                         D3D10DDI_HRTSHADER hRTShader,
                         const D3D11_1DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   CreateGeometryShader(hDevice, pCode, hShader, hRTShader, signatures.Stage());
}


static void APIENTRY
CreatePixelShader11_1(D3D10DDI_HDEVICE hDevice, const UINT *pCode, D3D10DDI_HSHADER hShader,
                      D3D10DDI_HRTSHADER hRTShader,
                      const D3D11_1DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   CreatePixelShader(hDevice, pCode, hShader, hRTShader, signatures.Stage());
}


static SIZE_T APIENTRY
CalcPrivateGeometryShaderWithStreamOutput11_1(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pCreateData,
   const D3D11_1DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   return CalcPrivateGeometryShaderWithStreamOutput11(hDevice, pCreateData, signatures.Stage());
}


static void APIENTRY
CreateGeometryShaderWithStreamOutput11_1(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pCreateData,
   D3D10DDI_HSHADER hShader, D3D10DDI_HRTSHADER hRTShader,
   const D3D11_1DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   CreateGeometryShaderWithStreamOutput11(hDevice, pCreateData, hShader, hRTShader,
                                          signatures.Stage());
}


static SIZE_T APIENTRY
CalcPrivateTessellationShaderSize11_1(D3D10DDI_HDEVICE hDevice, const UINT *pCode,
                                      const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   return CalcPrivateTessellationShaderSize(hDevice, pCode, signatures.Tessellation());
}


static void APIENTRY
CreateHullShader11_1(D3D10DDI_HDEVICE hDevice, const UINT *pCode, D3D10DDI_HSHADER hShader,
                     D3D10DDI_HRTSHADER hRTShader,
                     const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   CreateHullShader(hDevice, pCode, hShader, hRTShader, signatures.Tessellation());
}


static void APIENTRY
CreateDomainShader11_1(D3D10DDI_HDEVICE hDevice, const UINT *pCode, D3D10DDI_HSHADER hShader,
                       D3D10DDI_HRTSHADER hRTShader,
                       const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *pSignatures)
{
   StageSignatures10 signatures(pSignatures);
   CreateDomainShader(hDevice, pCode, hShader, hRTShader, signatures.Tessellation());
}


static D3D10_DDI_RASTERIZER_DESC
RasterizerDesc10(const D3D11_1_DDI_RASTERIZER_DESC *pDesc)
{
   D3D10_DDI_RASTERIZER_DESC desc;
   desc.FillMode = pDesc->FillMode;
   desc.CullMode = pDesc->CullMode;
   desc.FrontCounterClockwise = pDesc->FrontCounterClockwise;
   desc.DepthBias = pDesc->DepthBias;
   desc.DepthBiasClamp = pDesc->DepthBiasClamp;
   desc.SlopeScaledDepthBias = pDesc->SlopeScaledDepthBias;
   desc.DepthClipEnable = pDesc->DepthClipEnable;
   desc.ScissorEnable = pDesc->ScissorEnable;
   desc.MultisampleEnable = pDesc->MultisampleEnable;
   desc.AntialiasedLineEnable = pDesc->AntialiasedLineEnable;
   return desc;
}


static SIZE_T APIENTRY
CalcPrivateRasterizerStateSize11_1(D3D10DDI_HDEVICE hDevice,
                                   const D3D11_1_DDI_RASTERIZER_DESC *pDesc)
{
   D3D10_DDI_RASTERIZER_DESC desc = RasterizerDesc10(pDesc);
   return CalcPrivateRasterizerStateSize(hDevice, &desc);
}


static void APIENTRY
CreateRasterizerState11_1(D3D10DDI_HDEVICE hDevice, const D3D11_1_DDI_RASTERIZER_DESC *pDesc,
                          D3D10DDI_HRASTERIZERSTATE hRasterizerState,
                          D3D10DDI_HRTRASTERIZERSTATE hRTRasterizerState)
{
   D3D10_DDI_RASTERIZER_DESC desc = RasterizerDesc10(pDesc);
   /* FIXME: ForcedSampleCount rasterizes at the render target's own sample count */
   CreateRasterizerState(hDevice, &desc, hRasterizerState, hRTRasterizerState);
}


static void APIENTRY
ResourceUpdateSubResourceUP11_1(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                                UINT DstSubResource, const D3D10_DDI_BOX *pDstBox,
                                const VOID *pSysMemUP, UINT RowPitch, UINT DepthPitch,
                                UINT CopyFlags)
{
   /* NO_OVERWRITE and DISCARD only relax ordering; a full update honours both. */
   ResourceUpdateSubResourceUP(hDevice, hResource, DstSubResource, pDstBox, pSysMemUP,
                               RowPitch, DepthPitch);
}


static void APIENTRY
ResourceCopyRegion11_1(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDstResource,
                       UINT DstSubResource, UINT DstX, UINT DstY, UINT DstZ,
                       D3D10DDI_HRESOURCE hSrcResource, UINT SrcSubResource,
                       const D3D10_DDI_BOX *pSrcBox, UINT CopyFlags)
{
   ResourceCopyRegion(hDevice, hDstResource, DstSubResource, DstX, DstY, DstZ,
                      hSrcResource, SrcSubResource, pSrcBox);
}


static BOOL APIENTRY
Flush11_1(D3D10DDI_HDEVICE hDevice, UINT FlushFlags)
{
   Flush(hDevice);
   return TRUE;
}


static void APIENTRY
RelocateDeviceFuncs11_1(D3D10DDI_HDEVICE hDevice,
                        struct D3D11_1DDI_DEVICEFUNCS *pDeviceFunctions)
{
   LOG_ENTRYPOINT();
}


static void APIENTRY
Discard11_1(D3D10DDI_HDEVICE hDevice, D3D11DDI_HANDLETYPE HandleType, VOID *hResourceOrView,
            const D3D10_DDI_RECT *pRects, UINT NumRects)
{
   /* Discarded contents are undefined, so keeping them is a valid discard. */
}


static void APIENTRY
AssignDebugBinary11_1(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader,
                      UINT uBinarySize, const VOID *pBinary)
{
}


static void APIENTRY
CheckDirectFlipSupport11_1(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource1,
                           D3D10DDI_HRESOURCE hResource2, UINT CheckDirectFlipFlags,
                           BOOL *pSupported)
{
   *pSupported = FALSE;
}


static void APIENTRY
ClearView11_1(D3D10DDI_HDEVICE hDevice, D3D11DDI_HANDLETYPE viewType, VOID *hView,
              const FLOAT Color[4], const D3D10_DDI_RECT *pRects, UINT NumRects)
{
   LOG_ENTRYPOINT();

   if (viewType == D3D10DDI_HT_RENDERTARGETVIEW) {
      D3D10DDI_HRENDERTARGETVIEW hRTV = { hView };
      ClearRenderTargetViewRects(hDevice, hRTV, Color, pRects, NumRects);
   } else if (viewType == D3D11DDI_HT_UNORDEREDACCESSVIEW && !NumRects) {
      D3D11DDI_HUNORDEREDACCESSVIEW hUAV = { hView };
      ClearUnorderedAccessViewFloat(hDevice, hUAV, Color);
   } else {
      /* TODO: clear rectangles of an unordered access view */
   }
}


static void
FillDeviceFuncs11_1(D3D11_1DDI_DEVICEFUNCS *d, const D3D11DDI_DEVICEFUNCS *s)
{
#define SAME(Name) d->pfn##Name = s->pfn##Name
   SAME(PsSetShaderResources); SAME(PsSetShader); SAME(PsSetSamplers); SAME(VsSetShader);
   SAME(DrawIndexed); SAME(Draw); SAME(DynamicIABufferMapNoOverwrite); SAME(DynamicIABufferUnmap);
   SAME(DynamicConstantBufferMapDiscard); SAME(DynamicIABufferMapDiscard);
   SAME(DynamicConstantBufferUnmap); SAME(IaSetInputLayout); SAME(IaSetVertexBuffers);
   SAME(IaSetIndexBuffer); SAME(DrawIndexedInstanced); SAME(DrawInstanced);
   SAME(DynamicResourceMapDiscard); SAME(DynamicResourceUnmap); SAME(GsSetShader);
   SAME(IaSetTopology); SAME(StagingResourceMap); SAME(StagingResourceUnmap);
   SAME(VsSetShaderResources); SAME(VsSetSamplers); SAME(GsSetShaderResources); SAME(GsSetSamplers);
   SAME(SetRenderTargets); SAME(ShaderResourceViewReadAfterWriteHazard);
   SAME(ResourceReadAfterWriteHazard); SAME(SetBlendState); SAME(SetDepthStencilState);
   SAME(SetRasterizerState); SAME(QueryEnd); SAME(QueryBegin); SAME(SoSetTargets); SAME(DrawAuto);
   SAME(SetViewports); SAME(SetScissorRects); SAME(ClearRenderTargetView);
   SAME(ClearDepthStencilView); SAME(SetPredication); SAME(QueryGetData); SAME(GenMips);
   SAME(ResourceCopy); SAME(ResourceResolveSubresource); SAME(ResourceMap); SAME(ResourceUnmap);
   SAME(ResourceIsStagingBusy); SAME(CalcPrivateResourceSize); SAME(CalcPrivateOpenedResourceSize);
   SAME(CreateResource); SAME(OpenResource); SAME(DestroyResource);
   SAME(CalcPrivateShaderResourceViewSize); SAME(CreateShaderResourceView);
   SAME(DestroyShaderResourceView); SAME(CalcPrivateRenderTargetViewSize);
   SAME(CreateRenderTargetView); SAME(DestroyRenderTargetView); SAME(CalcPrivateDepthStencilViewSize);
   SAME(CreateDepthStencilView); SAME(DestroyDepthStencilView); SAME(CalcPrivateElementLayoutSize);
   SAME(CreateElementLayout); SAME(DestroyElementLayout); SAME(DestroyBlendState);
   SAME(CalcPrivateDepthStencilStateSize); SAME(CreateDepthStencilState);
   SAME(DestroyDepthStencilState); SAME(DestroyRasterizerState); SAME(DestroyShader);
   SAME(CalcPrivateSamplerSize); SAME(CreateSampler); SAME(DestroySampler); SAME(CalcPrivateQuerySize);
   SAME(CreateQuery); SAME(DestroyQuery); SAME(CheckFormatSupport); SAME(CheckMultisampleQualityLevels);
   SAME(CheckCounterInfo); SAME(CheckCounter); SAME(DestroyDevice); SAME(SetTextFilterSize);
   SAME(ResourceConvert); SAME(DrawIndexedInstancedIndirect); SAME(DrawInstancedIndirect);
   SAME(CommandListExecute); SAME(HsSetShaderResources); SAME(HsSetShader); SAME(HsSetSamplers);
   SAME(DsSetShaderResources); SAME(DsSetShader); SAME(DsSetSamplers);
   SAME(CheckDeferredContextHandleSizes); SAME(CalcDeferredContextHandleSize);
   SAME(CalcPrivateDeferredContextSize); SAME(CreateDeferredContext); SAME(AbandonCommandList);
   SAME(CalcPrivateCommandListSize); SAME(CreateCommandList); SAME(DestroyCommandList);
   SAME(PsSetShaderWithIfaces); SAME(VsSetShaderWithIfaces); SAME(GsSetShaderWithIfaces);
   SAME(HsSetShaderWithIfaces); SAME(DsSetShaderWithIfaces); SAME(CsSetShaderWithIfaces);
   SAME(CreateComputeShader); SAME(CsSetShader); SAME(CsSetShaderResources); SAME(CsSetSamplers);
   SAME(CalcPrivateUnorderedAccessViewSize); SAME(CreateUnorderedAccessView);
   SAME(DestroyUnorderedAccessView); SAME(ClearUnorderedAccessViewUint);
   SAME(ClearUnorderedAccessViewFloat); SAME(CsSetUnorderedAccessViews); SAME(Dispatch);
   SAME(DispatchIndirect); SAME(SetResourceMinLOD); SAME(CopyStructureCount); SAME(RecycleCommandList);
   SAME(RecycleCreateCommandList); SAME(RecycleCreateDeferredContext); SAME(RecycleDestroyCommandList);
#undef SAME

   d->pfnDefaultConstantBufferUpdateSubresourceUP = ResourceUpdateSubResourceUP11_1;
   d->pfnResourceUpdateSubresourceUP = ResourceUpdateSubResourceUP11_1;
   d->pfnResourceCopyRegion = ResourceCopyRegion11_1;
   d->pfnResourceConvertRegion = ResourceCopyRegion11_1;
   d->pfnVsSetConstantBuffers = VsSetConstantBuffers1;
   d->pfnPsSetConstantBuffers = PsSetConstantBuffers1;
   d->pfnGsSetConstantBuffers = GsSetConstantBuffers1;
   d->pfnHsSetConstantBuffers = HsSetConstantBuffers1;
   d->pfnDsSetConstantBuffers = DsSetConstantBuffers1;
   d->pfnCsSetConstantBuffers = CsSetConstantBuffers1;
   d->pfnFlush = Flush11_1;
   d->pfnRelocateDeviceFuncs = RelocateDeviceFuncs11_1;
   d->pfnCalcPrivateBlendStateSize = CalcPrivateBlendStateSize11_1;
   d->pfnCreateBlendState = CreateBlendState11_1;
   d->pfnCalcPrivateRasterizerStateSize = CalcPrivateRasterizerStateSize11_1;
   d->pfnCreateRasterizerState = CreateRasterizerState11_1;
   d->pfnCalcPrivateShaderSize = CalcPrivateShaderSize11_1;
   d->pfnCreateVertexShader = CreateVertexShader11_1;
   d->pfnCreateGeometryShader = CreateGeometryShader11_1;
   d->pfnCreatePixelShader = CreatePixelShader11_1;
   d->pfnCalcPrivateGeometryShaderWithStreamOutput = CalcPrivateGeometryShaderWithStreamOutput11_1;
   d->pfnCreateGeometryShaderWithStreamOutput = CreateGeometryShaderWithStreamOutput11_1;
   d->pfnCreateHullShader = CreateHullShader11_1;
   d->pfnCreateDomainShader = CreateDomainShader11_1;
   d->pfnCalcPrivateTessellationShaderSize = CalcPrivateTessellationShaderSize11_1;
   d->pfnDiscard = Discard11_1;
   d->pfnAssignDebugBinary = AssignDebugBinary11_1;
   d->pfnDynamicConstantBufferMapNoOverwrite = s->pfnDynamicIABufferMapNoOverwrite;
   d->pfnCheckDirectFlipSupport = CheckDirectFlipSupport11_1;
   d->pfnClearView = ClearView11_1;
}
#endif


SIZE_T APIENTRY
CalcPrivateDeviceSize(D3D10DDI_HADAPTER hAdapter,                          // IN
                      __in const D3D10DDIARG_CALCPRIVATEDEVICESIZE *pData) // IN
{
   return sizeof(Device);
}

/*
 * ----------------------------------------------------------------------
 *
 * CreateDevice --
 *
 *    The CreateDevice function creates a graphics context that is
 *    referenced in subsequent calls.
 *
 * ----------------------------------------------------------------------
 */

HRESULT APIENTRY
CreateDevice(D3D10DDI_HADAPTER hAdapter,                 // IN
             __in D3D10DDIARG_CREATEDEVICE *pCreateData) // IN
{
   LOG_ENTRYPOINT();

   bool isD3D11 = false;
   bool isD3D11_1 = false;
#if SUPPORT_D3D11
   D3D11DDI_DEVICEFUNCS funcs11;
#endif

   if (0) {
      DebugPrintf("hAdapter = %p\n", hAdapter);
      DebugPrintf("pKTCallbacks = %p\n", pCreateData->pKTCallbacks);
      DebugPrintf("p10_1DeviceFuncs = %p\n", pCreateData->p10_1DeviceFuncs);
      DebugPrintf("hDrvDevice = %p\n", pCreateData->hDrvDevice);
      DebugPrintf("DXGIBaseDDI = %p\n", pCreateData->DXGIBaseDDI);
      DebugPrintf("hRTCoreLayer = %p\n", pCreateData->hRTCoreLayer);
      DebugPrintf("pUMCallbacks = %p\n", pCreateData->pUMCallbacks);
   }

   switch (pCreateData->Interface) {
   case D3D10_0_DDI_INTERFACE_VERSION:
   case D3D10_0_x_DDI_INTERFACE_VERSION:
   case D3D10_0_7_DDI_INTERFACE_VERSION:
#if SUPPORT_D3D10_1
   case D3D10_1_DDI_INTERFACE_VERSION:
   case D3D10_1_x_DDI_INTERFACE_VERSION:
   case D3D10_1_7_DDI_INTERFACE_VERSION:
#endif
      break;
#if SUPPORT_D3D11
   case D3D11_0_DDI_INTERFACE_VERSION:
   case D3D11_0_7_DDI_INTERFACE_VERSION:
      isD3D11 = true;
      break;
   case D3D11_1_DDI_INTERFACE_VERSION:
      isD3D11 = true;
      isD3D11_1 = true;
      break;
#endif
   default:
      DebugPrintf("%s: unsupported interface version 0x%08x\n",
                  __func__, pCreateData->Interface);
      return E_FAIL;
   }

   Adapter *pAdapter = CastAdapter(hAdapter);

   Device *pDevice = CastDevice(pCreateData->hDrvDevice);
   memset(pDevice, 0, sizeof *pDevice);
   pDevice->sample_mask = ~0u;

   pDevice->hRTCoreLayer = pCreateData->hRTCoreLayer;
   pDevice->hDevice = (HANDLE)pCreateData->hRTDevice.handle;
   pDevice->KTCallbacks = *pCreateData->pKTCallbacks;
   pDevice->UMCallbacks = *pCreateData->pUMCallbacks;
   pDevice->pDXGIBaseCallbacks = pCreateData->DXGIBaseDDI.pDXGIBaseCallbacks;

   struct pipe_screen *screen =
      d3d10_create_screen(pAdapter->hAdapter, pDevice->hDevice,
                          &pDevice->KTCallbacks);
   if (!screen)
      return E_FAIL;
   pDevice->screen = screen;
   pDevice->hContext = d3d10_get_present_context(screen);

   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
   if (!pipe) {
      screen->destroy(screen);
      pDevice->screen = NULL;
      return E_FAIL;
   }
   pDevice->pipe = pipe;
   pDevice->cso = cso_create_context(pipe, CSO_NO_USER_VERTEX_BUFFERS |
                                            CSO_NO_64B_VERTEX_BUFFERS);
   if (!pDevice->cso) {
      pipe->destroy(pipe);
      pDevice->pipe = NULL;
      screen->destroy(screen);
      pDevice->screen = NULL;
      return E_OUTOFMEMORY;
   }

   pDevice->empty_vs = CreateEmptyShader(pDevice, MESA_SHADER_VERTEX);
   pDevice->empty_fs = CreateEmptyShader(pDevice, MESA_SHADER_FRAGMENT);

   pipe->bind_vs_state(pipe, pDevice->empty_vs);
   pipe->bind_fs_state(pipe, pDevice->empty_fs);

   const FLOAT default_blend_factor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
   const D3D10DDI_HBLENDSTATE default_blend = {};
   const D3D10DDI_HDEPTHSTENCILSTATE default_depth_stencil = {};
   const D3D10DDI_HRASTERIZERSTATE default_rasterizer = {};

   SetBlendState(pCreateData->hDrvDevice, default_blend,
                 default_blend_factor, ~0u);
   SetDepthStencilState(pCreateData->hDrvDevice, default_depth_stencil, 0);
   SetRasterizerState(pCreateData->hDrvDevice, default_rasterizer);

   struct pipe_sampler_state default_sampler;
   memset(&default_sampler, 0, sizeof default_sampler);
   default_sampler.seamless_cube_map = 1;
   default_sampler.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   default_sampler.wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   default_sampler.wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   default_sampler.min_img_filter = PIPE_TEX_FILTER_LINEAR;
   default_sampler.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
   default_sampler.min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR;
   default_sampler.min_lod = -FLT_MAX;
   default_sampler.max_lod = FLT_MAX;
   default_sampler.border_color.f[0] = 1.0f;
   default_sampler.border_color.f[1] = 1.0f;
   default_sampler.border_color.f[2] = 1.0f;
   default_sampler.border_color.f[3] = 1.0f;
   pDevice->default_sampler_state = pipe->create_sampler_state(pipe, &default_sampler);

   if (!pDevice->default_blend_state ||
       !pDevice->default_depth_stencil_state ||
       !pDevice->default_rasterizer_state ||
       !pDevice->default_sampler_state) {
      DestroyDevice(pCreateData->hDrvDevice);
      return E_OUTOFMEMORY;
   }

   for (unsigned stage = 0; stage < MESA_SHADER_STAGES; ++stage) {
      const unsigned max_samplers = MIN2(screen->shader_caps[stage].max_texture_samplers,
                                         PIPE_MAX_SAMPLERS);
      void *samplers[PIPE_MAX_SAMPLERS];

      for (unsigned i = 0; i < max_samplers; ++i)
         samplers[i] = pDevice->default_sampler_state;
      if (max_samplers && pipe->bind_sampler_states)
         pipe->bind_sampler_states(pipe, (mesa_shader_stage)stage, 0, max_samplers, samplers);
   }

   pDevice->max_dual_source_render_targets =
         screen->caps.max_dual_source_render_targets;
   pDevice->velems_changed = TRUE;
   pDevice->zero_vertex_buffer = pipe_buffer_create(pipe->screen,
                                                    PIPE_BIND_VERTEX_BUFFER,
                                                    PIPE_USAGE_IMMUTABLE,
                                                    4096);
   if (pDevice->zero_vertex_buffer) {
      static const uint8_t zeros[4096] = {};
      pipe_buffer_write(pipe, pDevice->zero_vertex_buffer, 0, sizeof zeros,
                        zeros);
      for (unsigned i = 0; i < PIPE_MAX_ATTRIBS; ++i) {
         pipe_resource_reference(&pDevice->vertex_buffers[i].buffer.resource,
                                 pDevice->zero_vertex_buffer);
      }
      pDevice->vbuffers_changed = TRUE;
   }

   pDevice->draw_so_target = NULL;

   if (0) {
      DebugPrintf("pDevice = %p\n", pDevice);
   }

   st_debug_parse();

   /*
    * Fill in the D3D10 DDI functions
    */
#if SUPPORT_D3D11
   static_assert(sizeof(D3D10DDI_DEVICEFUNCS) ==
                 offsetof(D3D11DDI_DEVICEFUNCS, pfnResourceConvert),
                 "D3D11 core dispatch must retain the D3D10 table prefix");
   D3D11DDI_DEVICEFUNCS *p11Target = NULL;
   if (isD3D11) {
      p11Target = isD3D11_1 ? &funcs11 : pCreateData->p11DeviceFuncs;
      memset(p11Target, 0, sizeof(*p11Target));
   }
   D3D10DDI_DEVICEFUNCS *pDeviceFuncs = isD3D11
      ? reinterpret_cast<D3D10DDI_DEVICEFUNCS *>(p11Target)
      : pCreateData->pDeviceFuncs;
#else
   D3D10DDI_DEVICEFUNCS *pDeviceFuncs = pCreateData->pDeviceFuncs;
#endif
   pDeviceFuncs->pfnDefaultConstantBufferUpdateSubresourceUP = ResourceUpdateSubResourceUP;
   pDeviceFuncs->pfnVsSetConstantBuffers = VsSetConstantBuffers;
   pDeviceFuncs->pfnPsSetShaderResources = PsSetShaderResources;
   pDeviceFuncs->pfnPsSetShader = PsSetShader;
   pDeviceFuncs->pfnPsSetSamplers = PsSetSamplers;
   pDeviceFuncs->pfnVsSetShader = VsSetShader;
   pDeviceFuncs->pfnDrawIndexed = DrawIndexed;
   pDeviceFuncs->pfnDraw = Draw;
   pDeviceFuncs->pfnDynamicIABufferMapNoOverwrite = ResourceMap;
   pDeviceFuncs->pfnDynamicIABufferUnmap = ResourceUnmap;
   pDeviceFuncs->pfnDynamicConstantBufferMapDiscard = ResourceMap;
   pDeviceFuncs->pfnDynamicIABufferMapDiscard = ResourceMap;
   pDeviceFuncs->pfnDynamicConstantBufferUnmap = ResourceUnmap;
   pDeviceFuncs->pfnPsSetConstantBuffers = PsSetConstantBuffers;
   pDeviceFuncs->pfnIaSetInputLayout = IaSetInputLayout;
   pDeviceFuncs->pfnIaSetVertexBuffers = IaSetVertexBuffers;
   pDeviceFuncs->pfnIaSetIndexBuffer = IaSetIndexBuffer;
   pDeviceFuncs->pfnDrawIndexedInstanced = DrawIndexedInstanced;
   pDeviceFuncs->pfnDrawInstanced = DrawInstanced;
   pDeviceFuncs->pfnDynamicResourceMapDiscard = ResourceMap;
   pDeviceFuncs->pfnDynamicResourceUnmap = ResourceUnmap;
   pDeviceFuncs->pfnGsSetConstantBuffers = GsSetConstantBuffers;
   pDeviceFuncs->pfnGsSetShader = GsSetShader;
   pDeviceFuncs->pfnIaSetTopology = IaSetTopology;
   pDeviceFuncs->pfnStagingResourceMap = ResourceMap;
   pDeviceFuncs->pfnStagingResourceUnmap = ResourceUnmap;
   pDeviceFuncs->pfnVsSetShaderResources = VsSetShaderResources;
   pDeviceFuncs->pfnVsSetSamplers = VsSetSamplers;
   pDeviceFuncs->pfnGsSetShaderResources = GsSetShaderResources;
   pDeviceFuncs->pfnGsSetSamplers = GsSetSamplers;
   pDeviceFuncs->pfnSetRenderTargets = SetRenderTargets;
   pDeviceFuncs->pfnShaderResourceViewReadAfterWriteHazard = ShaderResourceViewReadAfterWriteHazard;
   pDeviceFuncs->pfnResourceReadAfterWriteHazard = ResourceReadAfterWriteHazard;
   pDeviceFuncs->pfnSetBlendState = SetBlendState;
   pDeviceFuncs->pfnSetDepthStencilState = SetDepthStencilState;
   pDeviceFuncs->pfnSetRasterizerState = SetRasterizerState;
   pDeviceFuncs->pfnQueryEnd = QueryEnd;
   pDeviceFuncs->pfnQueryBegin = QueryBegin;
   pDeviceFuncs->pfnResourceCopyRegion = ResourceCopyRegion;
   pDeviceFuncs->pfnResourceUpdateSubresourceUP = ResourceUpdateSubResourceUP;
   pDeviceFuncs->pfnSoSetTargets = SoSetTargets;
   pDeviceFuncs->pfnDrawAuto = DrawAuto;
   pDeviceFuncs->pfnSetViewports = SetViewports;
   pDeviceFuncs->pfnSetScissorRects = SetScissorRects;
   pDeviceFuncs->pfnClearRenderTargetView = ClearRenderTargetView;
   pDeviceFuncs->pfnClearDepthStencilView = ClearDepthStencilView;
   pDeviceFuncs->pfnSetPredication = SetPredication;
   pDeviceFuncs->pfnQueryGetData = QueryGetData;
   pDeviceFuncs->pfnFlush = Flush;
   pDeviceFuncs->pfnGenMips = GenMips;
   pDeviceFuncs->pfnResourceCopy = ResourceCopy;
   pDeviceFuncs->pfnResourceResolveSubresource = ResourceResolveSubResource;
   pDeviceFuncs->pfnResourceMap = ResourceMap;
   pDeviceFuncs->pfnResourceUnmap = ResourceUnmap;
   pDeviceFuncs->pfnResourceIsStagingBusy = ResourceIsStagingBusy;
   pDeviceFuncs->pfnRelocateDeviceFuncs = RelocateDeviceFuncs;
   pDeviceFuncs->pfnCalcPrivateResourceSize = CalcPrivateResourceSize;
   pDeviceFuncs->pfnCalcPrivateOpenedResourceSize = CalcPrivateOpenedResourceSize;
   pDeviceFuncs->pfnCreateResource = CreateResource;
   pDeviceFuncs->pfnOpenResource = OpenResource;
   pDeviceFuncs->pfnDestroyResource = DestroyResource;
   pDeviceFuncs->pfnCalcPrivateShaderResourceViewSize = CalcPrivateShaderResourceViewSize;
   pDeviceFuncs->pfnCreateShaderResourceView = CreateShaderResourceView;
   pDeviceFuncs->pfnDestroyShaderResourceView = DestroyShaderResourceView;
   pDeviceFuncs->pfnCalcPrivateRenderTargetViewSize = CalcPrivateRenderTargetViewSize;
   pDeviceFuncs->pfnCreateRenderTargetView = CreateRenderTargetView;
   pDeviceFuncs->pfnDestroyRenderTargetView = DestroyRenderTargetView;
   pDeviceFuncs->pfnCalcPrivateDepthStencilViewSize = CalcPrivateDepthStencilViewSize;
   pDeviceFuncs->pfnCreateDepthStencilView = CreateDepthStencilView;
   pDeviceFuncs->pfnDestroyDepthStencilView = DestroyDepthStencilView;
   pDeviceFuncs->pfnCalcPrivateElementLayoutSize = CalcPrivateElementLayoutSize;
   pDeviceFuncs->pfnCreateElementLayout = CreateElementLayout;
   pDeviceFuncs->pfnDestroyElementLayout = DestroyElementLayout;
   pDeviceFuncs->pfnCalcPrivateBlendStateSize = CalcPrivateBlendStateSize;
   pDeviceFuncs->pfnCreateBlendState = CreateBlendState;
   pDeviceFuncs->pfnDestroyBlendState = DestroyBlendState;
   pDeviceFuncs->pfnCalcPrivateDepthStencilStateSize = CalcPrivateDepthStencilStateSize;
   pDeviceFuncs->pfnCreateDepthStencilState = CreateDepthStencilState;
   pDeviceFuncs->pfnDestroyDepthStencilState = DestroyDepthStencilState;
   pDeviceFuncs->pfnCalcPrivateRasterizerStateSize = CalcPrivateRasterizerStateSize;
   pDeviceFuncs->pfnCreateRasterizerState = CreateRasterizerState;
   pDeviceFuncs->pfnDestroyRasterizerState = DestroyRasterizerState;
   pDeviceFuncs->pfnCalcPrivateShaderSize = CalcPrivateShaderSize;
   pDeviceFuncs->pfnCreateVertexShader = CreateVertexShader;
   pDeviceFuncs->pfnCreateGeometryShader = CreateGeometryShader;
   pDeviceFuncs->pfnCreatePixelShader = CreatePixelShader;
   pDeviceFuncs->pfnCalcPrivateGeometryShaderWithStreamOutput = CalcPrivateGeometryShaderWithStreamOutput;
   pDeviceFuncs->pfnCreateGeometryShaderWithStreamOutput = CreateGeometryShaderWithStreamOutput;
   pDeviceFuncs->pfnDestroyShader = DestroyShader;
   pDeviceFuncs->pfnCalcPrivateSamplerSize = CalcPrivateSamplerSize;
   pDeviceFuncs->pfnCreateSampler = CreateSampler;
   pDeviceFuncs->pfnDestroySampler = DestroySampler;
   pDeviceFuncs->pfnCalcPrivateQuerySize = CalcPrivateQuerySize;
   pDeviceFuncs->pfnCreateQuery = CreateQuery;
   pDeviceFuncs->pfnDestroyQuery = DestroyQuery;
   pDeviceFuncs->pfnCheckFormatSupport = CheckFormatSupport;
   pDeviceFuncs->pfnCheckMultisampleQualityLevels = CheckMultisampleQualityLevels;
   pDeviceFuncs->pfnCheckCounterInfo = CheckCounterInfo;
   pDeviceFuncs->pfnCheckCounter = CheckCounter;
   pDeviceFuncs->pfnDestroyDevice = DestroyDevice;
   pDeviceFuncs->pfnSetTextFilterSize = SetTextFilterSize;
#if SUPPORT_D3D10_1
   if (pCreateData->Interface == D3D10_1_DDI_INTERFACE_VERSION ||
       pCreateData->Interface == D3D10_1_x_DDI_INTERFACE_VERSION ||
       pCreateData->Interface == D3D10_1_7_DDI_INTERFACE_VERSION) {
      D3D10_1DDI_DEVICEFUNCS *p10_1DeviceFuncs = pCreateData->p10_1DeviceFuncs;
      p10_1DeviceFuncs->pfnRelocateDeviceFuncs = RelocateDeviceFuncs1;
      p10_1DeviceFuncs->pfnCalcPrivateShaderResourceViewSize = CalcPrivateShaderResourceViewSize1;
      p10_1DeviceFuncs->pfnCreateShaderResourceView = CreateShaderResourceView1;
      p10_1DeviceFuncs->pfnCalcPrivateBlendStateSize = CalcPrivateBlendStateSize1;
      p10_1DeviceFuncs->pfnCreateBlendState = CreateBlendState1;
      p10_1DeviceFuncs->pfnResourceConvert = ResourceCopy;
      p10_1DeviceFuncs->pfnResourceConvertRegion = ResourceCopyRegion;
   }
#endif

#if SUPPORT_D3D11
   if (isD3D11) {
      D3D11DDI_DEVICEFUNCS *p11DeviceFuncs = p11Target;
      p11DeviceFuncs->pfnSetRenderTargets = SetRenderTargets11;
      p11DeviceFuncs->pfnRelocateDeviceFuncs = RelocateDeviceFuncs11;
      p11DeviceFuncs->pfnCalcPrivateResourceSize = CalcPrivateResourceSize11;
      p11DeviceFuncs->pfnCreateResource = CreateResource11;
      p11DeviceFuncs->pfnCalcPrivateShaderResourceViewSize = CalcPrivateShaderResourceViewSize11;
      p11DeviceFuncs->pfnCreateShaderResourceView = CreateShaderResourceView11;
      p11DeviceFuncs->pfnCalcPrivateDepthStencilViewSize = CalcPrivateDepthStencilViewSize11;
      p11DeviceFuncs->pfnCreateDepthStencilView = CreateDepthStencilView11;
      p11DeviceFuncs->pfnCalcPrivateBlendStateSize = CalcPrivateBlendStateSize1;
      p11DeviceFuncs->pfnCreateBlendState = CreateBlendState1;
      p11DeviceFuncs->pfnCalcPrivateGeometryShaderWithStreamOutput =
         CalcPrivateGeometryShaderWithStreamOutput11;
      p11DeviceFuncs->pfnCreateGeometryShaderWithStreamOutput =
         CreateGeometryShaderWithStreamOutput11;
      p11DeviceFuncs->pfnResourceConvert = ResourceCopy;
      p11DeviceFuncs->pfnResourceConvertRegion = ResourceCopyRegion;
      p11DeviceFuncs->pfnDrawIndexedInstancedIndirect = DrawIndexedInstancedIndirect;
      p11DeviceFuncs->pfnDrawInstancedIndirect = DrawInstancedIndirect;
      p11DeviceFuncs->pfnHsSetShaderResources = HsSetShaderResources;
      p11DeviceFuncs->pfnHsSetShader = HsSetShader;
      p11DeviceFuncs->pfnHsSetSamplers = HsSetSamplers;
      p11DeviceFuncs->pfnHsSetConstantBuffers = HsSetConstantBuffers;
      p11DeviceFuncs->pfnDsSetShaderResources = DsSetShaderResources;
      p11DeviceFuncs->pfnDsSetShader = DsSetShader;
      p11DeviceFuncs->pfnDsSetSamplers = DsSetSamplers;
      p11DeviceFuncs->pfnDsSetConstantBuffers = DsSetConstantBuffers;
      p11DeviceFuncs->pfnCreateHullShader = CreateHullShader;
      p11DeviceFuncs->pfnCreateDomainShader = CreateDomainShader;
      p11DeviceFuncs->pfnCalcPrivateTessellationShaderSize = CalcPrivateTessellationShaderSize;
      p11DeviceFuncs->pfnPsSetShaderWithIfaces = PsSetShaderWithIfaces;
      p11DeviceFuncs->pfnVsSetShaderWithIfaces = VsSetShaderWithIfaces;
      p11DeviceFuncs->pfnGsSetShaderWithIfaces = GsSetShaderWithIfaces;
      p11DeviceFuncs->pfnHsSetShaderWithIfaces = HsSetShaderWithIfaces;
      p11DeviceFuncs->pfnDsSetShaderWithIfaces = DsSetShaderWithIfaces;
      p11DeviceFuncs->pfnCsSetShaderWithIfaces = CsSetShaderWithIfaces;
      p11DeviceFuncs->pfnCreateComputeShader = CreateComputeShader;
      p11DeviceFuncs->pfnCsSetShader = CsSetShader;
      p11DeviceFuncs->pfnCsSetShaderResources = CsSetShaderResources;
      p11DeviceFuncs->pfnCsSetSamplers = CsSetSamplers;
      p11DeviceFuncs->pfnCsSetConstantBuffers = CsSetConstantBuffers;
      p11DeviceFuncs->pfnCalcPrivateUnorderedAccessViewSize = CalcPrivateUnorderedAccessViewSize;
      p11DeviceFuncs->pfnCreateUnorderedAccessView = CreateUnorderedAccessView;
      p11DeviceFuncs->pfnDestroyUnorderedAccessView = DestroyUnorderedAccessView;
      p11DeviceFuncs->pfnClearUnorderedAccessViewUint = ClearUnorderedAccessViewUint;
      p11DeviceFuncs->pfnClearUnorderedAccessViewFloat = ClearUnorderedAccessViewFloat;
      p11DeviceFuncs->pfnCsSetUnorderedAccessViews = CsSetUnorderedAccessViews;
      p11DeviceFuncs->pfnDispatch = Dispatch;
      p11DeviceFuncs->pfnDispatchIndirect = DispatchIndirect;
      p11DeviceFuncs->pfnSetResourceMinLOD = SetResourceMinLOD;
      p11DeviceFuncs->pfnCopyStructureCount = CopyStructureCount;
      if (isD3D11_1) {
         memset(pCreateData->p11_1DeviceFuncs, 0, sizeof(*pCreateData->p11_1DeviceFuncs));
         FillDeviceFuncs11_1(pCreateData->p11_1DeviceFuncs, p11DeviceFuncs);
      }
   }
#endif

   /*
    * Fill in DXGI DDI functions
    */
   pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions->pfnPresent =
      _Present;
   pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions->pfnGetGammaCaps =
      _GetGammaCaps;
   pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions->pfnSetDisplayMode =
      _SetDisplayMode;
   pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions->pfnSetResourcePriority =
      _SetResourcePriority;
   pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions->pfnQueryResourceResidency =
      _QueryResourceResidency;
   pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions->pfnRotateResourceIdentities =
      _RotateResourceIdentities;
   pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions->pfnBlt =
      _Blt;

   if (0) {
      return S_OK;
   } else {
      // Tell DXGI to not use the shared resource presentation path when
      // communicating with DWM:
      // http://msdn.microsoft.com/en-us/library/windows/hardware/ff569887(v=vs.85).aspx
      return DXGI_STATUS_NO_REDIRECTION;
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * DestroyDevice --
 *
 *    The DestroyDevice function destroys a graphics context.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
DestroyDevice(D3D10DDI_HDEVICE hDevice)   // IN
{
   unsigned i;

   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;

   pipe->flush(pipe, NULL, 0);

   for (i = 0; i < PIPE_MAX_SO_BUFFERS; ++i) {
      pipe_so_target_reference(&pDevice->so_targets[i], NULL);
   }
   if (pDevice->draw_so_target) {
      pipe_so_target_reference(&pDevice->draw_so_target, NULL);
   }

   pipe->bind_fs_state(pipe, NULL);
   pipe->bind_vs_state(pipe, NULL);
   if (pipe->bind_gs_state)
      pipe->bind_gs_state(pipe, NULL);
   if (pipe->bind_tcs_state)
      pipe->bind_tcs_state(pipe, NULL);
   if (pipe->bind_tes_state)
      pipe->bind_tes_state(pipe, NULL);
   if (pipe->bind_compute_state)
      pipe->bind_compute_state(pipe, NULL);
   if (pipe->set_shader_images) {
      const unsigned max_fs_imgs = MIN2(pipe->screen->shader_caps[MESA_SHADER_FRAGMENT].max_shader_images, 16u);
      const unsigned max_cs_imgs = MIN2(pipe->screen->shader_caps[MESA_SHADER_COMPUTE].max_shader_images, 16u);
      if (max_fs_imgs)
         pipe->set_shader_images(pipe, MESA_SHADER_FRAGMENT, 0, 0, max_fs_imgs, NULL);
      if (max_cs_imgs)
         pipe->set_shader_images(pipe, MESA_SHADER_COMPUTE, 0, 0, max_cs_imgs, NULL);
   }
   cso_unbind_context(pDevice->cso);
   cso_destroy_context(pDevice->cso);

   DeleteEmptyShader(pDevice, MESA_SHADER_FRAGMENT, pDevice->empty_fs);
   DeleteEmptyShader(pDevice, MESA_SHADER_VERTEX, pDevice->empty_vs);

   if (pDevice->default_blend_state)
      pipe->delete_blend_state(pipe, pDevice->default_blend_state);
   if (pDevice->default_depth_stencil_state) {
      pipe->delete_depth_stencil_alpha_state(
         pipe, pDevice->default_depth_stencil_state);
   }
   if (pDevice->default_rasterizer_state)
      pipe->delete_rasterizer_state(pipe, pDevice->default_rasterizer_state);
   for (unsigned m = 0; m < 2; ++m) {
      for (unsigned i = 0; i < 2; ++i) {
         for (unsigned j = 0; j <= PIPE_MAX_CLIP_PLANES; ++j) {
            if (pDevice->default_rasterizer_variants[m][i][j])
               pipe->delete_rasterizer_state(pipe,
                                             pDevice->default_rasterizer_variants[m][i][j]);
         }
      }
   }
   if (pDevice->default_sampler_state)
      pipe->delete_sampler_state(pipe, pDevice->default_sampler_state);
   if (pDevice->so_variant_handle)
      pipe->delete_vs_state(pipe, pDevice->so_variant_handle);

   util_unreference_framebuffer_state(&pDevice->fb);

   for (i = 0; i < PIPE_MAX_ATTRIBS; ++i) {
      if (!pDevice->vertex_buffers[i].is_user_buffer) {
         pipe_resource_reference(&pDevice->vertex_buffers[i].buffer.resource, NULL);
      }
   }

   pipe_resource_reference(&pDevice->index_buffer, NULL);
   pipe_resource_reference(&pDevice->zero_vertex_buffer, NULL);

   static struct pipe_sampler_view *sampler_views[PIPE_MAX_SHADER_SAMPLER_VIEWS];
   memset(sampler_views, 0, sizeof sampler_views);
   const mesa_shader_stage stages[] = {
      MESA_SHADER_FRAGMENT,
      MESA_SHADER_VERTEX,
      MESA_SHADER_GEOMETRY,
      MESA_SHADER_TESS_CTRL,
      MESA_SHADER_TESS_EVAL,
      MESA_SHADER_COMPUTE,
   };
   for (mesa_shader_stage stage : stages) {
      const unsigned max_views = MIN2(
            pipe->screen->shader_caps[stage].max_sampler_views,
            PIPE_MAX_SHADER_SAMPLER_VIEWS);
      if (max_views)
         pipe->set_sampler_views(pipe, stage, 0, 0, max_views, sampler_views);
   }

   pipe->destroy(pipe);
   pDevice->pipe = NULL;
   pDevice->screen->destroy(pDevice->screen);
   pDevice->screen = NULL;
}


/*
 * ----------------------------------------------------------------------
 *
 * RelocateDeviceFuncs --
 *
 *    The RelocateDeviceFuncs function notifies the user-mode
 *    display driver about the new location of the driver function table.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
RelocateDeviceFuncs(D3D10DDI_HDEVICE hDevice,                           // IN
                    __in struct D3D10DDI_DEVICEFUNCS *pDeviceFunctions) // IN
{
   LOG_ENTRYPOINT();

   /*
    * Nothing to do as we don't store a pointer to this entity.
    */
}


#if SUPPORT_D3D10_1
/*
 * ----------------------------------------------------------------------
 *
 * RelocateDeviceFuncs1 --
 *
 *    The RelocateDeviceFuncs1 function notifies the user-mode
 *    display driver about the new location of the driver function table.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
RelocateDeviceFuncs1(D3D10DDI_HDEVICE hDevice,                           // IN
                    __in struct D3D10_1DDI_DEVICEFUNCS *pDeviceFunctions) // IN
{
   LOG_ENTRYPOINT();

   /*
    * Nothing to do as we don't store a pointer to this entity.
    */
}
#endif


#if SUPPORT_D3D11
/*
 * The D3D11 feature-level 10 dispatch table extends the D3D10 table.  These
 * adapters translate the handful of entries whose public ABI changed; all
 * actual rendering remains in the common Gallium frontend.
 */
void APIENTRY
RelocateDeviceFuncs11(D3D10DDI_HDEVICE hDevice,
                      __in struct D3D11DDI_DEVICEFUNCS *pDeviceFunctions)
{
   LOG_ENTRYPOINT();
}


void APIENTRY
SetRenderTargets11(
   D3D10DDI_HDEVICE hDevice,
   const D3D10DDI_HRENDERTARGETVIEW *phRenderTargetView,
   UINT RTargets, UINT ClearTargets,
   D3D10DDI_HDEPTHSTENCILVIEW hDepthStencilView,
   const D3D11DDI_HUNORDEREDACCESSVIEW *phUnorderedAccessView,
   const UINT *pUAVInitialCounts,
   UINT UAVStartSlot, UINT NumUAVs, UINT UAVRangeStart, UINT UAVRangeSize)
{
   (void)UAVRangeStart;
   (void)UAVRangeSize;
   Device *pDevice = CastDevice(hDevice);

   for (UINT i = 0; i < UAVStartSlot && i < 8u; ++i)
      pDevice->ps_uavs[i] = NULL;
   SetPsUnorderedAccessViews(pDevice, UAVStartSlot, NumUAVs,
                             phUnorderedAccessView, pUAVInitialCounts);
   for (UINT i = UAVStartSlot + NumUAVs; i < 8u; ++i)
      pDevice->ps_uavs[i] = NULL;
   pDevice->ps_uavs_dirty = true;

   SetRenderTargets(hDevice, phRenderTargetView, RTargets, ClearTargets,
                    hDepthStencilView);
}


SIZE_T APIENTRY
CalcPrivateResourceSize11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATERESOURCE *pCreateResource)
{
   D3D10DDIARG_CREATERESOURCE args = ResourceArgs10(pCreateResource);
   return CalcPrivateResourceSize(hDevice, &args);
}


void APIENTRY
CreateResource11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATERESOURCE *pCreateResource,
   D3D10DDI_HRESOURCE hResource,
   D3D10DDI_HRTRESOURCE hRTResource)
{
   const UINT unsupported_misc =
      ~(D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP |
        D3D10_DDI_RESOURCE_MISC_SHARED |
        D3D10_DDI_RESOURCE_MISC_DISCARD_ON_PRESENT |
        D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS |
        D3D11_DDI_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS |
        D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED |
        D3D11_DDI_RESOURCE_MISC_RESOURCE_CLAMP |
        D3D10_RESOURCE_MISC_SHARED_KEYEDMUTEX |
        D3D10_RESOURCE_MISC_GDI_COMPATIBLE);

   if (pCreateResource->MiscFlags & unsupported_misc) {
      SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
      return;
   }

   D3D10DDIARG_CREATERESOURCE args = ResourceArgs10(pCreateResource);
   if (args.ResourceDimension == D3D11DDIRESOURCE_BUFFEREX)
      args.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   CreateResource(hDevice, &args, hResource, hRTResource);

   Resource *pRes = CastResource(hResource);
   if (pRes) {
      pRes->ByteStride = pCreateResource->ByteStride;
      pRes->MiscFlags = pCreateResource->MiscFlags;
   }
}


SIZE_T APIENTRY
CalcPrivateShaderResourceViewSize11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATESHADERRESOURCEVIEW *pCreateShaderResourceView)
{
   D3D10_1DDIARG_CREATESHADERRESOURCEVIEW args =
      ShaderResourceViewArgs10_1(pCreateShaderResourceView);
   return CalcPrivateShaderResourceViewSize1(hDevice, &args);
}


void APIENTRY
CreateShaderResourceView11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATESHADERRESOURCEVIEW *pCreateShaderResourceView,
   D3D10DDI_HSHADERRESOURCEVIEW hShaderResourceView,
   D3D10DDI_HRTSHADERRESOURCEVIEW hRTShaderResourceView)
{
   Resource *pRes = CastResource(pCreateShaderResourceView->hDrvResource);
   if (pRes &&
       (pCreateShaderResourceView->ResourceDimension == D3D11DDIRESOURCE_BUFFEREX ||
        (pCreateShaderResourceView->ResourceDimension == D3D10DDIRESOURCE_BUFFER &&
         (pRes->MiscFlags & D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED)))) {
      struct pipe_context *pipe = CastPipeContext(hDevice);
      ShaderResourceView *pSRView = CastShaderResourceView(hShaderResourceView);
      memset(pSRView, 0, sizeof *pSRView);
      struct pipe_resource *resource = pRes->resource;
      if (!resource) {
         SetError(hDevice, E_INVALIDARG);
         return;
      }

      enum pipe_format format = PIPE_FORMAT_R32_UINT;
      UINT elem_stride = sizeof(uint32_t);
      UINT first_elem = 0;
      UINT num_elems = 0;

      if (pCreateShaderResourceView->ResourceDimension == D3D11DDIRESOURCE_BUFFEREX) {
         first_elem = pCreateShaderResourceView->BufferEx.FirstElement;
         num_elems = pCreateShaderResourceView->BufferEx.NumElements;
         if (!(pCreateShaderResourceView->BufferEx.Flags & D3D11_BUFFEREX_SRV_FLAG_RAW)) {
            format = FormatTranslateSupported(pipe->screen, pCreateShaderResourceView->Format,
                                              false, PIPE_BUFFER, 0, PIPE_BIND_SAMPLER_VIEW);
            if (format == PIPE_FORMAT_NONE) {
               SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
               return;
            }
            elem_stride = util_format_get_blocksize(format);
         }
      } else {
         first_elem = pCreateShaderResourceView->Buffer.FirstElement;
         num_elems = pCreateShaderResourceView->Buffer.NumElements;
         elem_stride = pRes->ByteStride ? pRes->ByteStride : sizeof(uint32_t);
      }

      struct pipe_sampler_view desc = {};
      u_sampler_view_default_template(&desc, resource, format);
      desc.u.buf.offset = first_elem * elem_stride;
      desc.u.buf.size = num_elems * elem_stride;
      pSRView->handle = pipe->create_sampler_view(pipe, resource, &desc);
      if (!pSRView->handle)
         SetError(hDevice, E_OUTOFMEMORY);
      return;
   }

   D3D10_1DDIARG_CREATESHADERRESOURCEVIEW args =
      ShaderResourceViewArgs10_1(pCreateShaderResourceView);
   CreateShaderResourceView1(hDevice, &args, hShaderResourceView,
                             hRTShaderResourceView);
}


SIZE_T APIENTRY
CalcPrivateDepthStencilViewSize11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *pCreateDepthStencilView)
{
   D3D10DDIARG_CREATEDEPTHSTENCILVIEW args =
      DepthStencilViewArgs10(pCreateDepthStencilView);
   return CalcPrivateDepthStencilViewSize(hDevice, &args);
}


void APIENTRY
CreateDepthStencilView11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *pCreateDepthStencilView,
   D3D10DDI_HDEPTHSTENCILVIEW hDepthStencilView,
   D3D10DDI_HRTDEPTHSTENCILVIEW hRTDepthStencilView)
{
   if (pCreateDepthStencilView->Flags &
       ~(D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL)) {
      SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
      return;
   }

   D3D10DDIARG_CREATEDEPTHSTENCILVIEW args =
      DepthStencilViewArgs10(pCreateDepthStencilView);
   CreateDepthStencilView(hDevice, &args, hDepthStencilView,
                          hRTDepthStencilView);
}


static void APIENTRY
SetResourceMinLOD(
   D3D10DDI_HDEVICE hDevice,
   D3D10DDI_HRESOURCE hResource,
   FLOAT MinLOD)
{
   Device *pDevice = CastDevice(hDevice);
   Resource *pRes = CastResource(hResource);
   if (!pDevice || !pRes || pRes->buffer)
      return;

   float clamped = (MinLOD > 0.0f) ? MinLOD : 0.0f;
   if (pRes->min_lod == clamped)
      return;

   pRes->min_lod = clamped;

   for (unsigned stage = 0; stage < MESA_SHADER_STAGES; ++stage) {
      for (unsigned i = 0; i < D3D10_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
         ShaderResourceView *srv = pDevice->srvs[stage][i];
         if (srv && srv->resource == pRes) {
            pDevice->sampler_views_dirty[stage] = true;
            break;
         }
      }
   }
}


SIZE_T APIENTRY
CalcPrivateGeometryShaderWithStreamOutput11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pCreateData,
   const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   if (!GeometryShaderWithStreamOutputIsD3D10Compatible(pCreateData))
      return 0;

   D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT args = {};
   args.pShaderCode = pCreateData->pShaderCode;
   args.NumEntries = pCreateData->NumEntries;
   args.StreamOutputStrideInBytes = pCreateData->NumStrides
      ? pCreateData->BufferStridesInBytes[0] : 0;
   return CalcPrivateGeometryShaderWithStreamOutput(hDevice, &args,
                                                     pSignatures);
}


void APIENTRY
CreateGeometryShaderWithStreamOutput11(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pCreateData,
   D3D10DDI_HSHADER hShader,
   D3D10DDI_HRTSHADER hRTShader,
   const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   if (!GeometryShaderWithStreamOutputIsD3D10Compatible(pCreateData)) {
      SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
      return;
   }

   D3D10DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *entries = NULL;
   if (pCreateData->NumEntries) {
      entries = static_cast<D3D10DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *>(
         calloc(pCreateData->NumEntries, sizeof(*entries)));
      if (!entries) {
         SetError(hDevice, E_OUTOFMEMORY);
         return;
      }

      for (UINT i = 0; i < pCreateData->NumEntries; ++i) {
         entries[i].OutputSlot = pCreateData->pOutputStreamDecl[i].OutputSlot;
         entries[i].RegisterIndex = pCreateData->pOutputStreamDecl[i].RegisterIndex;
         entries[i].RegisterMask = pCreateData->pOutputStreamDecl[i].RegisterMask;
      }
   }

   D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT args = {};
   args.pShaderCode = pCreateData->pShaderCode;
   args.pOutputStreamDecl = entries;
   args.NumEntries = pCreateData->NumEntries;
   args.StreamOutputStrideInBytes = pCreateData->NumStrides
      ? pCreateData->BufferStridesInBytes[0] : 0;
   CreateGeometryShaderWithStreamOutputStrides(hDevice, &args,
                                               pCreateData->BufferStridesInBytes,
                                               pCreateData->NumStrides,
                                               hShader, hRTShader, pSignatures);
   CastShader(hShader)->no_rasterized_stream =
      pCreateData->RasterizedStream == D3D11_SO_NO_RASTERIZED_STREAM;
   free(entries);
}
#endif


/*
 * ----------------------------------------------------------------------
 *
 * Flush --
 *
 *    The Flush function submits outstanding hardware commands that
 *    are in the hardware command buffer to the display miniport driver.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
Flush(D3D10DDI_HDEVICE hDevice)  // IN
{
   LOG_ENTRYPOINT();

   struct pipe_context *pipe = CastPipeContext(hDevice);

   pipe->flush(pipe, NULL, 0);
}


/*
 * ----------------------------------------------------------------------
 *
 * CheckFormatSupport --
 *
 *    The CheckFormatSupport function retrieves the capabilites that
 *    the device has with the specified format.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
CheckFormatSupport(D3D10DDI_HDEVICE hDevice, // IN
                   DXGI_FORMAT Format,       // IN
                   __out UINT *pFormatCaps)  // OUT
{
   //LOG_ENTRYPOINT();

   struct pipe_context *pipe = CastPipeContext(hDevice);
   struct pipe_screen *screen = pipe->screen;

   *pFormatCaps = 0;

   enum pipe_format format = FormatTranslate(Format, false);
   if (format == PIPE_FORMAT_NONE) {
      *pFormatCaps = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
      return;
   }

   bool supported = false;

   if (Format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) {
      /*
       * We only need to support creation.
       * http://msdn.microsoft.com/en-us/library/windows/hardware/ff552818.aspx
       */
      return;
   }

   format = FormatTranslateSupported(screen, Format, false,
                                     PIPE_TEXTURE_2D, 0,
                                     PIPE_BIND_RENDER_TARGET);
   if (format != PIPE_FORMAT_NONE) {
      supported = true;
      *pFormatCaps |= D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET;
      *pFormatCaps |= D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
      if (util_format_is_pure_uint(format))
         *pFormatCaps |= D3D11_1DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;

      if (screen->is_format_supported(screen, format, PIPE_TEXTURE_2D, 4, 4,
                                      PIPE_BIND_RENDER_TARGET)) {
         *pFormatCaps |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
      }
   }

   format = FormatTranslateSupported(screen, Format, false,
                                     PIPE_TEXTURE_2D, 0,
                                     PIPE_BIND_SAMPLER_VIEW);
   if (format != PIPE_FORMAT_NONE) {
      supported = true;
      *pFormatCaps |= D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
      *pFormatCaps |= D3D11_1DDI_FORMAT_SUPPORT_SHADER_GATHER;

#if SUPPORT_MSAA
      if (screen->is_format_supported(screen, format, PIPE_TEXTURE_2D, 4, 4,
                                      PIPE_BIND_SAMPLER_VIEW)) {
         *pFormatCaps |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
      }
#endif
   }

   format = FormatTranslateSupported(screen, Format, false,
                                     PIPE_BUFFER, 0,
                                     PIPE_BIND_SAMPLER_VIEW);
   if (format != PIPE_FORMAT_NONE) {
      supported = true;
      *pFormatCaps |= D3D11_1DDI_FORMAT_SUPPORT_BUFFER;
   }

   format = FormatTranslateSupported(screen, Format, false,
                                     PIPE_TEXTURE_2D, 0,
                                     PIPE_BIND_SHADER_IMAGE);
   if (format != PIPE_FORMAT_NONE) {
      supported = true;
      *pFormatCaps |= D3D11_1DDI_FORMAT_SUPPORT_UAV_WRITES;
   }

   format = FormatTranslateSupported(screen, Format, false,
                                     PIPE_BUFFER, 0,
                                     PIPE_BIND_VERTEX_BUFFER);
   if (format != PIPE_FORMAT_NONE) {
      supported = true;
      *pFormatCaps |= D3D11_1DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
   }

   switch (Format) {
   case DXGI_FORMAT_R16_TYPELESS:
   case DXGI_FORMAT_D16_UNORM:
   case DXGI_FORMAT_R24G8_TYPELESS:
   case DXGI_FORMAT_D24_UNORM_S8_UINT:
   case DXGI_FORMAT_R32_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT:
   case DXGI_FORMAT_R32G8X24_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
      if (FormatTranslateSupported(screen, Format, true,
                                   PIPE_TEXTURE_2D, 0,
                                   PIPE_BIND_DEPTH_STENCIL) != PIPE_FORMAT_NONE)
         supported = true;
      break;
   default:
      break;
   }

   if (!supported)
      *pFormatCaps = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
}


/*
 * ----------------------------------------------------------------------
 *
 * CheckMultisampleQualityLevels --
 *
 *    The CheckMultisampleQualityLevels function retrieves the number
 *    of quality levels that the device supports for the specified
 *    number of samples.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
CheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDevice,        // IN
                              DXGI_FORMAT Format,              // IN
                              UINT SampleCount,                // IN
                              __out UINT *pNumQualityLevels)   // OUT
{
   //LOG_ENTRYPOINT();

   struct pipe_screen *screen = CastPipeContext(hDevice)->screen;
   *pNumQualityLevels = 0;
   if (!SampleCount || SampleCount > 32)
      return;

   enum pipe_format format = FormatTranslateSupported(screen, Format, false,
      PIPE_TEXTURE_2D, SampleCount, PIPE_BIND_RENDER_TARGET);
   if (format == PIPE_FORMAT_NONE)
      format = FormatTranslateSupported(screen, Format, true,
         PIPE_TEXTURE_2D, SampleCount, PIPE_BIND_DEPTH_STENCIL);
   if (format != PIPE_FORMAT_NONE)
      *pNumQualityLevels = 1;
}


/*
 * ----------------------------------------------------------------------
 *
 * SetTextFilterSize --
 *
 *    The SetTextFilterSize function sets the width and height
 *    of the monochrome convolution filter.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
SetTextFilterSize(D3D10DDI_HDEVICE hDevice,  // IN
                  UINT Width,                // IN
                  UINT Height)               // IN
{
   LOG_ENTRYPOINT();

   LOG_UNSUPPORTED(Width != 1 || Height != 1);
}
