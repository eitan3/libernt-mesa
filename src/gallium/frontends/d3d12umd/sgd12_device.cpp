/*
 * PROJECT:     LiberNT Direct3D 12 software user-mode driver
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Adapter, capabilities and device of the Gallium D3D12 user-mode driver
 * COPYRIGHT:   Copyright 2026 Earzu Chan <contact@earzuchan.me>
 */

#include "sgd12.h"
#include "Format.h"

#include "util/u_memory.h"
#include "util/format/u_format.h"

void
sgd12_set_error(struct sgd12_device *device, HRESULT hr)
{
   D3D10DDI_HRTDEVICE rt;

   assert(FAILED(hr));
   rt.handle = device->rt.handle;
   if (device->core.pfnSetErrorCb)
      device->core.pfnSetErrorCb(rt, hr);
}

enum pipe_format
sgd12_format(DXGI_FORMAT format)
{
   return FormatTranslate(format, false);
}

static HRESULT APIENTRY
sgd12_get_supported_versions(D3D12DDI_HADAPTER adapter, UINT32 *count, UINT64 *versions)
{
   (void)adapter;
   if (!count)
      return E_INVALIDARG;
   if (versions && *count)
      versions[0] = D3D12DDI_SUPPORTED_0082;
   *count = 1;
   return S_OK;
}

static HRESULT
sgd12_copy_caps(const D3D12DDIARG_GETCAPS *caps, const void *data, UINT size)
{
   if (!caps->pData || caps->DataSize < size)
      return E_INVALIDARG;
   memcpy(caps->pData, data, size);
   return S_OK;
}

