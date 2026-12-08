/*
 * PROJECT:     LiberNT Direct3D 12 software user-mode driver
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Heaps, resources, descriptor heaps and views of the Gallium D3D12 user-mode driver
 * COPYRIGHT:   Copyright 2026 Earzu Chan <contact@earzuchan.me>
 */

#include "sgd12.h"
#include "Format.h"

#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_sampler.h"
#include "util/u_memory.h"

#include <drivers/directx/softgpu_2d_shared.h>

#define SGD12_PLACEMENT_ALIGNMENT (64u * 1024u)
#define SGD12_MSAA_PLACEMENT_ALIGNMENT (4u * 1024u * 1024u)

static bool
sgd12_depth_resource(unsigned flags)
{
   return (flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) != 0;
}

static enum pipe_texture_target
sgd12_resource_target(D3D12DDI_RESOURCE_TYPE type, unsigned depth_or_array)
{
   switch (type) {
   case D3D12DDI_RT_BUFFER:
      return PIPE_BUFFER;
   case D3D12DDI_RT_TEXTURE1D:
      return depth_or_array > 1 ? PIPE_TEXTURE_1D_ARRAY : PIPE_TEXTURE_1D;
   case D3D12DDI_RT_TEXTURE3D:
      return PIPE_TEXTURE_3D;
   default:
      return depth_or_array > 1 ? PIPE_TEXTURE_2D_ARRAY : PIPE_TEXTURE_2D;
   }
}

static bool
sgd12_resource_template(const D3D12DDIARG_CREATERESOURCE_0109 *args, struct pipe_resource *templ)
{
   memset(templ, 0, sizeof(*templ));
   templ->target = sgd12_resource_target(args->ResourceType, args->DepthOrArraySize);
   templ->usage = PIPE_USAGE_DEFAULT;
   if (templ->target == PIPE_BUFFER) {
      if (!args->Width || args->Width > UINT32_MAX)
         return false;
      templ->format = PIPE_FORMAT_R8_UNORM;
      templ->width0 = (unsigned)args->Width;
      templ->height0 = 1;
      templ->depth0 = 1;
      templ->array_size = 1;
      templ->bind = PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_INDEX_BUFFER | PIPE_BIND_CONSTANT_BUFFER |
                    PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHADER_BUFFER | PIPE_BIND_SHADER_IMAGE |
                    PIPE_BIND_STREAM_OUTPUT | PIPE_BIND_COMMAND_ARGS_BUFFER | PIPE_BIND_QUERY_BUFFER;
      return true;
   }

   /* A YUY2 pixel pair is stored, and viewed, as one R8G8B8A8 texel. */
   const bool yuy2 = args->Format == DXGI_FORMAT_YUY2;
   templ->format = yuy2 ? PIPE_FORMAT_R8G8B8A8_UNORM : FormatTranslate(args->Format, sgd12_depth_resource(args->Flags));
   if (templ->format == PIPE_FORMAT_NONE || !args->Width || args->Width > UINT32_MAX || !args->MipLevels)
      return false;
   /* TODO: copies of a YUY2 resource address it in pixels rather than in stored texels */
   templ->width0 = yuy2 ? (unsigned)((args->Width + 1) / 2) : (unsigned)args->Width;
   templ->height0 = args->ResourceType == D3D12DDI_RT_TEXTURE1D ? 1 : MAX2(args->Height, 1u);
   templ->depth0 = args->ResourceType == D3D12DDI_RT_TEXTURE3D ? MAX2(args->DepthOrArraySize, (UINT16)1) : 1;
   templ->array_size = args->ResourceType == D3D12DDI_RT_TEXTURE3D ? 1 : MAX2(args->DepthOrArraySize, (UINT16)1);
   templ->last_level = args->MipLevels - 1;
   templ->nr_samples = args->SampleDesc.Count > 1 ? args->SampleDesc.Count : 0;
   templ->nr_storage_samples = templ->nr_samples;
   templ->bind = PIPE_BIND_SAMPLER_VIEW;
   if (args->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET)
      templ->bind |= PIPE_BIND_RENDER_TARGET;
   if (args->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL)
      templ->bind |= PIPE_BIND_DEPTH_STENCIL;
   if (args->Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS)
      templ->bind |= PIPE_BIND_SHADER_IMAGE;
   return true;
}

static bool
sgd12_texture_layout(struct pipe_screen *screen, const struct pipe_resource *templ, uint64_t *size, uint64_t *stride)
{
   uint64_t required = 0;
   struct pipe_resource *probe = screen->resource_create_unbacked(screen, templ, &required);

   if (!probe)
      return false;
   if (stride && !screen->resource_get_param(screen, NULL, probe, 0, 0, 0, PIPE_RESOURCE_PARAM_STRIDE, 0, stride))
      *stride = 0;
   pipe_resource_reference(&probe, NULL);
   *size = required;
   return required != 0;
}

static VOID APIENTRY
sgd12_check_resource_allocation_info(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATERESOURCE_0109 *args,
                                     D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS optimization, UINT32 alignment,
                                     UINT nodes, D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *info)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   struct pipe_resource templ;
   uint64_t size = 0;

   (void)optimization;
   (void)alignment;
   (void)nodes;
   memset(info, 0, sizeof(*info));
   info->ResourceDataSize = ~(UINT64)0;
   if (!sgd12_resource_template(args, &templ))
      return;
   if (templ.target == PIPE_BUFFER)
      size = templ.width0;
   else if (!sgd12_texture_layout(device->screen, &templ, &size, NULL))
      return;

   info->ResourceDataAlignment = templ.nr_samples > 1 ? SGD12_MSAA_PLACEMENT_ALIGNMENT : SGD12_PLACEMENT_ALIGNMENT;
   info->ResourceDataSize = align64(size, info->ResourceDataAlignment);
   /* FIXME: a row-major texture keeps the llvmpipe pitch instead of the D3D12 standard 256-byte pitch */
   info->Layout = args->Layout == D3D12DDI_TL_ROW_MAJOR ? D3D12DDI_TL_ROW_MAJOR : D3D12DDI_TL_UNDEFINED;
}

static D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
sgd12_calc_heap_and_resource_sizes(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATEHEAP_0001 *heap,
                                   const D3D12DDIARG_CREATERESOURCE_0109 *resource,
                                   D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session)
{
   D3D12DDI_HEAP_AND_RESOURCE_SIZES sizes = {};

   (void)handle;
   (void)session;
   sizes.Heap = heap ? sizeof(struct sgd12_heap) : 0;
   sizes.Resource = resource ? sizeof(struct sgd12_resource) : 0;
   return sizes;
}

