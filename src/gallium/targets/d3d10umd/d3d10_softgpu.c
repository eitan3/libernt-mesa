/*
 * PROJECT:     LiberNT Direct3D software user-mode driver
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Gallium software D3D10/11 target backed by D3DKMT allocations
 * COPYRIGHT:   Copyright 2026 LiberNT Team
 */

#include <assert.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <windows.h>
#include "winddk_compat.h"
#include <d3dkmthk.h>

#include "util/format/u_format.h"
#include "util/u_debug.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_thread.h"
#include "frontend/sw_winsys.h"
#include "frontend/winsys_handle.h"
#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "target-helpers/inline_debug_helper.h"
#ifndef GALLIUM_LLVMPIPE
#error "softgpud3d requires GALLIUM_LLVMPIPE"
#endif
#include "llvmpipe/lp_public.h"
#include "llvmpipe/lp_texture.h"

#include "Resource.h"
#include <drivers/directx/softgpu_2d_shared.h>

struct softgpu_d3d_winsys;

struct softgpu_sw_displaytarget
{
   enum pipe_format format;
   unsigned width;
   unsigned height;
   unsigned stride;
   size_t size;
   void *data;
   bool heap_backed;
   bool mapped;
   D3DKMT_HANDLE allocation;
   HANDLE runtime_resource;
   BITMAPV5HEADER bmi;
   struct softgpu_sw_displaytarget *next;
};

struct softgpu_user_resource
{
   struct pipe_resource *resource;
   D3DKMT_HANDLE allocation;
   HANDLE runtime_resource;
   bool owner;
   struct softgpu_user_resource *next;
};

struct softgpu_d3d_pending
{
   bool active;
   const D3D10GalliumResourceDesc *desc;
   HANDLE runtime_resource;
   D3DKMT_HANDLE allocation;
};

struct softgpu_d3d_winsys
{
   struct sw_winsys base;
   struct pipe_screen *outer_screen;
   struct pipe_screen *inner_screen;
   void (*inner_destroy)(struct pipe_screen *screen);
   bool has_kmt;
   bool is_llvmpipe;
   bool present_flushed;
   HANDLE runtime_device;
   D3DDDI_DEVICECALLBACKS callbacks;
   HANDLE kmt_context;
   mtx_t lock;
   struct softgpu_d3d_pending pending;
   struct softgpu_sw_displaytarget *dt_list;
   struct softgpu_user_resource *user_list;
   struct softgpu_d3d_winsys *next;
};

static once_flag g_registry_once = ONCE_FLAG_INIT;
static mtx_t g_registry_lock;
static struct softgpu_d3d_winsys *g_registry_head;

static void
softgpu_registry_init(void)
{
   (void)mtx_init(&g_registry_lock, mtx_plain);
}

static struct softgpu_d3d_winsys *
softgpu_winsys_from_screen(struct pipe_screen *screen)
{
   struct softgpu_d3d_winsys *entry;

   if (!screen)
      return NULL;
   call_once(&g_registry_once, softgpu_registry_init);
   mtx_lock(&g_registry_lock);
   for (entry = g_registry_head; entry != NULL; entry = entry->next) {
      if (entry->outer_screen == screen)
         break;
   }
   mtx_unlock(&g_registry_lock);
   return entry;
}

static inline struct softgpu_sw_displaytarget *
softgpu_sw_dt(struct sw_displaytarget *dt)
{
   return (struct softgpu_sw_displaytarget *)dt;
}

static inline struct softgpu_d3d_winsys *
softgpu_sw_ws(struct sw_winsys *ws)
{
   return (struct softgpu_d3d_winsys *)ws;
}

static bool
softgpu_sw_is_displaytarget_format_supported(struct sw_winsys *ws,
                                             unsigned tex_usage,
                                             enum pipe_format format)
{
   (void)ws;
   (void)tex_usage;
   return util_format_get_blockwidth(format) == 1 &&
          util_format_get_blockheight(format) == 1 &&
          util_format_get_blocksize(format) > 0;
}

static void *
softgpu_sw_displaytarget_map(struct sw_winsys *ws,
                             struct sw_displaytarget *dt,
                             unsigned flags)
{
   (void)ws;
   (void)flags;
   return softgpu_sw_dt(dt)->data;
}

static void
softgpu_sw_displaytarget_unmap(struct sw_winsys *ws,
                               struct sw_displaytarget *dt)
{
   (void)ws;
   (void)dt;
}

static void
softgpu_sw_fill_bmi(struct softgpu_sw_displaytarget *gdt)
{
   unsigned cpp = util_format_get_blocksize(gdt->format);
   unsigned bpp = util_format_get_blocksizebits(gdt->format);

   memset(&gdt->bmi, 0, sizeof(gdt->bmi));
   gdt->bmi.bV5Size = sizeof(BITMAPV5HEADER);
   gdt->bmi.bV5Width = cpp ? (LONG)(gdt->stride / cpp) : (LONG)gdt->width;
   gdt->bmi.bV5Height = -(LONG)gdt->height;
   gdt->bmi.bV5Planes = 1;
   gdt->bmi.bV5BitCount = (WORD)bpp;
   gdt->bmi.bV5Compression = BI_RGB;
   if (gdt->format == PIPE_FORMAT_R8G8B8X8_UNORM ||
       gdt->format == PIPE_FORMAT_R8G8B8A8_UNORM) {
      gdt->bmi.bV5Compression = BI_BITFIELDS;
      gdt->bmi.bV5RedMask = 0x000000ffu;
      gdt->bmi.bV5GreenMask = 0x0000ff00u;
      gdt->bmi.bV5BlueMask = 0x00ff0000u;
   } else if (gdt->format == PIPE_FORMAT_R10G10B10A2_UNORM) {
      gdt->bmi.bV5Compression = BI_BITFIELDS;
      gdt->bmi.bV5RedMask = 0x000003ffu;
      gdt->bmi.bV5GreenMask = 0x000ffc00u;
      gdt->bmi.bV5BlueMask = 0x3ff00000u;
   } else if (gdt->format == PIPE_FORMAT_B5G6R5_UNORM) {
      gdt->bmi.bV5Compression = BI_BITFIELDS;
      gdt->bmi.bV5RedMask = 0xf800u;
      gdt->bmi.bV5GreenMask = 0x07e0u;
      gdt->bmi.bV5BlueMask = 0x001fu;
   }
}