static HRESULT APIENTRY
sgd12_get_caps(D3D12DDI_HADAPTER adapter, const D3D12DDIARG_GETCAPS *caps)
{
   (void)adapter;
   if (!caps)
      return E_INVALIDARG;

   switch (caps->Type) {
   case D3D12DDICAPS_TYPE_3DPIPELINESUPPORT: {
      D3D12DDI_3DPIPELINELEVEL level = D3D12DDI_3DPIPELINELEVEL_11_1;
      return sgd12_copy_caps(caps, &level, sizeof(level));
   }
   case D3D12DDICAPS_TYPE_D3D12_OPTIONS: {
      D3D12DDI_D3D12_OPTIONS_DATA_0089 options = {};
      options.ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_1;
      options.ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_2;
      options.OutputMergerLogicOp = TRUE;
      options.WriteBufferImmediateQueueFlags = static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS>(
         D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
      options.CopyQueueTimestampQueriesSupported = TRUE;
      return sgd12_copy_caps(caps, &options, MIN2(caps->DataSize, (UINT)sizeof(options)));
   }
   case D3D12DDICAPS_TYPE_SHADER: {
      D3D12DDI_SHADER_CAPS_0084 shader = {};
      shader.MinPrecision = D3D12DDI_SHADER_MIN_PRECISION_NONE;
      shader.DoubleOps = TRUE;
      shader.WaveLaneCountMin = 4;
      shader.WaveLaneCountMax = 4;
      shader.TotalLaneCount = 4;
      return sgd12_copy_caps(caps, &shader, MIN2(caps->DataSize, (UINT)sizeof(shader)));
   }
   case D3D12DDICAPS_TYPE_ARCHITECTURE_INFO: {
      D3D12DDI_ARCHITECTURE_INFO_DATA info = {};
      return sgd12_copy_caps(caps, &info, sizeof(info));
   }
   case D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE: {
      D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041 memory = {};
      memory.UMA = TRUE;
      memory.IOCoherent = TRUE;
      memory.CacheCoherent = TRUE;
      return sgd12_copy_caps(caps, &memory, MIN2(caps->DataSize, (UINT)sizeof(memory)));
   }
   case D3D12DDICAPS_TYPE_GPUVA_CAPS: {
      D3D12DDI_GPUVA_CAPS_0004 gpuva = {};
      gpuva.MaxGPUVirtualAddressBitsPerResource = sizeof(void *) == 4 ? 31 : 40;
      return sgd12_copy_caps(caps, &gpuva, sizeof(gpuva));
   }
   case D3D12DDICAPS_TYPE_0011_SHADER_MODELS: {
      if (!caps->pData || caps->DataSize < sizeof(D3D12DDI_D3D12_SHADER_MODELS_DATA_0011))
         return E_INVALIDARG;
      D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *models = static_cast<D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *>(caps->pData);
      if (!models->pNumShaderModelsSupported)
         return E_INVALIDARG;
      static const D3D12DDI_SHADER_MODEL supported[] = {
         D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011,
         D3D12DDI_SHADER_MODEL_6_0_RELEASE_0011,
      };
      if (models->pShaderModelsSupported) {
         const UINT count = MIN2(*models->pNumShaderModelsSupported, (UINT)ARRAY_SIZE(supported));
         for (UINT i = 0; i < count; ++i)
            models->pShaderModelsSupported[i] = supported[i];
      }
      *models->pNumShaderModelsSupported = ARRAY_SIZE(supported);
      return S_OK;
   }
   default:
      return E_INVALIDARG;
   }
}

static SIZE_T APIENTRY
sgd12_calc_private_device_size(D3D12DDI_HADAPTER adapter, const D3D12DDIARG_CALCPRIVATEDEVICESIZE *args)
{
   (void)adapter;
   if (!args || (args->Version >> 16) != D3D12DDI_BUILD_VERSION_0082)
      return 0;
   return sizeof(struct sgd12_device);
}

static HRESULT APIENTRY
sgd12_create_device(D3D12DDI_HADAPTER adapter, const D3D12DDIARG_CREATEDEVICE_0109 *args)
{
   (void)adapter;
   if (!args || !args->hDrvDevice.pDrvPrivate || !args->pKTCallbacks || !args->p12UMCallbacks_0062)
      return E_INVALIDARG;
   if ((args->Version >> 16) != D3D12DDI_BUILD_VERSION_0082)
      return E_INVALIDARG;

   struct sgd12_device *device = new (args->hDrvDevice.pDrvPrivate) sgd12_device();
   device->rt = args->hRTDevice;
   device->kt = *args->pKTCallbacks;
   device->core = *args->p12UMCallbacks_0062;
   InitializeSRWLock(&device->aux_lock);
   InitializeSRWLock(&device->va_lock);
   InitializeSRWLock(&device->sampler_lock);
   InitializeSRWLock(&device->queue_lock);

   if (!(device->screen = sgd12_create_screen())) {
      device->~sgd12_device();
      return E_OUTOFMEMORY;
   }
   if (!(device->aux = device->screen->context_create(device->screen, NULL, 0))) {
      device->screen->destroy(device->screen);
      device->~sgd12_device();
      return E_OUTOFMEMORY;
   }
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_device(D3D12DDI_HDEVICE handle)
{
   struct sgd12_device *device = sgd12_device_from(handle);

   assert(device->buffers.empty());
   for (struct sgd12_sampler *sampler : device->samplers) {
      if (sampler->cso)
         device->aux->delete_sampler_state(device->aux, sampler->cso);
      FREE(sampler);
   }
   device->aux->destroy(device->aux);
   device->screen->destroy(device->screen);
   device->~sgd12_device();
}

static HRESULT APIENTRY
sgd12_fill_ddi_table(D3D12DDI_HADAPTER adapter, D3D12DDI_TABLE_TYPE type, VOID *table, SIZE_T size, UINT index,
                     D3D12DDI_HRTTABLE rt)
{
   (void)adapter;
   (void)rt;
   if (!table || (index && type != D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D))
      return E_INVALIDARG;

   switch (type) {
   case D3D12DDI_TABLE_TYPE_DEVICE_CORE: {
      D3D12DDI_DEVICE_FUNCS_CORE_0109 funcs = {};
      sgd12_fill_device_funcs(&funcs);
      memcpy(table, &funcs, MIN2(size, sizeof(funcs)));
      return S_OK;
   }
   case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D: {
      D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 funcs = {};
      sgd12_fill_list_funcs(&funcs);
      memcpy(table, &funcs, MIN2(size, sizeof(funcs)));
      return S_OK;
   }
   case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D: {
      D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 funcs = {};
      sgd12_fill_queue_funcs(&funcs);
      memcpy(table, &funcs, MIN2(size, sizeof(funcs)));
      return S_OK;
   }
   default:
      return E_NOTIMPL;
   }
}

static HRESULT APIENTRY
sgd12_close_adapter(D3D12DDI_HADAPTER handle)
{
   FREE(handle.pDrvPrivate);
   return S_OK;
}

static VOID APIENTRY
sgd12_check_format_support(D3D12DDI_HDEVICE handle, DXGI_FORMAT format, UINT *caps)
{
   struct pipe_screen *screen = sgd12_device_from(handle)->screen;
   bool supported = false;

   *caps = 0;
   if (FormatTranslate(format, false) == PIPE_FORMAT_NONE && FormatTranslate(format, true) == PIPE_FORMAT_NONE) {
      *caps = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
      return;
   }
   if (FormatTranslateSupported(screen, format, false, PIPE_TEXTURE_2D, 0, PIPE_BIND_RENDER_TARGET) != PIPE_FORMAT_NONE) {
      supported = true;
      *caps |= D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET | D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
   }
   if (FormatTranslateSupported(screen, format, false, PIPE_TEXTURE_2D, 0, PIPE_BIND_SAMPLER_VIEW) != PIPE_FORMAT_NONE) {
      supported = true;
      *caps |= D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_1DDI_FORMAT_SUPPORT_SHADER_GATHER;
   }
   if (FormatTranslateSupported(screen, format, false, PIPE_BUFFER, 0, PIPE_BIND_SAMPLER_VIEW) != PIPE_FORMAT_NONE) {
      supported = true;
      *caps |= D3D11_1DDI_FORMAT_SUPPORT_BUFFER;
   }
   /* The extended-range display format never has typed unordered access. */
   if (format != DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM &&
       FormatTranslateSupported(screen, format, false, PIPE_TEXTURE_2D, 0, PIPE_BIND_SHADER_IMAGE) != PIPE_FORMAT_NONE) {
      supported = true;
      *caps |= D3D11_1DDI_FORMAT_SUPPORT_UAV_WRITES;
   }
   if (FormatTranslateSupported(screen, format, false, PIPE_BUFFER, 0, PIPE_BIND_VERTEX_BUFFER) != PIPE_FORMAT_NONE) {
      supported = true;
      *caps |= D3D11_1DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
   }
   if (FormatTranslateSupported(screen, format, true, PIPE_TEXTURE_2D, 0, PIPE_BIND_DEPTH_STENCIL) != PIPE_FORMAT_NONE)
      supported = true;
   if (FormatTranslateSupported(screen, format, false, PIPE_TEXTURE_2D, 4, PIPE_BIND_RENDER_TARGET) != PIPE_FORMAT_NONE ||
       FormatTranslateSupported(screen, format, true, PIPE_TEXTURE_2D, 4, PIPE_BIND_DEPTH_STENCIL) != PIPE_FORMAT_NONE)
      *caps |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
   if (FormatTranslateSupported(screen, format, false, PIPE_TEXTURE_2D, 4, PIPE_BIND_SAMPLER_VIEW) != PIPE_FORMAT_NONE)
      *caps |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
   if (!supported)
      *caps = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
}

static VOID APIENTRY
sgd12_check_multisample_quality_levels(D3D12DDI_HDEVICE handle, DXGI_FORMAT format, UINT samples,
                                       D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS flags, UINT *levels)
{
   struct pipe_screen *screen = sgd12_device_from(handle)->screen;

   *levels = 0;
   if (samples == 1) {
      *levels = 1;
      return;
   }
   /* Tiled resources are not offered, so none of them is multisampled either. */
   if (!samples || (flags & D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAG_TILED_RESOURCE))
      return;
   const bool depth = util_format_is_depth_or_stencil(FormatTranslate(format, true));
   if (FormatTranslateSupported(screen, format, depth, PIPE_TEXTURE_2D, samples,
                                depth ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET) != PIPE_FORMAT_NONE)
      *levels = 1;
}

static VOID APIENTRY
sgd12_get_mip_packing(D3D12DDI_HDEVICE handle, D3D12DDI_HRESOURCE resource, UINT *packed_mips, UINT *packed_tiles)
{
   (void)handle;
   (void)resource;
   *packed_mips = 0;
   *packed_tiles = 0;
}

static HRESULT APIENTRY
sgd12_make_resident(D3D12DDI_HDEVICE handle, D3D12DDIARG_MAKERESIDENT_0001 *args)
{
   (void)handle;
   if (args && args->pPagingFenceValue)
      *args->pPagingFenceValue = 0;
   return S_OK;
}

static HRESULT APIENTRY
sgd12_evict(D3D12DDI_HDEVICE handle, const D3D12DDIARG_EVICT *args)
{
   (void)handle;
   (void)args;
   return S_OK;
}

static UINT APIENTRY
sgd12_get_present_data_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_PRESENT_0001 *args)
{
   (void)handle;
   (void)args;
   return 0;
}

static UINT APIENTRY
sgd12_get_implicit_adapter_mask(D3D12DDI_HDEVICE handle)
{
   (void)handle;
   return 1;
}

static VOID APIENTRY
sgd12_query_node_map(D3D12DDI_HDEVICE handle, UINT count, UINT *map)
{
   (void)handle;
   for (UINT i = 0; i < count; ++i)
      map[i] = 0;
}

static SIZE_T APIENTRY
sgd12_calc_fence_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_FENCE *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_fence);
}