static void
sgd12_register_buffer(struct sgd12_device *device, struct sgd12_resource *resource)
{
   assert(resource->type == D3D12DDI_RT_BUFFER && resource->cpu);
   AcquireSRWLockExclusive(&device->va_lock);
   device->buffers.insert(std::make_pair((uint64_t)(uintptr_t)resource->cpu, resource));
   ReleaseSRWLockExclusive(&device->va_lock);
   resource->mapped_va = true;
}

static void
sgd12_unregister_buffer(struct sgd12_device *device, struct sgd12_resource *resource)
{
   if (!resource->mapped_va)
      return;
   AcquireSRWLockExclusive(&device->va_lock);
   auto range = device->buffers.equal_range((uint64_t)(uintptr_t)resource->cpu);
   for (auto it = range.first; it != range.second; ++it) {
      if (it->second == resource) {
         device->buffers.erase(it);
         break;
      }
   }
   ReleaseSRWLockExclusive(&device->va_lock);
   resource->mapped_va = false;
}

struct sgd12_resource *
sgd12_lookup_buffer(struct sgd12_device *device, uint64_t va, uint64_t *offset)
{
   struct sgd12_resource *found = NULL;

   if (!va)
      return NULL;
   AcquireSRWLockShared(&device->va_lock);
   auto it = device->buffers.upper_bound(va);
   while (it != device->buffers.begin()) {
      --it;
      struct sgd12_resource *candidate = it->second;
      if (va < it->first + candidate->size) {
         found = candidate;
         break;
      }
   }
   ReleaseSRWLockShared(&device->va_lock);
   if (found && offset)
      *offset = va - (uint64_t)(uintptr_t)found->cpu;
   return found;
}

static bool
sgd12_shareable_texture(const D3D12DDIARG_CREATERESOURCE_0109 *args)
{
   return args->ResourceType == D3D12DDI_RT_TEXTURE2D && args->MipLevels == 1 && args->DepthOrArraySize == 1 &&
          args->SampleDesc.Count <= 1 && !sgd12_depth_resource(args->Flags);
}

/* A committed 2D texture lives in a kernel allocation that DWM's software D3D11 driver opens in place:
 * the DDI does not tell which resources the runtime is going to share. */
static bool
sgd12_allocate_shared(struct sgd12_device *device, struct sgd12_heap *heap, D3D12DDI_HRTRESOURCE rt,
                      const D3D12DDIARG_CREATERESOURCE_0109 *args, const struct pipe_resource *templ)
{
   SOFTGPU_SWD3D_ALLOCATION_DATA data = {};
   D3DDDI_ALLOCATIONINFO info = {};
   D3DDDICB_ALLOCATE allocate = {};
   D3DDDICB_LOCK lock = {};
   uint64_t size = 0, stride = 0;

   if (!device->kt.pfnAllocateCb || !device->kt.pfnLockCb || !rt.handle)
      return false;
   if (!sgd12_texture_layout(device->screen, templ, &size, &stride) || !stride || stride > UINT32_MAX ||
       heap->size > SOFTGPU_MAX_SWD3D_ALLOCATION_SIZE)
      return false;
   assert(size <= heap->size);

   data.Width = templ->width0;
   data.Height = templ->height0;
   data.BitsPerPixel = util_format_get_blocksizebits(templ->format);
   data.Magic = SOFTGPU_SWD3D_ALLOCATION_MAGIC;
   data.Version = SOFTGPU_SWD3D_ALLOCATION_VERSION;
   data.ByteSize = (ULONG)heap->size;
   data.Stride = (ULONG)stride;
   data.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   data.Usage = D3D10_DDI_USAGE_DEFAULT;
   data.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
   if (args->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET)
      data.BindFlags |= D3D10_DDI_BIND_RENDER_TARGET;
   if (args->Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS)
      data.BindFlags |= D3D11_DDI_BIND_UNORDERED_ACCESS;
   data.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
   data.Format = args->Format;
   data.SampleCount = 1;
   data.MipLevels = 1;
   data.ArraySize = 1;
   data.Depth = 1;

   info.pPrivateDriverData = &data;
   info.PrivateDriverDataSize = sizeof(data);
   info.VidPnSourceId = D3DDDI_ID_UNINITIALIZED;
   allocate.hResource = rt.handle;
   allocate.NumAllocations = 1;
   allocate.pAllocationInfo = &info;
   if (FAILED(device->kt.pfnAllocateCb(device->rt.handle, &allocate)) || !info.hAllocation)
      return false;

   lock.hAllocation = info.hAllocation;
   lock.Flags.IgnoreSync = 1;
   if (FAILED(device->kt.pfnLockCb(device->rt.handle, &lock)) || !lock.pData) {
      D3DDDICB_DEALLOCATE deallocate = {};
      deallocate.hResource = rt.handle;
      device->kt.pfnDeallocateCb(device->rt.handle, &deallocate);
      return false;
   }
   heap->memory = static_cast<uint8_t *>(lock.pData);
   heap->allocation = info.hAllocation;
   heap->rt_resource = rt.handle;
   return true;
}