static void
softgpu_sw_unlink_dt_locked(struct softgpu_d3d_winsys *ws,
                            struct softgpu_sw_displaytarget *target)
{
   struct softgpu_sw_displaytarget **link;

   for (link = &ws->dt_list; *link != NULL; link = &(*link)->next) {
      if (*link == target) {
         *link = target->next;
         target->next = NULL;
         return;
      }
   }
}

static void
softgpu_sw_displaytarget_destroy(struct sw_winsys *_ws,
                                 struct sw_displaytarget *dt)
{
   struct softgpu_d3d_winsys *ws = softgpu_sw_ws(_ws);
   struct softgpu_sw_displaytarget *gdt = softgpu_sw_dt(dt);

   if (!gdt)
      return;

   mtx_lock(&ws->lock);
   softgpu_sw_unlink_dt_locked(ws, gdt);
   mtx_unlock(&ws->lock);

   if (gdt->heap_backed) {
      align_free(gdt->data);
   } else if (ws->has_kmt) {
      if (gdt->mapped && gdt->allocation && ws->callbacks.pfnUnlockCb) {
         D3DDDICB_UNLOCK unlock_args;
         memset(&unlock_args, 0, sizeof(unlock_args));
         unlock_args.NumAllocations = 1;
         unlock_args.phAllocations = &gdt->allocation;
         (void)ws->callbacks.pfnUnlockCb(ws->runtime_device, &unlock_args);
      }
      if (gdt->allocation && gdt->runtime_resource && ws->callbacks.pfnDeallocateCb) {
         D3DDDICB_DEALLOCATE dealloc_args;
         memset(&dealloc_args, 0, sizeof(dealloc_args));
         dealloc_args.hResource = gdt->runtime_resource;
         (void)ws->callbacks.pfnDeallocateCb(ws->runtime_device, &dealloc_args);
      }
   }

   FREE(gdt);
}

static struct sw_displaytarget *
softgpu_sw_displaytarget_create(struct sw_winsys *_ws,
                                unsigned tex_usage,
                                enum pipe_format format,
                                unsigned width,
                                unsigned height,
                                unsigned alignment,
                                const void *front_private,
                                unsigned *stride)
{
   struct softgpu_d3d_winsys *ws = softgpu_sw_ws(_ws);
   struct softgpu_sw_displaytarget *gdt;
   unsigned cpp = util_format_get_blocksize(format);
   unsigned bpp = util_format_get_blocksizebits(format);

   (void)tex_usage;
   (void)front_private;

   if (!cpp || !width || !height)
      return NULL;

   gdt = CALLOC_STRUCT(softgpu_sw_displaytarget);
   if (!gdt)
      return NULL;

   gdt->format = format;
   gdt->width = width;
   gdt->height = height;

   if (ws->has_kmt && ws->pending.active && ws->pending.desc && ws->pending.runtime_resource) {
      const D3D10GalliumResourceDesc *desc = ws->pending.desc;
      D3DDDI_ALLOCATIONINFO alloc_info;
      D3DDDICB_ALLOCATE allocate;
      D3DDDICB_LOCK lock_args;
      SOFTGPU_ALLOCATION_PRIVATE_DATA primary_priv;
      SOFTGPU_SWD3D_ALLOCATION_DATA sw_priv;
      HRESULT hr;

      memset(&alloc_info, 0, sizeof(alloc_info));
      memset(&allocate, 0, sizeof(allocate));
      memset(&lock_args, 0, sizeof(lock_args));

      if (desc->Primary) {
         if (desc->Width == 0 || desc->Height == 0 || cpp != 4) {
            FREE(gdt);
            return NULL;
         }
         gdt->width = desc->Width;
         gdt->height = desc->Height;
         gdt->stride = desc->Width * 4u;
         gdt->size = (size_t)gdt->stride * gdt->height;

         memset(&primary_priv, 0, sizeof(primary_priv));
         primary_priv.Width = desc->Width;
         primary_priv.Height = desc->Height;
         primary_priv.BitsPerPixel = 32;
         primary_priv.Magic = SOFTGPU_ALLOCATION_PRIVATE_MAGIC;
         primary_priv.Version = SOFTGPU_ALLOCATION_PRIVATE_VERSION;
         primary_priv.Pitch = gdt->stride;
         primary_priv.Format = D3DDDIFMT_A8R8G8B8;
         primary_priv.StorageHeight = desc->Height;
         primary_priv.PlaneCount = 1;
         primary_priv.PlaneOffsets[0] = 0;
         primary_priv.PlanePitches[0] = gdt->stride;

         alloc_info.pPrivateDriverData = &primary_priv;
         alloc_info.PrivateDriverDataSize = sizeof(primary_priv);
         alloc_info.VidPnSourceId = desc->PrimaryVidPnSourceId;
         alloc_info.Flags.Primary = 1;
      } else {
         uint64_t row_bytes = align64((uint64_t)width * cpp, MAX2(alignment, 64u));
         uint64_t total_bytes = row_bytes * (uint64_t)height;
         if (row_bytes == 0 || row_bytes > UINT32_MAX ||
             total_bytes == 0 || total_bytes > SOFTGPU_MAX_SWD3D_ALLOCATION_SIZE) {
            FREE(gdt);
            return NULL;
         }
         gdt->stride = (unsigned)row_bytes;
         gdt->size = (size_t)total_bytes;

         memset(&sw_priv, 0, sizeof(sw_priv));
         sw_priv.Width = desc->Width;
         sw_priv.Height = desc->Height;
         sw_priv.BitsPerPixel = bpp;
         sw_priv.Magic = SOFTGPU_SWD3D_ALLOCATION_MAGIC;
         sw_priv.Version = SOFTGPU_SWD3D_ALLOCATION_VERSION;
         sw_priv.ByteSize = (ULONG)total_bytes;
         sw_priv.Stride = gdt->stride;
         sw_priv.ResourceDimension = (ULONG)desc->ResourceDimension;
         sw_priv.Usage = desc->Usage;
         sw_priv.BindFlags = desc->BindFlags;
         sw_priv.MapFlags = desc->MapFlags;
         sw_priv.MiscFlags = desc->MiscFlags;
         sw_priv.Format = (ULONG)desc->Format;
         sw_priv.SampleCount = desc->SampleDesc.Count;
         sw_priv.SampleQuality = desc->SampleDesc.Quality;
         sw_priv.MipLevels = desc->MipLevels;
         sw_priv.ArraySize = desc->ArraySize;
         sw_priv.Depth = desc->Depth;

         alloc_info.pPrivateDriverData = &sw_priv;
         alloc_info.PrivateDriverDataSize = sizeof(sw_priv);
         alloc_info.VidPnSourceId = D3DDDI_ID_UNINITIALIZED;
      }

      allocate.hResource = ws->pending.runtime_resource;
      allocate.NumAllocations = 1;
      allocate.pAllocationInfo = &alloc_info;
      hr = ws->callbacks.pfnAllocateCb(ws->runtime_device, &allocate);
      if (FAILED(hr) || !alloc_info.hAllocation) {
         FREE(gdt);
         return NULL;
      }

      lock_args.hAllocation = alloc_info.hAllocation;
      lock_args.Flags.IgnoreSync = 1;
      hr = ws->callbacks.pfnLockCb(ws->runtime_device, &lock_args);
      if (FAILED(hr) || !lock_args.pData) {
         if (ws->callbacks.pfnDeallocateCb) {
            D3DDDICB_DEALLOCATE dealloc_args;
            memset(&dealloc_args, 0, sizeof(dealloc_args));
            dealloc_args.hResource = ws->pending.runtime_resource;
            (void)ws->callbacks.pfnDeallocateCb(ws->runtime_device, &dealloc_args);
         }
         FREE(gdt);
         return NULL;
      }

      gdt->allocation = alloc_info.hAllocation;
      gdt->runtime_resource = ws->pending.runtime_resource;
      gdt->data = lock_args.pData;
      gdt->mapped = true;
      gdt->heap_backed = false;
      ws->pending.allocation = alloc_info.hAllocation;
   } else {
      gdt->stride = align(width * cpp, MAX2(alignment, 64u));
      gdt->size = (size_t)gdt->stride * height;
      gdt->data = align_malloc(gdt->size, MAX2(alignment, 64u));
      if (!gdt->data) {
         FREE(gdt);
         return NULL;
      }
      memset(gdt->data, 0, gdt->size);
      gdt->heap_backed = true;
   }

   softgpu_sw_fill_bmi(gdt);
   *stride = gdt->stride;

   mtx_lock(&ws->lock);
   gdt->next = ws->dt_list;
   ws->dt_list = gdt;
   mtx_unlock(&ws->lock);

   return (struct sw_displaytarget *)gdt;
}