static HRESULT APIENTRY
sgd12_create_fence(D3D12DDI_HDEVICE handle, D3D12DDI_HFENCE fence, const D3D12DDIARG_CREATE_FENCE *args)
{
   (void)handle;
   struct sgd12_fence *object = new (fence.pDrvPrivate) sgd12_fence();
   object->base_address = args && args->FenceCount ? args->Fences[0].FenceValue.BaseAddress : 0;
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_fence(D3D12DDI_HDEVICE handle, D3D12DDI_HFENCE fence)
{
   (void)handle;
   static_cast<struct sgd12_fence *>(fence.pDrvPrivate)->~sgd12_fence();
}

static VOID APIENTRY
sgd12_set_background_mode(D3D12DDI_HDEVICE handle, D3D12DDI_BACKGROUND_PROCESSING_MODE_0062 mode,
                          D3D12DDI_MEASUREMENTS_ACTION_0062 action, BOOL *further)
{
   (void)handle;
   (void)mode;
   (void)action;
   if (further)
      *further = FALSE;
}

static VOID APIENTRY
sgd12_implicit_shader_cache_control(D3D12DDI_HDEVICE handle, D3D12DDI_IMPLICIT_SHADER_CACHE_CONTROL_FLAGS_0080 flags)
{
   (void)handle;
   (void)flags;
}

void
sgd12_fill_device_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs)
{
   funcs->pfnCheckFormatSupport = sgd12_check_format_support;
   funcs->pfnCheckMultisampleQualityLevels = sgd12_check_multisample_quality_levels;
   funcs->pfnGetMipPacking = sgd12_get_mip_packing;
   funcs->pfnCalcPrivateFenceSize = sgd12_calc_fence_size;
   funcs->pfnCreateFence = sgd12_create_fence;
   funcs->pfnDestroyFence = sgd12_destroy_fence;
   funcs->pfnMakeResident = sgd12_make_resident;
   funcs->pfnEvict = sgd12_evict;
   funcs->pfnGetImplicitPhysicalAdapterMask = sgd12_get_implicit_adapter_mask;
   funcs->pfnGetPresentPrivateDriverDataSize = sgd12_get_present_data_size;
   funcs->pfnQueryNodeMap = sgd12_query_node_map;
   funcs->pfnSetBackgroundProcessingMode = sgd12_set_background_mode;
   funcs->pfnImplicitShaderCacheControl = sgd12_implicit_shader_cache_control;
   sgd12_fill_resource_funcs(funcs);
   sgd12_fill_pipeline_funcs(funcs);
   sgd12_fill_cmdlist_device_funcs(funcs);
   sgd12_fill_queue_device_funcs(funcs);
}