static bool
sgd12_allocate_private(struct sgd12_heap *heap)
{
   if (!heap->size || heap->size > SIZE_MAX)
      return false;
   heap->memory = static_cast<uint8_t *>(VirtualAlloc(NULL, (SIZE_T)heap->size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
   heap->owned = heap->memory != NULL;
   return heap->owned;
}

static void
sgd12_free_heap(struct sgd12_device *device, struct sgd12_heap *heap)
{
   if (heap->allocation) {
      D3DDDICB_UNLOCK unlock = {};
      D3DDDICB_DEALLOCATE deallocate = {};
      unlock.NumAllocations = 1;
      unlock.phAllocations = &heap->allocation;
      device->kt.pfnUnlockCb(device->rt.handle, &unlock);
      if (heap->rt_resource) {
         deallocate.hResource = heap->rt_resource;
      } else {
         deallocate.NumAllocations = 1;
         deallocate.HandleList = &heap->allocation;
      }
      device->kt.pfnDeallocateCb(device->rt.handle, &deallocate);
   } else if (heap->owned) {
      VirtualFree(heap->memory, 0, MEM_RELEASE);
   }
   heap->memory = NULL;
   heap->allocation = 0;
   heap->owned = false;
}

static void
sgd12_destroy_views(struct sgd12_device *device, struct sgd12_resource *resource)
{
   (void)device;
   for (struct sgd12_view *view = resource->views, *next; view; view = next) {
      next = view->next;
      if (view->sampler_view)
         pipe_sampler_view_reference(&view->sampler_view, NULL);
      FREE(view);
   }
   resource->views = NULL;
}

static HRESULT
sgd12_bind_resource(struct sgd12_device *device, struct sgd12_resource *resource,
                    const D3D12DDIARG_CREATERESOURCE_0109 *args)
{
   struct pipe_resource templ;

   if (!sgd12_resource_template(args, &templ))
      return E_INVALIDARG;
   resource->cpu = resource->heap->memory + resource->offset;
   if (templ.target == PIPE_BUFFER) {
      resource->size = templ.width0;
   } else if (!sgd12_texture_layout(device->screen, &templ, &resource->size, NULL)) {
      return E_INVALIDARG;
   }
   if (resource->offset + resource->size > resource->heap->size)
      return E_INVALIDARG;
   resource->pipe = device->screen->resource_from_user_memory(device->screen, &templ, resource->cpu);
   if (!resource->pipe)
      return E_OUTOFMEMORY;
   if (resource->type == D3D12DDI_RT_BUFFER)
      sgd12_register_buffer(device, resource);
   return S_OK;
}

static void
sgd12_init_resource(struct sgd12_device *device, struct sgd12_resource *resource,
                    const D3D12DDIARG_CREATERESOURCE_0109 *args)
{
   resource->device = device;
   resource->type = args->ResourceType;
   resource->width = args->Width;
   resource->height = args->Height;
   resource->depth_or_array = args->DepthOrArraySize;
   resource->mip_levels = args->MipLevels;
   resource->format = args->Format;
   resource->samples = args->SampleDesc.Count;
   resource->flags = args->Flags;
   resource->layout = args->Layout;
   InitializeSRWLock(&resource->view_lock);
}

static HRESULT APIENTRY
sgd12_create_heap_and_resource(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATEHEAP_0001 *heap_args,
                               D3D12DDI_HHEAP heap_handle, D3D12DDI_HRTRESOURCE rt,
                               const D3D12DDIARG_CREATERESOURCE_0109 *args, const D3D12DDI_CLEAR_VALUES *clear,
                               D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session, D3D12DDI_HRESOURCE resource_handle)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   struct sgd12_heap *heap = NULL;
   HRESULT hr;

   (void)clear;
   (void)session;
   if (!args || !resource_handle.pDrvPrivate)
      return E_INVALIDARG;

   struct sgd12_resource *resource = new (resource_handle.pDrvPrivate) sgd12_resource();
   sgd12_init_resource(device, resource, args);

   if (heap_args) {
      if (!heap_handle.pDrvPrivate)
         return E_INVALIDARG;
      heap = new (heap_handle.pDrvPrivate) sgd12_heap();
      heap->size = heap_args->ByteSize;
      struct pipe_resource templ;
      if (sgd12_shareable_texture(args) && sgd12_resource_template(args, &templ))
         sgd12_allocate_shared(device, heap, rt, args, &templ);
      if (!heap->memory && !sgd12_allocate_private(heap))
         return E_OUTOFMEMORY;
      if (args->ResourceType == D3D12DDI_RT_BUFFER)
         heap->buffer = resource;
      resource->heap = heap;
      resource->offset = 0;
   } else if (args->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate) {
      struct sgd12_resource *parent = sgd12_resource_from(args->ReuseBufferGPUVA.BaseAddress.UMD.hResource);
      assert(parent->heap && parent->type == D3D12DDI_RT_BUFFER);
      resource->heap = parent->heap;
      resource->offset = parent->offset + args->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
   } else {
      /* TODO: reserved resources; tiled resources are reported unsupported */
      return E_NOTIMPL;
   }

   if (FAILED(hr = sgd12_bind_resource(device, resource, args))) {
      if (heap) {
         sgd12_free_heap(device, heap);
         heap->~sgd12_heap();
         memset(heap, 0, sizeof(*heap));
      }
      resource->~sgd12_resource();
      memset(resource, 0, sizeof(*resource));
      return hr;
   }
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_heap_and_resource(D3D12DDI_HDEVICE handle, D3D12DDI_HHEAP heap_handle,
                                D3D12DDI_HRESOURCE resource_handle)
{
   struct sgd12_device *device = sgd12_device_from(handle);

   if (resource_handle.pDrvPrivate) {
      struct sgd12_resource *resource = sgd12_resource_from(resource_handle);
      if (resource->device) {
         sgd12_unregister_buffer(device, resource);
         sgd12_destroy_views(device, resource);
         pipe_resource_reference(&resource->pipe, NULL);
         resource->~sgd12_resource();
      }
   }
   if (heap_handle.pDrvPrivate) {
      struct sgd12_heap *heap = static_cast<struct sgd12_heap *>(heap_handle.pDrvPrivate);
      sgd12_free_heap(device, heap);
      heap->~sgd12_heap();
   }
}

static D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
sgd12_calc_opened_sizes(D3D12DDI_HDEVICE handle, const D3D12DDIARG_OPENHEAP_0003 *args,
                        D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session)
{
   D3D12DDI_HEAP_AND_RESOURCE_SIZES sizes = {};

   (void)handle;
   (void)args;
   (void)session;
   sizes.Heap = sizeof(struct sgd12_heap);
   sizes.Resource = sizeof(struct sgd12_resource);
   return sizes;
}

static HRESULT APIENTRY
sgd12_open_heap_and_resource(D3D12DDI_HDEVICE handle, const D3D12DDIARG_OPENHEAP_0003 *args,
                             D3D12DDI_HHEAP heap_handle, D3D12DDI_HRTRESOURCE rt,
                             D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session, D3D12DDI_HRESOURCE resource_handle)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   const SOFTGPU_SWD3D_ALLOCATION_DATA *data;
   D3D12DDIARG_CREATERESOURCE_0109 desc = {};
   struct pipe_resource templ;
   uint64_t size = 0, stride = 0;
   D3DDDICB_LOCK lock = {};

   (void)session;
   if (!args || args->NumAllocations != 1 || !args->pOpenAllocationInfo ||
       args->pOpenAllocationInfo[0].PrivateDriverDataSize != sizeof(*data) ||
       !args->pOpenAllocationInfo[0].pPrivateDriverData)
      return E_INVALIDARG;
   data = static_cast<const SOFTGPU_SWD3D_ALLOCATION_DATA *>(args->pOpenAllocationInfo[0].pPrivateDriverData);
   if (data->Magic != SOFTGPU_SWD3D_ALLOCATION_MAGIC || data->Version != SOFTGPU_SWD3D_ALLOCATION_VERSION ||
       data->ResourceDimension != D3D10DDIRESOURCE_TEXTURE2D || data->MipLevels != 1 || data->ArraySize != 1 ||
       data->SampleCount > 1)
      return E_INVALIDARG;

   desc.ResourceType = D3D12DDI_RT_TEXTURE2D;
   desc.Width = data->Width;
   desc.Height = data->Height;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = static_cast<DXGI_FORMAT>(data->Format);
   desc.SampleDesc.Count = 1;
   if (data->BindFlags & D3D10_DDI_BIND_RENDER_TARGET)
      desc.Flags = static_cast<D3D12DDI_RESOURCE_FLAGS_0003>(desc.Flags | D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET);
   if (!sgd12_resource_template(&desc, &templ) || !sgd12_texture_layout(device->screen, &templ, &size, &stride))
      return E_INVALIDARG;
   /* FIXME: a shared surface whose pitch differs from the llvmpipe layout cannot be opened in place */
   if (stride != data->Stride || size > data->ByteSize)
      return E_INVALIDARG;

   lock.hAllocation = args->pOpenAllocationInfo[0].hAllocation;
   lock.Flags.IgnoreSync = 1;
   if (FAILED(device->kt.pfnLockCb(device->rt.handle, &lock)) || !lock.pData)
      return E_FAIL;

   struct sgd12_heap *heap = new (heap_handle.pDrvPrivate) sgd12_heap();
   heap->memory = static_cast<uint8_t *>(lock.pData);
   heap->size = data->ByteSize;
   heap->allocation = lock.hAllocation;
   (void)rt;
   struct sgd12_resource *resource = new (resource_handle.pDrvPrivate) sgd12_resource();
   sgd12_init_resource(device, resource, &desc);
   resource->heap = heap;
   HRESULT hr = sgd12_bind_resource(device, resource, &desc);
   if (FAILED(hr)) {
      D3DDDICB_UNLOCK unlock = {};
      unlock.NumAllocations = 1;
      unlock.phAllocations = &heap->allocation;
      device->kt.pfnUnlockCb(device->rt.handle, &unlock);
      heap->allocation = 0;
      heap->memory = NULL;
   }
   return hr;
}

static HRESULT APIENTRY
sgd12_map_heap(D3D12DDI_HDEVICE handle, D3D12DDI_HHEAP heap_handle, VOID **data)
{
   (void)handle;
   struct sgd12_heap *heap = static_cast<struct sgd12_heap *>(heap_handle.pDrvPrivate);
   if (!heap || !heap->memory || !data)
      return E_INVALIDARG;
   *data = heap->memory;
   return S_OK;
}

static VOID APIENTRY
sgd12_unmap_heap(D3D12DDI_HDEVICE handle, D3D12DDI_HHEAP heap_handle)
{
   (void)handle;
   (void)heap_handle;
}

static D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY
sgd12_check_resource_va(D3D12DDI_HDEVICE handle, D3D12DDI_HRESOURCE resource_handle)
{
   (void)handle;
   struct sgd12_resource *resource = sgd12_resource_from(resource_handle);
   return resource->type == D3D12DDI_RT_BUFFER ? (D3D12DDI_GPU_VIRTUAL_ADDRESS)(uintptr_t)resource->cpu : 0;
}

static VOID APIENTRY
sgd12_check_subresource_info(D3D12DDI_HDEVICE handle, D3D12DDI_HRESOURCE resource_handle, UINT subresource,
                             D3D12DDI_SUBRESOURCE_INFO *info)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   struct sgd12_resource *resource = sgd12_resource_from(resource_handle);
   uint64_t value = 0;

   memset(info, 0, sizeof(*info));
   if (!resource->pipe || resource->type == D3D12DDI_RT_BUFFER || !resource->mip_levels)
      return;
   unsigned level = subresource % resource->mip_levels;
   unsigned layer = subresource / resource->mip_levels;
   if (device->screen->resource_get_param(device->screen, NULL, resource->pipe, 0, layer, level,
                                          PIPE_RESOURCE_PARAM_OFFSET, 0, &value))
      info->Offset = value;
   if (device->screen->resource_get_param(device->screen, NULL, resource->pipe, 0, layer, level,
                                          PIPE_RESOURCE_PARAM_STRIDE, 0, &value))
      info->RowStride = value;
   if (device->screen->resource_get_param(device->screen, NULL, resource->pipe, 0, layer, level,
                                          PIPE_RESOURCE_PARAM_LAYER_STRIDE, 0, &value))
      info->DepthStride = value;
}