static struct sw_displaytarget *
softgpu_sw_displaytarget_from_handle(struct sw_winsys *_ws,
                                     const struct pipe_resource *templat,
                                     struct winsys_handle *whandle,
                                     unsigned *stride)
{
   struct softgpu_d3d_winsys *ws = softgpu_sw_ws(_ws);
   struct softgpu_sw_displaytarget *gdt;
   D3DDDICB_LOCK lock_args;
   D3DKMT_HANDLE allocation;
   HRESULT hr;

   if (!ws->has_kmt || !templat || !whandle || !whandle->handle || !whandle->stride)
      return NULL;

   allocation = (D3DKMT_HANDLE)(uintptr_t)whandle->handle;
   memset(&lock_args, 0, sizeof(lock_args));
   lock_args.hAllocation = allocation;
   lock_args.Flags.IgnoreSync = 1;
   hr = ws->callbacks.pfnLockCb(ws->runtime_device, &lock_args);
   if (FAILED(hr) || !lock_args.pData)
      return NULL;

   gdt = CALLOC_STRUCT(softgpu_sw_displaytarget);
   if (!gdt) {
      if (ws->callbacks.pfnUnlockCb) {
         D3DDDICB_UNLOCK unlock_args;
         memset(&unlock_args, 0, sizeof(unlock_args));
         unlock_args.NumAllocations = 1;
         unlock_args.phAllocations = &allocation;
         (void)ws->callbacks.pfnUnlockCb(ws->runtime_device, &unlock_args);
      }
      return NULL;
   }

   gdt->format = templat->format;
   gdt->width = templat->width0;
   gdt->height = templat->height0;
   gdt->stride = whandle->stride;
   gdt->size = whandle->size ? (size_t)whandle->size : (size_t)whandle->stride * templat->height0;
   gdt->data = lock_args.pData;
   gdt->allocation = allocation;
   gdt->runtime_resource = ws->pending.active ? ws->pending.runtime_resource : NULL;
   gdt->mapped = true;
   gdt->heap_backed = false;
   softgpu_sw_fill_bmi(gdt);

   *stride = gdt->stride;

   mtx_lock(&ws->lock);
   gdt->next = ws->dt_list;
   ws->dt_list = gdt;
   mtx_unlock(&ws->lock);

   return (struct sw_displaytarget *)gdt;
}

static bool
softgpu_sw_displaytarget_get_handle(struct sw_winsys *ws,
                                    struct sw_displaytarget *dt,
                                    struct winsys_handle *whandle)
{
   struct softgpu_sw_displaytarget *gdt = softgpu_sw_dt(dt);