extern "C" HRESULT APIENTRY
OpenAdapter12(D3D12DDIARG_OPENADAPTER *args)
{
   if (!args || !args->pAdapterFuncs)
      return E_INVALIDARG;

   struct sgd12_adapter *adapter = CALLOC_STRUCT(sgd12_adapter);
   if (!adapter)
      return E_OUTOFMEMORY;
   adapter->rt = args->hRTAdapter;
   adapter->callbacks = args->pAdapterCallbacks;

   D3D12DDI_ADAPTERFUNCS_0109 *funcs = reinterpret_cast<D3D12DDI_ADAPTERFUNCS_0109 *>(args->pAdapterFuncs);
   funcs->pfnCalcPrivateDeviceSize = sgd12_calc_private_device_size;
   funcs->pfnCreateDevice = sgd12_create_device;
   funcs->pfnCloseAdapter = sgd12_close_adapter;
   funcs->pfnGetSupportedVersions = sgd12_get_supported_versions;
   funcs->pfnGetCaps = sgd12_get_caps;
   funcs->pfnGetOptionalDDITables = NULL;
   funcs->pfnFillDDITable = sgd12_fill_ddi_table;
   funcs->pfnDestroyDevice = sgd12_destroy_device;
   args->hAdapter.pDrvPrivate = adapter;
   return S_OK;
}