static VOID APIENTRY
sgd12_check_existing_allocation_info(D3D12DDI_HDEVICE handle, D3D12DDI_HRESOURCE resource_handle,
                                     D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *info)
{
   (void)handle;
   struct sgd12_resource *resource = sgd12_resource_from(resource_handle);
   memset(info, 0, sizeof(*info));
   info->ResourceDataAlignment = resource->samples > 1 ? SGD12_MSAA_PLACEMENT_ALIGNMENT : SGD12_PLACEMENT_ALIGNMENT;
   info->ResourceDataSize = align64(resource->size, info->ResourceDataAlignment);
   info->Layout = resource->layout;
}

static D3DKMT_HANDLE APIENTRY
sgd12_check_allocation_handle(D3D12DDI_HDEVICE handle, D3D10DDI_HRESOURCE resource_handle)
{
   (void)handle;
   struct sgd12_resource *resource = static_cast<struct sgd12_resource *>(resource_handle.pDrvPrivate);
   return resource && resource->heap ? resource->heap->allocation : 0;
}

/* Descriptor heaps */

static SIZE_T APIENTRY
sgd12_calc_descriptor_heap_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_descriptor_heap);
}

static HRESULT APIENTRY
sgd12_create_descriptor_heap(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *args,
                             D3D12DDI_HDESCRIPTORHEAP heap_handle)
{
   (void)handle;
   if (!args)
      return E_INVALIDARG;
   struct sgd12_descriptor_heap *heap = new (heap_handle.pDrvPrivate) sgd12_descriptor_heap();
   heap->type = args->Type;
   heap->count = args->NumDescriptors;
   /* An empty heap still has a heap start of its own. */
   heap->memory = static_cast<uint8_t *>(VirtualAlloc(NULL, (SIZE_T)MAX2(args->NumDescriptors, 1u) * SGD12_DESCRIPTOR_SIZE,
                                                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
   return heap->memory ? S_OK : E_OUTOFMEMORY;
}

static VOID APIENTRY
sgd12_destroy_descriptor_heap(D3D12DDI_HDEVICE handle, D3D12DDI_HDESCRIPTORHEAP heap_handle)
{
   (void)handle;
   struct sgd12_descriptor_heap *heap = static_cast<struct sgd12_descriptor_heap *>(heap_handle.pDrvPrivate);
   if (heap->memory)
      VirtualFree(heap->memory, 0, MEM_RELEASE);
   heap->~sgd12_descriptor_heap();
}

static UINT APIENTRY
sgd12_get_descriptor_size(D3D12DDI_HDEVICE handle, D3D12DDI_DESCRIPTOR_HEAP_TYPE type)
{
   (void)handle;
   (void)type;
   return SGD12_DESCRIPTOR_SIZE;
}

static D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY
sgd12_get_cpu_heap_start(D3D12DDI_HDEVICE handle, D3D12DDI_HDESCRIPTORHEAP heap_handle)
{
   (void)handle;
   D3D12DDI_CPU_DESCRIPTOR_HANDLE start;
   start.ptr = (SIZE_T)static_cast<struct sgd12_descriptor_heap *>(heap_handle.pDrvPrivate)->memory;
   return start;
}

static D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY
sgd12_get_gpu_heap_start(D3D12DDI_HDEVICE handle, D3D12DDI_HDESCRIPTORHEAP heap_handle)
{
   (void)handle;
   D3D12DDI_GPU_DESCRIPTOR_HANDLE start;
   start.ptr = (UINT64)(uintptr_t)static_cast<struct sgd12_descriptor_heap *>(heap_handle.pDrvPrivate)->memory;
   return start;
}

static VOID APIENTRY
sgd12_copy_descriptors(D3D12DDI_HDEVICE handle, UINT dest_count, const D3D12DDI_CPU_DESCRIPTOR_HANDLE *dest_starts,
                       const UINT *dest_sizes, UINT src_count, const D3D12DDI_CPU_DESCRIPTOR_HANDLE *src_starts,
                       const UINT *src_sizes, D3D12DDI_DESCRIPTOR_HEAP_TYPE type)
{
   UINT dest_range = 0, dest_index = 0, src_range = 0, src_index = 0;

   (void)handle;
   (void)type;
   while (dest_range < dest_count && src_range < src_count) {
      UINT dest_size = dest_sizes ? dest_sizes[dest_range] : 1;
      UINT src_size = src_sizes ? src_sizes[src_range] : 1;
      UINT n = MIN2(dest_size - dest_index, src_size - src_index);
      memcpy((uint8_t *)dest_starts[dest_range].ptr + (SIZE_T)dest_index * SGD12_DESCRIPTOR_SIZE,
             (const uint8_t *)src_starts[src_range].ptr + (SIZE_T)src_index * SGD12_DESCRIPTOR_SIZE,
             (SIZE_T)n * SGD12_DESCRIPTOR_SIZE);
      dest_index += n;
      src_index += n;
      if (dest_index == dest_size) {
         ++dest_range;
         dest_index = 0;
      }
      if (src_index == src_size) {
         ++src_range;
         src_index = 0;
      }
   }
}

static VOID APIENTRY
sgd12_copy_descriptors_simple(D3D12DDI_HDEVICE handle, UINT count, D3D12DDI_CPU_DESCRIPTOR_HANDLE dest,
                              D3D12DDI_CPU_DESCRIPTOR_HANDLE src, D3D12DDI_DESCRIPTOR_HEAP_TYPE type)
{
   (void)handle;
   (void)type;
   memmove((void *)dest.ptr, (const void *)src.ptr, (SIZE_T)count * SGD12_DESCRIPTOR_SIZE);
}

/* Views */

static unsigned
sgd12_swizzle(UINT mapping, unsigned component)
{
   switch ((mapping >> (component * 3)) & 7u) {
   case 0: return PIPE_SWIZZLE_X;
   case 1: return PIPE_SWIZZLE_Y;
   case 2: return PIPE_SWIZZLE_Z;
   case 3: return PIPE_SWIZZLE_W;
   case 4: return PIPE_SWIZZLE_0;
   default: return PIPE_SWIZZLE_1;
   }
}

static enum pipe_format
sgd12_view_format(DXGI_FORMAT format, bool depth)
{
   if (format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_R32_TYPELESS)
      return PIPE_FORMAT_R32_UINT;
   return FormatTranslate(format, depth);
}

static struct sgd12_view *
sgd12_find_view(struct sgd12_resource *resource, enum sgd12_view_kind kind, const void *key, unsigned key_size)
{
   assert(key_size <= sizeof(((struct sgd12_view *)NULL)->key));
   for (struct sgd12_view *view = resource->views; view; view = view->next) {
      if (view->kind == kind && view->key_size == key_size && !memcmp(view->key, key, key_size))
         return view;
   }
   return NULL;
}

static struct sgd12_view *
sgd12_new_view(struct sgd12_resource *resource, enum sgd12_view_kind kind, const void *key, unsigned key_size)
{
   struct sgd12_view *view = CALLOC_STRUCT(sgd12_view);

   if (!view)
      return NULL;
   view->kind = kind;
   view->resource = resource;
   memcpy(view->key, key, key_size);
   view->key_size = key_size;
   return view;
}

static void
sgd12_publish_view(struct sgd12_resource *resource, struct sgd12_view *view)
{
   view->next = resource->views;
   resource->views = view;
}

static void
sgd12_write_view(SIZE_T dest, struct sgd12_view *view)
{
   struct sgd12_descriptor *descriptor = sgd12_descriptor_from(dest);
   memset(descriptor, 0, sizeof(*descriptor));
   descriptor->type = SGD12_DESC_VIEW;
   descriptor->view = view;
}

static struct pipe_sampler_view *
sgd12_create_sampler_view(struct sgd12_device *device, struct pipe_resource *resource,
                          const struct pipe_sampler_view *templ)
{
   AcquireSRWLockExclusive(&device->aux_lock);
   struct pipe_sampler_view *view = device->aux->create_sampler_view(device->aux, resource, templ);
   ReleaseSRWLockExclusive(&device->aux_lock);
   return view;
}

struct pipe_sampler_view *
sgd12_buffer_sampler_view(struct sgd12_device *device, struct sgd12_resource *resource, uint64_t offset,
                          uint64_t size, enum pipe_format format)
{
   struct { uint64_t offset, size; uint32_t format, root; } key = { offset, size, format, 1 };
   struct sgd12_view *view;

   AcquireSRWLockExclusive(&resource->view_lock);
   if (!(view = sgd12_find_view(resource, SGD12_VIEW_SRV, &key, sizeof(key))) &&
       (view = sgd12_new_view(resource, SGD12_VIEW_SRV, &key, sizeof(key)))) {
      struct pipe_sampler_view templ;
      u_sampler_view_default_template(&templ, resource->pipe, format);
      templ.u.buf.offset = (unsigned)offset;
      templ.u.buf.size = (unsigned)size;
      if (!(view->sampler_view = sgd12_create_sampler_view(device, resource->pipe, &templ))) {
         FREE(view);
         view = NULL;
      } else {
         sgd12_publish_view(resource, view);
      }
   }
   ReleaseSRWLockExclusive(&resource->view_lock);
   return view ? view->sampler_view : NULL;
}

static VOID APIENTRY
sgd12_create_srv(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *args,
                 D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   struct sgd12_resource *resource = sgd12_resource_from(args->hDrvResource);
   struct sgd12_view *view;

   if (!resource) {
      sgd12_write_view(dest.ptr, NULL);
      return;
   }

   AcquireSRWLockExclusive(&resource->view_lock);
   if (!(view = sgd12_find_view(resource, SGD12_VIEW_SRV, args, sizeof(*args))) &&
       (view = sgd12_new_view(resource, SGD12_VIEW_SRV, args, sizeof(*args)))) {
      struct pipe_sampler_view templ;
      enum pipe_format format = sgd12_view_format(args->Format, false);
      u_sampler_view_default_template(&templ, resource->pipe, format);
      templ.swizzle_r = sgd12_swizzle(args->Shader4ComponentMapping, 0);
      templ.swizzle_g = sgd12_swizzle(args->Shader4ComponentMapping, 1);
      templ.swizzle_b = sgd12_swizzle(args->Shader4ComponentMapping, 2);
      templ.swizzle_a = sgd12_swizzle(args->Shader4ComponentMapping, 3);
      switch (args->ResourceDimension) {
      case D3D12DDI_RD_BUFFER: {
         unsigned element = args->Buffer.StructureByteStride ? args->Buffer.StructureByteStride
                            : (args->Buffer.Flags & D3D12DDI_BUFFER_SRV_FLAG_RAW) ? 4u
                            : util_format_get_blocksize(format);
         templ.target = PIPE_BUFFER;
         templ.u.buf.offset = (unsigned)(args->Buffer.FirstElement * element);
         templ.u.buf.size = args->Buffer.NumElements * element;
         break;
      }
      case D3D12DDI_RD_TEXTURE1D:
         templ.u.tex.first_level = args->Tex1D.MostDetailedMip;
         templ.u.tex.last_level = args->Tex1D.MostDetailedMip + args->Tex1D.MipLevels - 1;
         templ.u.tex.first_layer = args->Tex1D.FirstArraySlice;
         templ.u.tex.last_layer = args->Tex1D.FirstArraySlice + MAX2(args->Tex1D.ArraySize, 1u) - 1;
         break;
      case D3D12DDI_RD_TEXTURE2D:
         templ.u.tex.first_level = args->Tex2D.MostDetailedMip;
         templ.u.tex.last_level = args->Tex2D.MostDetailedMip + args->Tex2D.MipLevels - 1;
         templ.u.tex.first_layer = args->Tex2D.FirstArraySlice;
         templ.u.tex.last_layer = args->Tex2D.FirstArraySlice + MAX2(args->Tex2D.ArraySize, 1u) - 1;
         break;
      case D3D12DDI_RD_TEXTURE3D:
         templ.u.tex.first_level = args->Tex3D.MostDetailedMip;
         templ.u.tex.last_level = args->Tex3D.MostDetailedMip + args->Tex3D.MipLevels - 1;
         break;
      case D3D12DDI_RD_TEXTURECUBE:
         templ.target = args->TexCube.NumCubes > 1 ? PIPE_TEXTURE_CUBE_ARRAY : PIPE_TEXTURE_CUBE;
         templ.u.tex.first_level = args->TexCube.MostDetailedMip;
         templ.u.tex.last_level = args->TexCube.MostDetailedMip + args->TexCube.MipLevels - 1;
         templ.u.tex.first_layer = args->TexCube.First2DArrayFace;
         templ.u.tex.last_layer = args->TexCube.First2DArrayFace + 6 * MAX2(args->TexCube.NumCubes, 1u) - 1;
         break;
      default:
         break;
      }
      if (templ.target != PIPE_BUFFER && templ.u.tex.last_level >= resource->mip_levels)
         templ.u.tex.last_level = resource->mip_levels - 1;
      if (!(view->sampler_view = sgd12_create_sampler_view(device, resource->pipe, &templ))) {
         FREE(view);
         view = NULL;
      } else {
         sgd12_publish_view(resource, view);
      }
   }
   ReleaseSRWLockExclusive(&resource->view_lock);
   sgd12_write_view(dest.ptr, view);
}

static VOID APIENTRY
sgd12_create_uav(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *args,
                 D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
   struct sgd12_resource *resource = sgd12_resource_from(args->hDrvResource);
   struct sgd12_view *view;

   (void)handle;
   if (!resource) {
      sgd12_write_view(dest.ptr, NULL);
      return;
   }

   AcquireSRWLockExclusive(&resource->view_lock);
   if (!(view = sgd12_find_view(resource, SGD12_VIEW_UAV, args, sizeof(*args))) &&
       (view = sgd12_new_view(resource, SGD12_VIEW_UAV, args, sizeof(*args)))) {
      struct pipe_image_view *image = &view->image;
      image->resource = resource->pipe;
      image->format = sgd12_view_format(args->Format, false);
      image->access = PIPE_IMAGE_ACCESS_READ_WRITE;
      image->shader_access = PIPE_IMAGE_ACCESS_READ_WRITE;
      switch (args->ResourceDimension) {
      case D3D12DDI_RD_BUFFER: {
         unsigned element = args->Buffer.StructureByteStride ? args->Buffer.StructureByteStride
                            : (args->Buffer.Flags & D3D12DDI_BUFFER_UAV_FLAG_RAW) ? 4u
                            : util_format_get_blocksize(image->format);
         image->u.buf.offset = (unsigned)(args->Buffer.FirstElement * element);
         image->u.buf.size = args->Buffer.NumElements * element;
         if (args->Buffer.hDrvCounterResource.pDrvPrivate) {
            view->counter = sgd12_resource_from(args->Buffer.hDrvCounterResource);
            view->counter_offset = args->Buffer.CounterOffsetInBytes;
         }
         break;
      }
      case D3D12DDI_RD_TEXTURE1D:
         image->u.tex.level = args->Tex1D.MipSlice;
         image->u.tex.first_layer = args->Tex1D.FirstArraySlice;
         image->u.tex.last_layer = args->Tex1D.FirstArraySlice + MAX2(args->Tex1D.ArraySize, 1u) - 1;
         break;
      case D3D12DDI_RD_TEXTURE2D:
         image->u.tex.level = args->Tex2D.MipSlice;
         image->u.tex.first_layer = args->Tex2D.FirstArraySlice;
         image->u.tex.last_layer = args->Tex2D.FirstArraySlice + MAX2(args->Tex2D.ArraySize, 1u) - 1;
         break;
      case D3D12DDI_RD_TEXTURE3D:
         image->u.tex.level = args->Tex3D.MipSlice;
         image->u.tex.first_layer = args->Tex3D.FirstW;
         image->u.tex.last_layer = args->Tex3D.FirstW + MAX2(args->Tex3D.WSize, 1u) - 1;
         break;
      default:
         break;
      }
      sgd12_publish_view(resource, view);
   }
   ReleaseSRWLockExclusive(&resource->view_lock);
   sgd12_write_view(dest.ptr, view);
}

static void
sgd12_surface(struct sgd12_view *view, struct sgd12_resource *resource, enum pipe_format format, unsigned level,
              unsigned first_layer, unsigned layers)
{
   view->surface.texture = resource->pipe;
   view->surface.format = format;
   view->surface.level = level;
   view->surface.first_layer = first_layer;
   view->surface.last_layer = first_layer + MAX2(layers, 1u) - 1;
}

static VOID APIENTRY
sgd12_create_rtv(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *args,
                 D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
   struct sgd12_resource *resource = sgd12_resource_from(args->hDrvResource);
   struct sgd12_view *view;

   (void)handle;
   if (!resource) {
      sgd12_write_view(dest.ptr, NULL);
      return;
   }
   AcquireSRWLockExclusive(&resource->view_lock);
   if (!(view = sgd12_find_view(resource, SGD12_VIEW_RTV, args, sizeof(*args))) &&
       (view = sgd12_new_view(resource, SGD12_VIEW_RTV, args, sizeof(*args)))) {
      enum pipe_format format = sgd12_view_format(args->Format, false);
      switch (args->ResourceDimension) {
      case D3D12DDI_RD_TEXTURE1D:
         sgd12_surface(view, resource, format, args->Tex1D.MipSlice, args->Tex1D.FirstArraySlice, args->Tex1D.ArraySize);
         break;
      case D3D12DDI_RD_TEXTURE3D:
         sgd12_surface(view, resource, format, args->Tex3D.MipSlice, args->Tex3D.FirstW, args->Tex3D.WSize);
         break;
      case D3D12DDI_RD_TEXTURECUBE:
         sgd12_surface(view, resource, format, args->TexCube.MipSlice, args->TexCube.FirstArraySlice,
                       args->TexCube.ArraySize);
         break;
      default:
         /* TODO: render target views of buffers */
         sgd12_surface(view, resource, format, args->Tex2D.MipSlice, args->Tex2D.FirstArraySlice, args->Tex2D.ArraySize);
         break;
      }
      sgd12_publish_view(resource, view);
   }
   ReleaseSRWLockExclusive(&resource->view_lock);
   sgd12_write_view(dest.ptr, view);
}

static VOID APIENTRY
sgd12_create_dsv(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *args,
                 D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
   struct sgd12_resource *resource = sgd12_resource_from(args->hDrvResource);
   struct sgd12_view *view;

   (void)handle;
   if (!resource) {
      sgd12_write_view(dest.ptr, NULL);
      return;
   }
   AcquireSRWLockExclusive(&resource->view_lock);
   if (!(view = sgd12_find_view(resource, SGD12_VIEW_DSV, args, sizeof(*args))) &&
       (view = sgd12_new_view(resource, SGD12_VIEW_DSV, args, sizeof(*args)))) {
      enum pipe_format format = FormatTranslate(args->Format, true);
      if (args->ResourceDimension == D3D12DDI_RD_TEXTURE1D)
         sgd12_surface(view, resource, format, args->Tex1D.MipSlice, args->Tex1D.FirstArraySlice, args->Tex1D.ArraySize);
      else
         sgd12_surface(view, resource, format, args->Tex2D.MipSlice, args->Tex2D.FirstArraySlice, args->Tex2D.ArraySize);
      view->read_only_depth = (args->Flags & D3D12DDI_CREATE_DSV_FLAG_READ_ONLY_DEPTH) != 0;
      view->read_only_stencil = (args->Flags & D3D12DDI_CREATE_DSV_FLAG_READ_ONLY_STENCIL) != 0;
      sgd12_publish_view(resource, view);
   }
   ReleaseSRWLockExclusive(&resource->view_lock);
   sgd12_write_view(dest.ptr, view);
}

static VOID APIENTRY
sgd12_create_cbv(D3D12DDI_HDEVICE handle, const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *desc,
                 D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
   struct sgd12_descriptor *descriptor = sgd12_descriptor_from(dest.ptr);

   (void)handle;
   memset(descriptor, 0, sizeof(*descriptor));
   descriptor->type = SGD12_DESC_CBV;
   if (desc) {
      descriptor->cbv_va = desc->BufferLocation;
      descriptor->cbv_size = desc->SizeInBytes;
   }
}

/* Samplers */

static unsigned
sgd12_wrap(D3D12DDI_TEXTURE_ADDRESS_MODE mode)
{
   switch (mode) {
   case D3D12DDI_TEXTURE_ADDRESS_MODE_MIRROR: return PIPE_TEX_WRAP_MIRROR_REPEAT;
   case D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP: return PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   case D3D12DDI_TEXTURE_ADDRESS_MODE_BORDER: return PIPE_TEX_WRAP_CLAMP_TO_BORDER;
   case D3D12DDI_TEXTURE_ADDRESS_MODE_MIRRORONCE: return PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE;
   default: return PIPE_TEX_WRAP_REPEAT;
   }
}

void
sgd12_sampler_state(const D3D12DDI_SAMPLER_DESC_0096 *desc, bool uint_border, struct pipe_sampler_state *state)
{
   unsigned filter = (unsigned)desc->Filter;

   memset(state, 0, sizeof(*state));
   state->wrap_s = sgd12_wrap(desc->AddressU);
   state->wrap_t = sgd12_wrap(desc->AddressV);
   state->wrap_r = sgd12_wrap(desc->AddressW);
   state->mag_img_filter = (filter & 0x4u) ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
   state->min_img_filter = (filter & 0x10u) ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
   state->min_mip_filter = (filter & 0x1u) ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST;
   if (filter & 0x40u) {
      state->mag_img_filter = PIPE_TEX_FILTER_LINEAR;
      state->min_img_filter = PIPE_TEX_FILTER_LINEAR;
      state->min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR;
      state->max_anisotropy = MIN2(desc->MaxAnisotropy, 16u);
   }
   if ((filter & 0x180u) == 0x80u) {
      state->compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
      state->compare_func = desc->ComparisonFunc ? (unsigned)desc->ComparisonFunc - 1 : PIPE_FUNC_NEVER;
   } else if ((filter & 0x180u) == 0x100u) {
      state->reduction_mode = PIPE_TEX_REDUCTION_MIN;
   } else if ((filter & 0x180u) == 0x180u) {
      state->reduction_mode = PIPE_TEX_REDUCTION_MAX;
   }
   state->lod_bias = desc->MipLODBias;
   state->min_lod = desc->MinLOD;
   state->max_lod = desc->MaxLOD;
   state->border_color_is_integer = uint_border;
   memcpy(state->border_color.ui, desc->UintBorderColor, sizeof(state->border_color.ui));
}

struct sgd12_sampler *
sgd12_intern_sampler(struct sgd12_device *device, const struct pipe_sampler_state *state)
{
   struct sgd12_sampler *found = NULL;

   AcquireSRWLockShared(&device->sampler_lock);
   for (struct sgd12_sampler *sampler : device->samplers) {
      if (!memcmp(&sampler->state, state, sizeof(*state))) {
         found = sampler;
         break;
      }
   }
   ReleaseSRWLockShared(&device->sampler_lock);
   if (found)
      return found;

   AcquireSRWLockExclusive(&device->sampler_lock);
   for (struct sgd12_sampler *sampler : device->samplers) {
      if (!memcmp(&sampler->state, state, sizeof(*state))) {
         found = sampler;
         break;
      }
   }
   if (!found && (found = CALLOC_STRUCT(sgd12_sampler))) {
      found->state = *state;
      AcquireSRWLockExclusive(&device->aux_lock);
      found->cso = device->aux->create_sampler_state(device->aux, state);
      ReleaseSRWLockExclusive(&device->aux_lock);
      device->samplers.push_back(found);
   }
   ReleaseSRWLockExclusive(&device->sampler_lock);
   return found;
}

static VOID APIENTRY
sgd12_create_sampler(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SAMPLER_0096 *args,
                     D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   struct sgd12_descriptor *descriptor = sgd12_descriptor_from(dest.ptr);
   struct pipe_sampler_state state;

   sgd12_sampler_state(args->pSamplerDesc, (args->pSamplerDesc->Flags & D3D12DDI_SAMPLER_FLAG_UINT_BORDER_COLOR) != 0,
                       &state);
   memset(descriptor, 0, sizeof(*descriptor));
   descriptor->type = SGD12_DESC_SAMPLER;
   descriptor->sampler = sgd12_intern_sampler(device, &state);
}

void
sgd12_fill_resource_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs)
{
   funcs->pfnCalcPrivateHeapAndResourceSizes = sgd12_calc_heap_and_resource_sizes;
   funcs->pfnCreateHeapAndResource = sgd12_create_heap_and_resource;
   funcs->pfnDestroyHeapAndResource = sgd12_destroy_heap_and_resource;
   funcs->pfnCalcPrivateOpenedHeapAndResourceSizes = sgd12_calc_opened_sizes;
   funcs->pfnOpenHeapAndResource = sgd12_open_heap_and_resource;
   funcs->pfnMapHeap = sgd12_map_heap;
   funcs->pfnUnmapHeap = sgd12_unmap_heap;
   funcs->pfnCheckResourceVirtualAddress = sgd12_check_resource_va;
   funcs->pfnCheckResourceAllocationInfo = sgd12_check_resource_allocation_info;
   funcs->pfnCheckSubresourceInfo = sgd12_check_subresource_info;
   funcs->pfnCheckExistingResourceAllocationInfo = sgd12_check_existing_allocation_info;
   funcs->pfnCheckResourceAllocationHandle = sgd12_check_allocation_handle;
   funcs->pfnCalcPrivateDescriptorHeapSize = sgd12_calc_descriptor_heap_size;
   funcs->pfnCreateDescriptorHeap = sgd12_create_descriptor_heap;
   funcs->pfnDestroyDescriptorHeap = sgd12_destroy_descriptor_heap;
   funcs->pfnGetDescriptorSizeInBytes = sgd12_get_descriptor_size;
   funcs->pfnGetCPUDescriptorHandleForHeapStart = sgd12_get_cpu_heap_start;
   funcs->pfnGetGPUDescriptorHandleForHeapStart = sgd12_get_gpu_heap_start;
   funcs->pfnCreateShaderResourceView = sgd12_create_srv;
   funcs->pfnCreateConstantBufferView = sgd12_create_cbv;
   funcs->pfnCreateSampler = sgd12_create_sampler;
   funcs->pfnCreateUnorderedAccessView = sgd12_create_uav;
   funcs->pfnCreateRenderTargetView = sgd12_create_rtv;
   funcs->pfnCreateDepthStencilView = sgd12_create_dsv;
   funcs->pfnCopyDescriptors = sgd12_copy_descriptors;
   funcs->pfnCopyDescriptorsSimple = sgd12_copy_descriptors_simple;
}