   (void)ws;
   if (!gdt || !whandle || !gdt->allocation)
      return false;
   whandle->handle = (HANDLE)(uintptr_t)gdt->allocation;
   whandle->stride = gdt->stride;
   whandle->offset = 0;
   return true;
}

static void
softgpu_sw_displaytarget_display(struct sw_winsys *_ws,
                                 struct sw_displaytarget *dt,
                                 void *context_private,
                                 unsigned nboxes,
                                 struct pipe_box *box)
{
   struct softgpu_sw_displaytarget *gdt = softgpu_sw_dt(dt);
   D3DKMT_PRESENT *present_info = (D3DKMT_PRESENT *)context_private;

   (void)_ws;
   (void)nboxes;
   (void)box;
   if (!gdt || !present_info || !present_info->hWindow)
      return;

   HDC hdc = GetDC(present_info->hWindow);
   if (hdc) {
      StretchDIBits(hdc,
                    0, 0, (int)gdt->width, (int)gdt->height,
                    0, 0, (int)gdt->width, (int)gdt->height,
                    gdt->data, (const BITMAPINFO *)&gdt->bmi,
                    DIB_RGB_COLORS, SRCCOPY);
      ReleaseDC(present_info->hWindow, hdc);
   }
}

static void
softgpu_sw_destroy(struct sw_winsys *_ws)
{
   struct softgpu_d3d_winsys *ws = softgpu_sw_ws(_ws);
   struct softgpu_d3d_winsys **link;

   if (!ws)
      return;

   call_once(&g_registry_once, softgpu_registry_init);
   mtx_lock(&g_registry_lock);
   for (link = &g_registry_head; *link != NULL; link = &(*link)->next) {
      if (*link == ws) {
         *link = ws->next;
         ws->next = NULL;
         break;
      }
   }
   mtx_unlock(&g_registry_lock);

   if (ws->has_kmt && ws->kmt_context && ws->callbacks.pfnDestroyContextCb) {
      D3DDDICB_DESTROYCONTEXT destroy_ctx;
      memset(&destroy_ctx, 0, sizeof(destroy_ctx));
      destroy_ctx.hContext = ws->kmt_context;
      (void)ws->callbacks.pfnDestroyContextCb(ws->runtime_device, &destroy_ctx);
      ws->kmt_context = NULL;
   }

   mtx_destroy(&ws->lock);
   FREE(ws);
}

struct pipe_screen *
d3d10_create_screen(void *adapter, void *device, const void *callbacks);

UINT
d3d10_get_pipeline_support_caps(void);

struct pipe_resource *
d3d10_create_resource(struct pipe_screen *screen,
                      const struct pipe_resource *templ,
                      const D3D10GalliumResourceDesc *desc,
                      void *runtime_resource,
                      D3DKMT_HANDLE *allocation);

bool
d3d10_get_open_resource_desc(const D3D10DDIARG_OPENRESOURCE *open_resource,
                             D3D10GalliumResourceDesc *desc);

struct pipe_resource *
d3d10_open_resource(struct pipe_screen *screen,
                    const struct pipe_resource *templ,
                    const D3D10DDIARG_OPENRESOURCE *open_resource,
                    void *runtime_resource,
                    D3DKMT_HANDLE *allocation);

void *
d3d10_get_present_context(struct pipe_screen *screen);

void
d3d10_finish_present(struct pipe_context *pipe);

bool
d3d10_rotate_resource_identities(struct pipe_context *pipe,
                                 struct pipe_resource *const *resources,
                                 void *const *runtime_resources,
                                 unsigned count);

static void
softgpu_screen_destroy(struct pipe_screen *screen)
{
   struct softgpu_d3d_winsys *ws;

   mtx_lock(&g_registry_lock);
   for (ws = g_registry_head; ws != NULL; ws = ws->next) {
      if (ws->inner_screen == screen)
         break;
   }
   mtx_unlock(&g_registry_lock);
   assert(ws != NULL);

   ws->inner_destroy(screen);
   softgpu_sw_destroy(&ws->base);
}

struct pipe_screen *
d3d10_create_screen(void *adapter, void *device, const void *callbacks)
{
   struct softgpu_d3d_winsys *ws;
   struct pipe_screen *screen = NULL;
   struct pipe_screen *wrapped;
   const D3DDDI_DEVICECALLBACKS *cb = (const D3DDDI_DEVICECALLBACKS *)callbacks;
   const char *default_driver;
   const char *driver;

   (void)adapter;

   ws = CALLOC_STRUCT(softgpu_d3d_winsys);
   if (!ws)
      return NULL;
   if (mtx_init(&ws->lock, mtx_plain) != thrd_success) {
      FREE(ws);
      return NULL;
   }

   ws->base.destroy = softgpu_sw_destroy;
   ws->base.is_displaytarget_format_supported = softgpu_sw_is_displaytarget_format_supported;
   ws->base.displaytarget_create = softgpu_sw_displaytarget_create;
   ws->base.displaytarget_from_handle = softgpu_sw_displaytarget_from_handle;
   ws->base.displaytarget_get_handle = softgpu_sw_displaytarget_get_handle;
   ws->base.displaytarget_map = softgpu_sw_displaytarget_map;
   ws->base.displaytarget_unmap = softgpu_sw_displaytarget_unmap;
   ws->base.displaytarget_display = softgpu_sw_displaytarget_display;
   ws->base.displaytarget_destroy = softgpu_sw_displaytarget_destroy;

   if (device && cb && cb->pfnAllocateCb && cb->pfnDeallocateCb &&
       cb->pfnLockCb && cb->pfnUnlockCb && cb->pfnCreateContextCb &&
       cb->pfnDestroyContextCb) {
      D3DDDICB_CREATECONTEXT create_ctx;
      memset(&create_ctx, 0, sizeof(create_ctx));
      if (SUCCEEDED(cb->pfnCreateContextCb((HANDLE)device, &create_ctx)) &&
          create_ctx.hContext != NULL) {
         ws->has_kmt = true;
         ws->runtime_device = (HANDLE)device;
         ws->callbacks = *cb;
         ws->kmt_context = create_ctx.hContext;
      }
   }

   default_driver = "llvmpipe";
   driver = debug_get_option("GALLIUM_DRIVER", default_driver);

   if (!driver[0] || strcmp(driver, "llvmpipe") == 0) {
      screen = llvmpipe_create_screen(&ws->base);
      if (screen != NULL)
         ws->is_llvmpipe = true;
   }

   if (screen == NULL) {
      softgpu_sw_destroy(&ws->base);
      return NULL;
   }

   ws->inner_screen = screen;
   ws->inner_destroy = screen->destroy;
   screen->destroy = softgpu_screen_destroy;

   wrapped = debug_screen_wrap(screen);
   ws->outer_screen = wrapped;

   call_once(&g_registry_once, softgpu_registry_init);
   mtx_lock(&g_registry_lock);
   ws->next = g_registry_head;
   g_registry_head = ws;
   mtx_unlock(&g_registry_lock);

   return wrapped;
}

UINT
d3d10_get_pipeline_support_caps(void)
{
   return D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) |
          D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1) |
          D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0);
}

void *
d3d10_get_present_context(struct pipe_screen *screen)
{
   struct softgpu_d3d_winsys *ws = softgpu_winsys_from_screen(screen);
   return ws ? ws->kmt_context : NULL;
}

void
d3d10_finish_present(struct pipe_context *pipe)
{
   struct pipe_fence_handle *fence = NULL;
   struct softgpu_d3d_winsys *ws;

   if (!pipe || !pipe->screen)
      return;
   pipe->flush(pipe, &fence, PIPE_FLUSH_END_OF_FRAME);
   if (fence) {
      if (pipe->screen->fence_finish)
         (void)pipe->screen->fence_finish(pipe->screen, NULL, fence, OS_TIMEOUT_INFINITE);
      if (pipe->screen->fence_reference)
         pipe->screen->fence_reference(pipe->screen, &fence, NULL);
   }
   ws = softgpu_winsys_from_screen(pipe->screen);
   if (ws)
      ws->present_flushed = true;
}

static bool
softgpu_needs_user_memory(const struct pipe_resource *templ)
{
   return templ->target != PIPE_TEXTURE_2D || templ->last_level != 0 ||
          templ->array_size != 1 || templ->depth0 != 1 || templ->nr_samples > 1;
}

static void
softgpu_release_user_allocation(struct softgpu_d3d_winsys *ws,
                                D3DKMT_HANDLE allocation,
                                HANDLE runtime_resource,
                                bool owner)
{
   if (allocation && ws->callbacks.pfnUnlockCb) {
      D3DDDICB_UNLOCK unlock_args;
      memset(&unlock_args, 0, sizeof(unlock_args));
      unlock_args.NumAllocations = 1;
      unlock_args.phAllocations = &allocation;
      (void)ws->callbacks.pfnUnlockCb(ws->runtime_device, &unlock_args);
   }
   if (owner && runtime_resource && ws->callbacks.pfnDeallocateCb) {
      D3DDDICB_DEALLOCATE dealloc_args;
      memset(&dealloc_args, 0, sizeof(dealloc_args));
      dealloc_args.hResource = runtime_resource;
      (void)ws->callbacks.pfnDeallocateCb(ws->runtime_device, &dealloc_args);
   }
}

static struct pipe_resource *
softgpu_wrap_user_allocation(struct softgpu_d3d_winsys *ws,
                             struct pipe_screen *screen,
                             const struct pipe_resource *templ,
                             D3DKMT_HANDLE allocation,
                             HANDLE runtime_resource,
                             uint64_t byte_size,
                             bool owner)
{
   struct softgpu_user_resource *entry;
   struct pipe_resource *resource;
   D3DDDICB_LOCK lock_args;
   HRESULT hr;

   entry = CALLOC_STRUCT(softgpu_user_resource);
   if (!entry)
      return NULL;

   memset(&lock_args, 0, sizeof(lock_args));
   lock_args.hAllocation = allocation;
   lock_args.Flags.IgnoreSync = 1;
   hr = ws->callbacks.pfnLockCb(ws->runtime_device, &lock_args);
   if (FAILED(hr) || !lock_args.pData) {
      FREE(entry);
      return NULL;
   }

   resource = screen->resource_from_user_memory(screen, templ, lock_args.pData);
   if (!resource) {
      softgpu_release_user_allocation(ws, allocation, NULL, false);
      FREE(entry);
      return NULL;
   }
   if (owner)
      memset(lock_args.pData, 0, (size_t)byte_size);

   entry->resource = resource;
   entry->allocation = allocation;
   entry->runtime_resource = runtime_resource;
   entry->owner = owner;
   mtx_lock(&ws->lock);
   entry->next = ws->user_list;
   ws->user_list = entry;
   mtx_unlock(&ws->lock);
   return resource;
}

static bool
softgpu_user_layout_size(struct pipe_screen *screen,
                         const struct pipe_resource *templ,
                         uint64_t *size_out)
{
   struct pipe_resource *probe;
   uint64_t size = 0;

   *size_out = 0;
   if (!screen->resource_create_unbacked || !screen->resource_from_user_memory)
      return false;
   probe = screen->resource_create_unbacked(screen, templ, &size);
   if (!probe)
      return false;
   pipe_resource_reference(&probe, NULL);
   if (!size || size > SOFTGPU_MAX_SWD3D_ALLOCATION_SIZE)
      return false;
   *size_out = size;
   return true;
}

static struct pipe_resource *
softgpu_create_user_resource(struct softgpu_d3d_winsys *ws,
                             struct pipe_screen *screen,
                             const struct pipe_resource *templ,
                             const D3D10GalliumResourceDesc *desc,
                             HANDLE runtime_resource,
                             D3DKMT_HANDLE *allocation_out)
{
   struct pipe_resource layout = *templ;
   SOFTGPU_SWD3D_ALLOCATION_DATA sw_priv;
   D3DDDI_ALLOCATIONINFO alloc_info;
   D3DDDICB_ALLOCATE allocate;
   struct pipe_resource *resource;
   uint64_t size;
   HRESULT hr;

   if (!ws->has_kmt || !runtime_resource)
      return NULL;
   layout.bind &= ~PIPE_BIND_SHARED;
   if (!softgpu_user_layout_size(screen, &layout, &size))
      return NULL;

   memset(&sw_priv, 0, sizeof(sw_priv));
   sw_priv.Width = desc->Width;
   sw_priv.Height = desc->Height ? desc->Height : 1;
   sw_priv.BitsPerPixel = util_format_get_blocksizebits(templ->format);
   sw_priv.Magic = SOFTGPU_SWD3D_ALLOCATION_MAGIC;
   sw_priv.Version = SOFTGPU_SWD3D_ALLOCATION_VERSION;
   sw_priv.ByteSize = (ULONG)size;
   sw_priv.Stride = templ->target == PIPE_BUFFER ? (ULONG)size :
                    util_format_get_stride(templ->format, templ->width0);
   sw_priv.ResourceDimension = (ULONG)desc->ResourceDimension;
   sw_priv.Usage = desc->Usage;
   sw_priv.BindFlags = desc->BindFlags;
   sw_priv.MapFlags = desc->MapFlags;
   sw_priv.MiscFlags = desc->MiscFlags;
   sw_priv.Format = (ULONG)desc->Format;
   sw_priv.SampleCount = desc->SampleDesc.Count ? desc->SampleDesc.Count : 1;
   sw_priv.SampleQuality = desc->SampleDesc.Quality;
   sw_priv.MipLevels = desc->MipLevels ? desc->MipLevels : 1;
   sw_priv.ArraySize = desc->ArraySize ? desc->ArraySize : 1;
   sw_priv.Depth = desc->Depth ? desc->Depth : 1;
   if (!sw_priv.Width || !sw_priv.Stride)
      return NULL;

   memset(&alloc_info, 0, sizeof(alloc_info));
   memset(&allocate, 0, sizeof(allocate));
   alloc_info.pPrivateDriverData = &sw_priv;
   alloc_info.PrivateDriverDataSize = sizeof(sw_priv);
   alloc_info.VidPnSourceId = D3DDDI_ID_UNINITIALIZED;
   allocate.hResource = runtime_resource;
   allocate.NumAllocations = 1;
   allocate.pAllocationInfo = &alloc_info;
   hr = ws->callbacks.pfnAllocateCb(ws->runtime_device, &allocate);
   if (FAILED(hr) || !alloc_info.hAllocation)
      return NULL;

   resource = softgpu_wrap_user_allocation(ws, screen, &layout, alloc_info.hAllocation,
                                           runtime_resource, size, true);
   if (!resource) {
      softgpu_release_user_allocation(ws, 0, runtime_resource, true);
      return NULL;
   }
   *allocation_out = alloc_info.hAllocation;
   return resource;
}

static bool
softgpu_resource_too_large(const struct pipe_resource *templ)
{
   const uint64_t mb = 1024ull * 1024ull;
   MEMORYSTATUSEX status;
   uint64_t bytes, limit;

   bytes = (uint64_t)util_format_get_nblocksx(templ->format, templ->width0) *
           util_format_get_nblocksy(templ->format, templ->height0) *
           templ->depth0 * MAX2(templ->array_size, 1) *
           MAX2(templ->nr_samples, 1) * util_format_get_blocksize(templ->format);
   if (templ->last_level)
      bytes += bytes / 3;
   if (bytes <= D3D11_REQ_RESOURCE_SIZE_IN_MEGABYTES_EXPRESSION_A_TERM * mb)
      return false;

   /* The software adapter's video memory is system memory: resources above
    * max(128 MB, 1/4 of it), clamped to 2048 MB, may fail with E_OUTOFMEMORY. */
   memset(&status, 0, sizeof(status));
   status.dwLength = sizeof(status);
   if (!GlobalMemoryStatusEx(&status))
      return false;
   limit = (uint64_t)(status.ullTotalPhys * D3D11_REQ_RESOURCE_SIZE_IN_MEGABYTES_EXPRESSION_B_TERM);
   limit = MAX2(limit, D3D11_REQ_RESOURCE_SIZE_IN_MEGABYTES_EXPRESSION_A_TERM * mb);
   limit = MIN2(limit, D3D11_REQ_RESOURCE_SIZE_IN_MEGABYTES_EXPRESSION_C_TERM * mb);
   return bytes > limit;
}

struct pipe_resource *
d3d10_create_resource(struct pipe_screen *screen,
                      const struct pipe_resource *templ,
                      const D3D10GalliumResourceDesc *desc,
                      void *runtime_resource,
                      D3DKMT_HANDLE *allocation)
{
   struct softgpu_d3d_winsys *ws;
   struct pipe_resource *resource;
   bool needs_kmt;

   if (allocation)
      *allocation = 0;
   if (!screen || !templ || !desc)
      return NULL;
   if (softgpu_resource_too_large(templ))
      return NULL;

   needs_kmt = desc->Primary ||
               (templ->bind & (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED)) != 0;
   if (!needs_kmt)
      return screen->resource_create(screen, templ);

   ws = softgpu_winsys_from_screen(screen);
   if (!ws)
      return NULL;
   if (!desc->Primary &&
       (templ->bind & (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT)) == 0 &&
       softgpu_needs_user_memory(templ)) {
      D3DKMT_HANDLE user_allocation = 0;
      resource = softgpu_create_user_resource(ws, screen, templ, desc,
                                              (HANDLE)runtime_resource,
                                              &user_allocation);
      if (resource && allocation)
         *allocation = user_allocation;
      return resource;
   }

   if (templ->target != PIPE_TEXTURE_2D || templ->last_level != 0 ||
       templ->array_size != 1 || templ->depth0 != 1 || templ->nr_samples > 1)
      return NULL;

   mtx_lock(&ws->lock);
   ws->pending.active = true;
   ws->pending.desc = desc;
   ws->pending.runtime_resource = (HANDLE)runtime_resource;
   ws->pending.allocation = 0;
   mtx_unlock(&ws->lock);

   resource = screen->resource_create(screen, templ);

   mtx_lock(&ws->lock);
   if (resource && allocation)
      *allocation = ws->pending.allocation;
   memset(&ws->pending, 0, sizeof(ws->pending));
   mtx_unlock(&ws->lock);

   return resource;
}

static bool
softgpu_parse_open_data(const D3D10DDIARG_OPENRESOURCE *open_resource,
                        D3D10GalliumResourceDesc *desc,
                        uint32_t *stride_out,
                        uint32_t *size_out)
{
   const D3DDDI_OPENALLOCATIONINFO *alloc;

   if (!open_resource || !desc || open_resource->NumAllocations != 1 ||
       !open_resource->pOpenAllocationInfo ||
       !open_resource->pOpenAllocationInfo[0].hAllocation ||
       !open_resource->pOpenAllocationInfo[0].pPrivateDriverData)
      return false;

   alloc = &open_resource->pOpenAllocationInfo[0];
   if (alloc->PrivateDriverDataSize == sizeof(SOFTGPU_SWD3D_ALLOCATION_DATA)) {
      const SOFTGPU_SWD3D_ALLOCATION_DATA *sw =
         (const SOFTGPU_SWD3D_ALLOCATION_DATA *)alloc->pPrivateDriverData;
      if (sw->Magic != SOFTGPU_SWD3D_ALLOCATION_MAGIC ||
          sw->Version != SOFTGPU_SWD3D_ALLOCATION_VERSION ||
          !sw->ByteSize || sw->ByteSize > SOFTGPU_MAX_SWD3D_ALLOCATION_SIZE ||
          !sw->Stride || !sw->Width || !sw->Height || !sw->Depth ||
          !sw->ArraySize || !sw->MipLevels || !sw->SampleCount)
         return false;

      memset(desc, 0, sizeof(*desc));
      desc->ResourceDimension = (D3D10DDIRESOURCE_TYPE)sw->ResourceDimension;
      desc->Usage = sw->Usage;
      desc->BindFlags = sw->BindFlags;
      desc->MapFlags = sw->MapFlags;
      desc->MiscFlags = sw->MiscFlags;
      desc->Format = (DXGI_FORMAT)sw->Format;
      desc->SampleDesc.Count = sw->SampleCount;
      desc->SampleDesc.Quality = sw->SampleQuality;
      desc->MipLevels = sw->MipLevels;
      desc->ArraySize = sw->ArraySize;
      desc->Width = sw->Width;
      desc->Height = sw->Height;
      desc->Depth = sw->Depth;
      desc->Primary = false;
      desc->PrimaryVidPnSourceId = D3DDDI_ID_UNINITIALIZED;
      if (stride_out)
         *stride_out = sw->Stride;
      if (size_out)
         *size_out = sw->ByteSize;
      return true;
   }

   if (alloc->PrivateDriverDataSize >= SOFTGPU_ALLOCATION_PRIVATE_VERSION_1_SIZE) {
      const SOFTGPU_ALLOCATION_PRIVATE_DATA *priv =
         (const SOFTGPU_ALLOCATION_PRIVATE_DATA *)alloc->pPrivateDriverData;
      DXGI_FORMAT dxgi_fmt;
      uint64_t total;

      if (priv->Magic != SOFTGPU_ALLOCATION_PRIVATE_MAGIC ||
          !priv->Width || !priv->Height || !priv->Pitch)
         return false;
      if (priv->Format == D3DDDIFMT_A8R8G8B8)
         dxgi_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
      else if (priv->Format == D3DDDIFMT_X8R8G8B8)
         dxgi_fmt = DXGI_FORMAT_B8G8R8X8_UNORM;
      else
         return false;

      total = (uint64_t)priv->Pitch * priv->Height;
      if (!total || total > SOFTGPU_MAX_SWD3D_ALLOCATION_SIZE)
         return false;

      memset(desc, 0, sizeof(*desc));
      desc->ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      desc->Usage = D3D10_DDI_USAGE_DEFAULT;
      desc->BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_RENDER_TARGET;
      desc->MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
      desc->Format = dxgi_fmt;
      desc->SampleDesc.Count = 1;
      desc->SampleDesc.Quality = 0;
      desc->MipLevels = 1;
      desc->ArraySize = 1;
      desc->Width = priv->Width;
      desc->Height = priv->Height;
      desc->Depth = 1;
      desc->Primary = false;
      desc->PrimaryVidPnSourceId = D3DDDI_ID_UNINITIALIZED;
      if (stride_out)
         *stride_out = priv->Pitch;
      if (size_out)
         *size_out = (uint32_t)total;
      return true;
   }

   return false;
}

bool
d3d10_get_open_resource_desc(const D3D10DDIARG_OPENRESOURCE *open_resource,
                             D3D10GalliumResourceDesc *desc)
{
   return softgpu_parse_open_data(open_resource, desc, NULL, NULL);
}

struct pipe_resource *
d3d10_open_resource(struct pipe_screen *screen,
                    const struct pipe_resource *templ,
                    const D3D10DDIARG_OPENRESOURCE *open_resource,
                    void *runtime_resource,
                    D3DKMT_HANDLE *allocation_out)
{
   struct softgpu_d3d_winsys *ws;
   D3D10GalliumResourceDesc parsed;
   struct winsys_handle whandle;
   struct pipe_resource *resource;
   uint32_t stride = 0;
   uint32_t byte_size = 0;
   D3DKMT_HANDLE allocation;

   if (allocation_out)
      *allocation_out = 0;
   if (!screen || !templ || !runtime_resource ||
       !softgpu_parse_open_data(open_resource, &parsed, &stride, &byte_size))
      return NULL;

   ws = softgpu_winsys_from_screen(screen);
   if (!ws || !ws->has_kmt)
      return NULL;

   allocation = open_resource->pOpenAllocationInfo[0].hAllocation;
   if (softgpu_needs_user_memory(templ)) {
      struct pipe_resource layout = *templ;
      uint64_t size;

      layout.bind &= ~PIPE_BIND_SHARED;
      if (!softgpu_user_layout_size(screen, &layout, &size) || size > byte_size)
         return NULL;
      resource = softgpu_wrap_user_allocation(ws, screen, &layout, allocation,
                                              NULL, size, false);
      if (resource && allocation_out)
         *allocation_out = allocation;
      return resource;
   }
   memset(&whandle, 0, sizeof(whandle));
   whandle.type = WINSYS_HANDLE_TYPE_KMS;
   whandle.handle = (HANDLE)(uintptr_t)allocation;
   whandle.stride = stride;
   whandle.size = byte_size;

   mtx_lock(&ws->lock);
   ws->pending.active = true;
   ws->pending.runtime_resource = (HANDLE)runtime_resource;
   mtx_unlock(&ws->lock);

   resource = screen->resource_from_handle(screen, templ, &whandle, 0);

   mtx_lock(&ws->lock);
   memset(&ws->pending, 0, sizeof(ws->pending));
   mtx_unlock(&ws->lock);

   if (resource && allocation_out)
      *allocation_out = allocation;
   return resource;
}

bool
d3d10_rotate_resource_identities(struct pipe_context *pipe,
                                 struct pipe_resource *const *resources,
                                 void *const *runtime_resources,
                                 unsigned count)
{
   struct softgpu_d3d_winsys *ws;
   struct softgpu_sw_displaytarget *targets[16];
   void *first_data;
   size_t first_size;
   D3DKMT_HANDLE first_alloc;
   bool first_mapped;
   bool first_heap;

   if (!pipe || !pipe->screen || !resources || !runtime_resources ||
       count < 2 || count > 16)
      return false;

   ws = softgpu_winsys_from_screen(pipe->screen);
   if (!ws)
      return false;

   if (!ws->present_flushed)
      d3d10_finish_present(pipe);
   ws->present_flushed = false;

   mtx_lock(&ws->lock);
   for (unsigned i = 0; i < count; ++i) {
      struct softgpu_sw_displaytarget *found = NULL;
      if (!resources[i] || !runtime_resources[i] ||
          resources[i]->screen != pipe->screen) {
         mtx_unlock(&ws->lock);
         return false;
      }
      for (struct softgpu_sw_displaytarget *it = ws->dt_list; it != NULL; it = it->next) {
         if (it->runtime_resource == (HANDLE)runtime_resources[i]) {
            found = it;
            break;
         }
      }
      if (!found) {
         mtx_unlock(&ws->lock);
         return false;
      }
      if (i > 0 && (found->width != targets[0]->width ||
                    found->height != targets[0]->height ||
                    found->stride != targets[0]->stride ||
                    found->format != targets[0]->format ||
                    found->heap_backed != targets[0]->heap_backed)) {
         mtx_unlock(&ws->lock);
         return false;
      }
      targets[i] = found;
   }

   first_data = targets[0]->data;
   first_size = targets[0]->size;
   first_alloc = targets[0]->allocation;
   first_mapped = targets[0]->mapped;
   first_heap = targets[0]->heap_backed;

   for (unsigned i = 0; i + 1 < count; ++i) {
      targets[i]->data = targets[i + 1]->data;
      targets[i]->size = targets[i + 1]->size;
      targets[i]->allocation = targets[i + 1]->allocation;
      targets[i]->mapped = targets[i + 1]->mapped;
      targets[i]->heap_backed = targets[i + 1]->heap_backed;
   }
   targets[count - 1]->data = first_data;
   targets[count - 1]->size = first_size;
   targets[count - 1]->allocation = first_alloc;
   targets[count - 1]->mapped = first_mapped;
   targets[count - 1]->heap_backed = first_heap;

#ifdef GALLIUM_LLVMPIPE
   if (ws->is_llvmpipe) {
      for (unsigned i = 0; i < count; ++i)
         llvmpipe_resource(resources[i])->tex_data = targets[i]->data;
   }
#endif

   mtx_unlock(&ws->lock);
   return true;
}

void
d3d10_destroy_resource(struct pipe_context *pipe,
                       struct pipe_resource *resource);

void
d3d10_destroy_resource(struct pipe_context *pipe,
                       struct pipe_resource *resource)
{
   struct softgpu_d3d_winsys *ws;
   struct softgpu_user_resource **link;
   struct softgpu_user_resource *entry = NULL;
   struct pipe_fence_handle *fence = NULL;

   if (!pipe || !pipe->screen || !resource)
      return;
   ws = softgpu_winsys_from_screen(pipe->screen);
   if (!ws)
      return;

   mtx_lock(&ws->lock);
   for (link = &ws->user_list; *link != NULL; link = &(*link)->next) {
      if ((*link)->resource == resource) {
         entry = *link;
         *link = entry->next;
         break;
      }
   }
   mtx_unlock(&ws->lock);
   if (!entry)
      return;

   /* Queued rendering may still read or write the allocation. */
   pipe->flush(pipe, &fence, 0);
   if (fence) {
      if (pipe->screen->fence_finish)
         (void)pipe->screen->fence_finish(pipe->screen, NULL, fence, OS_TIMEOUT_INFINITE);
      pipe->screen->fence_reference(pipe->screen, &fence, NULL);
   }
   softgpu_release_user_allocation(ws, entry->allocation, entry->runtime_resource, entry->owner);
   FREE(entry);
}
