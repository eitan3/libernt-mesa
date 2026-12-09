/**************************************************************************
 *
 * Copyright 2009-2010 VMware, Inc.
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
 *
 **************************************************************************/

/**
 * @file
 * Softpipe/LLVMpipe support.
 *
 * @author Jose Fonseca <jfonseca@vmware.com>
 */


#include <windows.h>

#include "util/u_debug.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_thread.h"
#include "util/os_time.h"
#include "util/box.h"
#include "stw_winsys.h"
#include "stw_device.h"
#include "gdi/gdi_sw_winsys.h"
#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "frontend/winsys_handle.h"
#include "drm-uapi/drm_fourcc.h"
#include "winddk_compat.h"
#include <d3dkmthk.h>
#include <dwmframe.h>
#include <drivers/directx/softgpu_2d_shared.h>

#if !defined(GALLIUM_LLVMPIPE) && !defined(GALLIUM_SOFTPIPE)
#error "mesa_gallium WGL requires GALLIUM_LLVMPIPE or GALLIUM_SOFTPIPE"
#endif

#ifdef GALLIUM_SOFTPIPE
#include "softpipe/sp_texture.h"
#include "softpipe/sp_screen.h"
#include "softpipe/sp_public.h"
#endif

#ifdef GALLIUM_LLVMPIPE
#include "llvmpipe/lp_texture.h"
#include "llvmpipe/lp_screen.h"
#include "llvmpipe/lp_public.h"
#endif

#ifdef GALLIUM_D3D12
#include "d3d12/wgl/d3d12_wgl_public.h"
#endif

#ifdef GALLIUM_ZINK
#include "zink/zink_public.h"
#endif


#ifdef GALLIUM_VC4
#include "vc4/d3dkmt/vc4_d3dkmt_public.h"
#endif
#ifdef GALLIUM_V3D
#include "v3d/d3dkmt/v3d_d3dkmt_public.h"
#endif
#ifdef GALLIUM_CROCUS
#include "crocus/d3dkmt/crocus_d3dkmt_public.h"
#endif

static struct stw_winsys stw_winsys;

#ifdef GALLIUM_LLVMPIPE
static bool use_llvmpipe = false;
#endif
#ifdef GALLIUM_D3D12
static bool use_d3d12 = false;
#endif
#ifdef GALLIUM_ZINK
static bool use_zink = false;
#endif
#ifdef GALLIUM_VC4
static bool use_vc4 = false;
#endif
#ifdef GALLIUM_V3D
static bool use_v3d = false;
#endif
#ifdef GALLIUM_CROCUS
static bool use_crocus = false;
#endif

static const char *created_driver_name = NULL;

static bool wgl_can_compose(void);
#if defined(GALLIUM_LLVMPIPE) || defined(GALLIUM_SOFTPIPE)
static bool wgl_softgpu_kmt_ready(void);
static LUID wgl_softgpu_get_luid(void);
#endif

#if defined(GALLIUM_VC4) || defined(GALLIUM_V3D) || defined(GALLIUM_CROCUS)
struct stw_shared_surface {
   struct pipe_resource *resource;
};
#endif

static bool
wgl_umd_is_bridge_or_software(const WCHAR *path)
{
   const WCHAR *base = path;
   const WCHAR *p;

   if (!path || !path[0])
      return true;

   for (p = path; *p; ++p) {
      if (*p == L'\\' || *p == L'/')
         base = p + 1;
   }

   return _wcsicmp(base, L"d3d12vk.dll") == 0 ||
          _wcsicmp(base, L"softgpud3d12.dll") == 0 ||
          _wcsicmp(base, L"d3d10warp.dll") == 0;
}

static bool
wgl_has_hardware_backend_adapter(bool require_d3d12_umd)
{
   D3DKMT_ENUMADAPTERS2 enum_adapters;
   D3DKMT_ADAPTERINFO infos[16];
   bool allow = false;

   memset(&enum_adapters, 0, sizeof(enum_adapters));
   memset(infos, 0, sizeof(infos));
   enum_adapters.NumAdapters = ARRAY_SIZE(infos);
   enum_adapters.pAdapters = infos;
   if (D3DKMTEnumAdapters2(&enum_adapters) < 0 || enum_adapters.NumAdapters == 0)
      return false;

   for (ULONG i = 0; i < enum_adapters.NumAdapters && i < ARRAY_SIZE(infos); ++i) {
      D3DKMT_ADAPTERTYPE adapter_type;
      D3DKMT_ADAPTERREGISTRYINFO reg_info;
      D3DKMT_QUERYADAPTERINFO query;
      bool is_sw = false;
      bool can_render = true;

      memset(&adapter_type, 0, sizeof(adapter_type));
      memset(&query, 0, sizeof(query));
      query.hAdapter = infos[i].hAdapter;
      query.Type = KMTQAITYPE_ADAPTERTYPE;
      query.pPrivateDriverData = &adapter_type;
      query.PrivateDriverDataSize = sizeof(adapter_type);
      if (D3DKMTQueryAdapterInfo(&query) >= 0) {
         if (adapter_type.SoftwareDevice)
            is_sw = true;
         if (!adapter_type.RenderSupported)
            can_render = false;
      }

      memset(&reg_info, 0, sizeof(reg_info));
      query.Type = KMTQAITYPE_ADAPTERREGISTRYINFO;
      query.pPrivateDriverData = &reg_info;
      query.PrivateDriverDataSize = sizeof(reg_info);
      if (D3DKMTQueryAdapterInfo(&query) >= 0 &&
          wcsstr(reg_info.AdapterString, L"Basic") != NULL)
         is_sw = true;

      if (!is_sw && can_render && !allow) {
         if (require_d3d12_umd) {
            D3DKMT_UMDFILENAMEINFO umd_name;
            memset(&umd_name, 0, sizeof(umd_name));
            umd_name.Version = KMTUMDVERSION_DX12;
            query.Type = KMTQAITYPE_UMDRIVERNAME;
            query.pPrivateDriverData = &umd_name;
            query.PrivateDriverDataSize = sizeof(umd_name);
            if (D3DKMTQueryAdapterInfo(&query) >= 0 &&
                !wgl_umd_is_bridge_or_software(umd_name.UmdFileName))
               allow = true;
         } else {
            allow = true;
         }
      }

      D3DKMT_CLOSEADAPTER close_arg = { infos[i].hAdapter };
      (void)D3DKMTCloseAdapter(&close_arg);
   }
   if (allow && require_d3d12_umd) {
      HMODULE dxil = LoadLibraryW(L"dxil.dll");
      if (!dxil)
         return false;
      FreeLibrary(dxil);
   }
   return allow;
}

/* A Vulkan swap chain presents only on the adapter that scans out the window. */
static bool
wgl_hardware_adapter_owns_display(HDC hDC)
{
   D3DKMT_OPENADAPTERFROMHDC open;
   D3DKMT_ADAPTERTYPE adapter_type;
   D3DKMT_ADAPTERREGISTRYINFO reg_info;
   D3DKMT_QUERYADAPTERINFO query;
   HDC screen_dc = NULL;
   bool owns = false;

   memset(&open, 0, sizeof(open));
   open.hDc = hDC;
   if (!hDC || D3DKMTOpenAdapterFromHdc(&open) < 0) {
      screen_dc = GetDC(NULL);
      open.hDc = screen_dc;
      if (!screen_dc || D3DKMTOpenAdapterFromHdc(&open) < 0)
         open.hAdapter = 0;
   }
   if (screen_dc)
      ReleaseDC(NULL, screen_dc);
   if (!open.hAdapter)
      return false;

   memset(&adapter_type, 0, sizeof(adapter_type));
   memset(&query, 0, sizeof(query));
   query.hAdapter = open.hAdapter;
   query.Type = KMTQAITYPE_ADAPTERTYPE;
   query.pPrivateDriverData = &adapter_type;
   query.PrivateDriverDataSize = sizeof(adapter_type);
   if (D3DKMTQueryAdapterInfo(&query) >= 0)
      owns = adapter_type.RenderSupported && !adapter_type.SoftwareDevice;

   memset(&reg_info, 0, sizeof(reg_info));
   query.Type = KMTQAITYPE_ADAPTERREGISTRYINFO;
   query.pPrivateDriverData = &reg_info;
   query.PrivateDriverDataSize = sizeof(reg_info);
   if (owns && D3DKMTQueryAdapterInfo(&query) >= 0 &&
       wcsstr(reg_info.AdapterString, L"Basic") != NULL)
      owns = false;

   D3DKMT_CLOSEADAPTER close_arg = { open.hAdapter };
   (void)D3DKMTCloseAdapter(&close_arg);
   return owns;
}

static struct pipe_screen *
wgl_screen_create_by_name(HDC hDC, const char* driver, struct sw_winsys *winsys)
{
   struct pipe_screen* screen = NULL;

#ifdef GALLIUM_LLVMPIPE
   if (strcmp(driver, "llvmpipe") == 0) {
      screen = llvmpipe_create_screen(winsys);
      if (screen)
         use_llvmpipe = true;
   }
#endif
#ifdef GALLIUM_D3D12
   if (strcmp(driver, "d3d12") == 0) {
      if (!wgl_has_hardware_backend_adapter(true))
         return NULL;
      screen = d3d12_wgl_create_screen(winsys, hDC);
      if (screen)
         use_d3d12 = true;
   }
#endif
#ifdef GALLIUM_ZINK
   if (strcmp(driver, "zink") == 0) {
      if (!wgl_has_hardware_backend_adapter(false) || !wgl_hardware_adapter_owns_display(hDC))
         return NULL;
      screen = zink_create_screen(winsys, NULL);
      if (screen)
         use_zink = true;
   }
#endif
#ifdef GALLIUM_VC4
   if (strcmp(driver, "vc4") == 0) {
      screen = vc4_d3dkmt_screen_create(NULL);
      if (screen)
         use_vc4 = true;
   }
#endif
#ifdef GALLIUM_V3D
   if (strcmp(driver, "v3d") == 0) {
      screen = v3d_d3dkmt_screen_create(NULL);
      if (screen)
         use_v3d = true;
   }
#endif
#ifdef GALLIUM_CROCUS
   if (strcmp(driver, "crocus") == 0) {
      screen = crocus_d3dkmt_screen_create();
      if (screen)
         use_crocus = true;
   }
#endif
#ifdef GALLIUM_SOFTPIPE
   if (strcmp(driver, "softpipe") == 0) {
      screen = softpipe_create_screen(winsys);
   }
#endif

   return screen;
}

static struct pipe_screen *
wgl_screen_create(HDC hDC)
{
   struct sw_winsys *winsys;
   UNUSED bool sw_only = debug_get_bool_option("LIBGL_ALWAYS_SOFTWARE", false);

   winsys = gdi_create_sw_winsys(gdi_sw_acquire_hdc_by_value, gdi_sw_release_hdc_by_value);
   if (!winsys)
      return NULL;

   const char *const drivers[] = {
      debug_get_option("GALLIUM_DRIVER", ""),
#ifdef GALLIUM_V3D
      sw_only ? "" : "v3d",
#endif
#ifdef GALLIUM_VC4
      sw_only ? "" : "vc4",
#endif
#ifdef GALLIUM_CROCUS
      sw_only ? "" : "crocus",
#endif
#ifdef GALLIUM_D3D12
      sw_only ? "" : "d3d12",
#endif
#ifdef GALLIUM_ZINK
      sw_only ? "" : "zink",
#endif
#if defined(GALLIUM_LLVMPIPE)
      "llvmpipe",
#endif
#if defined(GALLIUM_SOFTPIPE)
      "softpipe",
#endif
   };

   /* If the default driver screen creation fails, fall back to the next option in the
    * sorted list. Don't do this if GALLIUM_DRIVER is specified.
    */
   for (unsigned i = 0; i < ARRAY_SIZE(drivers); ++i) {
      struct pipe_screen* screen = wgl_screen_create_by_name(hDC, drivers[i], winsys);
      if (screen) {
         created_driver_name = drivers[i];
#ifdef GALLIUM_VC4
         if (use_vc4) {
            winsys->destroy(winsys);
            stw_winsys.presentation_trace = vc4_d3dkmt_trace_control;
            stw_winsys.presentation_trace_bank = &vc4_present_trace;
         }
#endif
#ifdef GALLIUM_CROCUS
         if (use_crocus)
            winsys->destroy(winsys);
#endif
#ifdef GALLIUM_V3D
         if (use_v3d) {
            winsys->destroy(winsys);
            stw_winsys.presentation_trace = v3d_d3dkmt_trace_control;
            stw_winsys.presentation_trace_bank = &v3d_present_trace;
         }
#endif
         return screen;
      }
      if (i == 0 && drivers[i][0] != '\0')
         break;
   }

   winsys->destroy(winsys);
   return NULL;
}


static void
wgl_present(struct pipe_screen *screen,
            struct pipe_context *ctx,
            struct pipe_resource *res,
            HDC hDC)
{
   /* This will fail if any interposing layer (trace, debug, etc) has
    * been introduced between the gallium frontends and the pipe driver.
    *
    * Ideally this would get replaced with a call to
    * pipe_screen::flush_frontbuffer().
    *
    * Failing that, it may be necessary for intervening layers to wrap
    * other structs such as this stw_winsys as well...
    */

#if defined(HAVE_SWRAST)
   struct sw_winsys *winsys = NULL;
   struct sw_displaytarget *dt = NULL;
#endif

#ifdef GALLIUM_LLVMPIPE
   if (use_llvmpipe) {
      winsys = llvmpipe_screen(screen)->winsys;
      dt = llvmpipe_resource(res)->dt;
      gdi_sw_display(winsys, dt, hDC);
      return;
   }
#endif

#ifdef GALLIUM_D3D12
   if (use_d3d12) {
      d3d12_wgl_present(screen, ctx, res, hDC);
      return;
   }
#endif

#ifdef GALLIUM_ZINK
   if (use_zink) {
      screen->flush_frontbuffer(screen, ctx, res, 0, 0, hDC, 0, NULL);
      return;
   }
#endif


#ifdef GALLIUM_VC4
   if (use_vc4) {
      screen->flush_frontbuffer(screen, ctx, res, 0, 0, hDC, 0, NULL);
      return;
   }
#endif
#ifdef GALLIUM_V3D
   if (use_v3d) {
      screen->flush_frontbuffer(screen, ctx, res, 0, 0, hDC, 0, NULL);
      return;
   }
#endif
#ifdef GALLIUM_CROCUS
   if (use_crocus) {
      crocus_d3dkmt_present(ctx, res, hDC);
      return;
   }
#endif

#ifdef GALLIUM_SOFTPIPE
   winsys = softpipe_screen(screen)->winsys,
   dt = softpipe_resource(res)->dt,
   gdi_sw_display(winsys, dt, hDC);
#endif
}


#if WINVER >= 0xA00
static bool
wgl_get_adapter_luid(struct pipe_screen* screen,
   HDC hDC,
   LUID* adapter_luid)
{
   (void)screen;
#if defined(GALLIUM_LLVMPIPE) || defined(GALLIUM_SOFTPIPE)
   if (
#ifdef GALLIUM_LLVMPIPE
       use_llvmpipe &&
#endif
       wgl_softgpu_kmt_ready()) {
      *adapter_luid = wgl_softgpu_get_luid();
      return true;
   }
#endif
   if (!stw_dev || !stw_dev->callbacks.pfnGetAdapterLuid)
      return false;

   stw_dev->callbacks.pfnGetAdapterLuid(hDC, adapter_luid);
   return true;
}
#endif


static struct stw_winsys_framebuffer *
wgl_create_framebuffer(struct pipe_screen *screen,
                       HWND hWnd,
                       int iPixelFormat)
{
#ifdef GALLIUM_D3D12
   if (use_d3d12)
      return d3d12_wgl_create_framebuffer(screen, hWnd, iPixelFormat);
#endif
   return NULL;
}

static const char *
wgl_get_name(void)
{
   return created_driver_name;
}

#if defined(GALLIUM_VC4) || defined(GALLIUM_V3D) || defined(GALLIUM_CROCUS)
static struct stw_shared_surface *
wgl_shared_surface_open(struct pipe_screen *screen,
                        HANDLE shared_handle,
                        struct pipe_resource *source,
                        LPCRECT rect)
{
   struct stw_shared_surface *surface;
   struct pipe_resource templ = { 0 };
   struct winsys_handle whandle = { 0 };
   unsigned width, height;

   /* This import path uses D3DKMT handles. The software GDI winsys
    * cannot import them; let stw_present_buffers use its normal blit path. */
   if (!wgl_can_compose() || !screen || !screen->resource_from_handle || !shared_handle ||
       !source || !rect || rect->right <= rect->left ||
       rect->bottom <= rect->top)
      return NULL;

   width = rect->right - rect->left;
   height = rect->bottom - rect->top;
   surface = CALLOC_STRUCT(stw_shared_surface);
   if (!surface)
      return NULL;

   templ.target = PIPE_TEXTURE_2D;
   templ.format = source->format;
   templ.width0 = width;
   templ.height0 = height;
   templ.depth0 = 1;
   templ.array_size = 1;
   templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SHARED;

   whandle.type = WINSYS_HANDLE_TYPE_SHARED;
   whandle.handle = shared_handle;
   whandle.stride = width * 4;
   whandle.modifier = DRM_FORMAT_MOD_LINEAR;
#ifdef GALLIUM_V3D
   if (use_v3d) {
      uint32_t shared_width, shared_height, shared_pitch;

      if (!v3d_d3dkmt_shared_surface_info(screen,
                                         (uintptr_t)shared_handle,
                                         &shared_width, &shared_height,
                                         &shared_pitch) ||
          shared_width != width || shared_height != height) {
         FREE(surface);
         return NULL;
      }
      templ.format = PIPE_FORMAT_B8G8R8A8_UNORM;
      whandle.stride = shared_pitch;
   }
#endif
#ifdef GALLIUM_CROCUS
   if (use_crocus) {
      uint32_t shared_width, shared_height, shared_pitch;

      /* A window with a frame shares its whole GDI surface, not its client. */
      if (!crocus_d3dkmt_shared_surface_info(screen,
                                             (uintptr_t)shared_handle,
                                             &shared_width, &shared_height,
                                             &shared_pitch) ||
          shared_width < width || shared_height < height) {
         FREE(surface);
         return NULL;
      }
      templ.format = PIPE_FORMAT_B8G8R8A8_UNORM;
      templ.width0 = shared_width;
      templ.height0 = shared_height;
      whandle.stride = shared_pitch;
   }
#endif
   surface->resource = screen->resource_from_handle(
      screen, &templ, &whandle, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
   if (!surface->resource) {
      FREE(surface);
      return NULL;
   }
   return surface;
}

static void
wgl_shared_surface_close(struct pipe_screen *screen,
                         struct stw_shared_surface *surface)
{
   (void)screen;
   if (!surface)
      return;
   pipe_resource_reference(&surface->resource, NULL);
   FREE(surface);
}

static bool
wgl_compose(struct pipe_screen *screen,
            struct pipe_context *context,
            struct pipe_resource *source,
            struct stw_shared_surface *dest,
            LPCRECT rect,
            ULONGLONG present_token,
            HANDLE completion_event)
{
   struct pipe_fence_handle *fence = NULL;
   struct pipe_box box;
   unsigned width, height;
   bool complete;

   (void)present_token;
   if (!screen || !context || !source || !dest || !dest->resource ||
       !rect || rect->right <= rect->left || rect->bottom <= rect->top)
      return false;

   width = MIN2((unsigned)(rect->right - rect->left), source->width0);
   width = MIN2(width, dest->resource->width0);
   height = MIN2((unsigned)(rect->bottom - rect->top), source->height0);
   height = MIN2(height, dest->resource->height0);
   u_box_2d(0, 0, width, height, &box);
#ifdef GALLIUM_VC4
   if (use_vc4) {
      struct pipe_blit_info blit = { 0 };

      blit.src.resource = source;
      blit.src.format = source->format;
      blit.src.box = box;
      blit.dst.resource = dest->resource;
      blit.dst.format = dest->resource->format;
      blit.dst.box = box;
      blit.mask = PIPE_MASK_RGBA;
      blit.filter = PIPE_TEX_FILTER_NEAREST;
      if (!vc4_render_blit_for_present(context, &blit))
         return false;
   } else
#endif
#ifdef GALLIUM_V3D
   if (use_v3d) {
      struct pipe_blit_info blit = { 0 };

      blit.src.resource = source;
      blit.src.format = source->format;
      blit.src.box = box;
      blit.dst.resource = dest->resource;
      blit.dst.format = dest->resource->format;
      blit.dst.box = box;
      blit.mask = PIPE_MASK_RGBA;
      blit.filter = PIPE_TEX_FILTER_NEAREST;
      context->blit(context, &blit);
   } else
#endif
#ifdef GALLIUM_CROCUS
   if (use_crocus) {
      struct pipe_blit_info blit = { 0 };
      bool whole = dest->resource->width0 == (unsigned)(rect->right - rect->left) &&
                   dest->resource->height0 == (unsigned)(rect->bottom - rect->top);
      unsigned x = whole ? 0 : rect->left, y = whole ? 0 : rect->top;

      if (x >= dest->resource->width0 || y >= dest->resource->height0)
         return false;
      box.width = MIN2(box.width, (int)(dest->resource->width0 - x));
      box.height = MIN2(box.height, (int)(dest->resource->height0 - y));
      blit.src.resource = source;
      blit.src.format = PIPE_FORMAT_B8G8R8X8_UNORM;
      blit.src.box = box;
      blit.dst.resource = dest->resource;
      blit.dst.format = dest->resource->format;
      blit.dst.box = box;
      blit.dst.box.x = x;
      blit.dst.box.y = y;
      blit.mask = PIPE_MASK_RGBA;
      blit.filter = PIPE_TEX_FILTER_NEAREST;
      context->blit(context, &blit);
   } else
#endif
   {
      context->resource_copy_region(context, dest->resource, 0, 0, 0, 0,
                                    source, 0, &box);
   }
   context->flush(context, &fence, PIPE_FLUSH_END_OF_FRAME);
   if (!fence)
      return false;

#ifdef GALLIUM_V3D
   if (completion_event && use_v3d)
      complete = v3d_d3dkmt_fence_signal_event(screen, fence,
                                               completion_event);
   else
#endif
   {
      complete = screen->fence_finish(screen, context, fence,
                                      OS_TIMEOUT_INFINITE);
      if (complete && completion_event)
         complete = SetEvent(completion_event);
   }
   screen->fence_reference(screen, &fence, NULL);
   return complete;
}
#endif

#if defined(GALLIUM_LLVMPIPE) || defined(GALLIUM_SOFTPIPE)
struct wgl_softgpu_kmt_state
{
   bool checked;
   bool ready;
   D3DKMT_HANDLE adapter;
   D3DKMT_HANDLE device;
   LUID luid;
};

struct wgl_softgpu_shared_alloc
{
   D3DKMT_HANDLE device;
   D3DKMT_HANDLE resource;
   D3DKMT_HANDLE allocation;
};

static once_flag g_wgl_kmt_once = ONCE_FLAG_INIT;
static struct wgl_softgpu_kmt_state g_wgl_kmt;

static void
wgl_softgpu_kmt_init_once(void)
{
   D3DKMT_ENUMADAPTERS2 enum_adapters;
   D3DKMT_ADAPTERINFO infos[16];
   D3DKMT_ADAPTERINFO chosen;
   bool found = false;

   g_wgl_kmt.checked = true;
   memset(&enum_adapters, 0, sizeof(enum_adapters));
   memset(infos, 0, sizeof(infos));
   enum_adapters.NumAdapters = ARRAY_SIZE(infos);
   enum_adapters.pAdapters = infos;
   if (D3DKMTEnumAdapters2(&enum_adapters) < 0 || enum_adapters.NumAdapters == 0)
      return;

   memset(&chosen, 0, sizeof(chosen));
   for (ULONG i = 0; i < enum_adapters.NumAdapters && i < ARRAY_SIZE(infos); ++i) {
      D3DKMT_ADAPTERTYPE adapter_type;
      D3DKMT_QUERYADAPTERINFO query;
      memset(&adapter_type, 0, sizeof(adapter_type));
      memset(&query, 0, sizeof(query));
      query.hAdapter = infos[i].hAdapter;
      query.Type = KMTQAITYPE_ADAPTERTYPE;
      query.pPrivateDriverData = &adapter_type;
      query.PrivateDriverDataSize = sizeof(adapter_type);
      if (!found &&
          D3DKMTQueryAdapterInfo(&query) >= 0 &&
          adapter_type.SoftwareDevice &&
          adapter_type.RenderSupported) {
         chosen = infos[i];
         found = true;
      } else {
         D3DKMT_CLOSEADAPTER close_arg = { infos[i].hAdapter };
         (void)D3DKMTCloseAdapter(&close_arg);
      }
   }

   if (!found || !chosen.hAdapter)
      return;

   D3DKMT_CREATEDEVICE create_dev;
   memset(&create_dev, 0, sizeof(create_dev));
   create_dev.hAdapter = chosen.hAdapter;
   if (D3DKMTCreateDevice(&create_dev) < 0 || !create_dev.hDevice) {
      D3DKMT_CLOSEADAPTER close_arg = { chosen.hAdapter };
      (void)D3DKMTCloseAdapter(&close_arg);
      return;
   }

   g_wgl_kmt.adapter = chosen.hAdapter;
   g_wgl_kmt.device = create_dev.hDevice;
   g_wgl_kmt.luid = chosen.AdapterLuid;
   g_wgl_kmt.ready = true;
}

static bool
wgl_softgpu_kmt_ready(void)
{
   call_once(&g_wgl_kmt_once, wgl_softgpu_kmt_init_once);
   return g_wgl_kmt.ready;
}

static LUID
wgl_softgpu_get_luid(void)
{
   call_once(&g_wgl_kmt_once, wgl_softgpu_kmt_init_once);
   return g_wgl_kmt.luid;
}

static void
wgl_softgpu_destroy_shared_alloc(void *priv)
{
   struct wgl_softgpu_shared_alloc *alloc = (struct wgl_softgpu_shared_alloc *)priv;
   if (!alloc)
      return;

   if (alloc->device && alloc->allocation) {
      D3DKMT_UNLOCK unlock_args;
      memset(&unlock_args, 0, sizeof(unlock_args));
      unlock_args.hDevice = alloc->device;
      unlock_args.NumAllocations = 1;
      unlock_args.phAllocations = &alloc->allocation;
      (void)D3DKMTUnlock(&unlock_args);
   }
   if (alloc->device && alloc->resource) {
      D3DKMT_DESTROYALLOCATION destroy_args;
      memset(&destroy_args, 0, sizeof(destroy_args));
      destroy_args.hDevice = alloc->device;
      destroy_args.hResource = alloc->resource;
      (void)D3DKMTDestroyAllocation(&destroy_args);
   }
   FREE(alloc);
}

static struct pipe_resource *
wgl_softgpu_create_shared_texture(struct pipe_screen *screen,
                                  const struct pipe_resource *templ,
                                  bool scanout,
                                  uint32_t *global_share)
{
   if (global_share)
      *global_share = 0;
   if (scanout || !screen || !templ || !global_share || !wgl_softgpu_kmt_ready() ||
       templ->target != PIPE_TEXTURE_2D ||
       (templ->format != PIPE_FORMAT_B8G8R8A8_UNORM &&
        templ->format != PIPE_FORMAT_B8G8R8X8_UNORM) ||
       templ->last_level || templ->array_size != 1 || templ->depth0 != 1 ||
       templ->nr_samples > 1 || !templ->width0 || !templ->height0)
      return NULL;

   const uint32_t stride = align(templ->width0 * 4u, 64u);
   const uint32_t aligned_h = align(templ->height0, 4u);
   const uint64_t total_bytes = (uint64_t)stride * (uint64_t)aligned_h;
   if (!total_bytes || total_bytes > SOFTGPU_MAX_SWD3D_ALLOCATION_SIZE)
      return NULL;

   DWM_DX_SHARED_SURFACE_INFO rt_info;
   memset(&rt_info, 0, sizeof(rt_info));
   rt_info.Magic = DWM_DX_SURFACE_INFO_MAGIC;
   rt_info.Version = DWM_DX_SURFACE_INFO_VERSION_GPU;
   rt_info.Width = templ->width0;
   rt_info.Height = templ->height0;
   rt_info.Pitch = 0;
   rt_info.Format = DWM_DX_FORMAT_B8G8R8A8_UNORM;

   SOFTGPU_SWD3D_ALLOCATION_DATA sw_priv;
   memset(&sw_priv, 0, sizeof(sw_priv));
   sw_priv.Width = templ->width0;
   sw_priv.Height = templ->height0;
   sw_priv.BitsPerPixel = 32;
   sw_priv.Magic = SOFTGPU_SWD3D_ALLOCATION_MAGIC;
   sw_priv.Version = SOFTGPU_SWD3D_ALLOCATION_VERSION;
   sw_priv.ByteSize = (ULONG)total_bytes;
   sw_priv.Stride = stride;
   sw_priv.ResourceDimension = 3u;
   sw_priv.Usage = 0u;
   sw_priv.BindFlags = 0x28u;
   sw_priv.MapFlags = 0u;
   sw_priv.MiscFlags = 0x2u;
   sw_priv.Format = (templ->format == PIPE_FORMAT_B8G8R8X8_UNORM) ? 88u : 87u;
   sw_priv.SampleCount = 1u;
   sw_priv.SampleQuality = 0u;
   sw_priv.MipLevels = 1u;
   sw_priv.ArraySize = 1u;
   sw_priv.Depth = 1u;

   D3DDDI_ALLOCATIONINFO alloc_info;
   memset(&alloc_info, 0, sizeof(alloc_info));
   alloc_info.pPrivateDriverData = &sw_priv;
   alloc_info.PrivateDriverDataSize = sizeof(sw_priv);
   alloc_info.VidPnSourceId = D3DDDI_ID_UNINITIALIZED;

   D3DKMT_CREATEALLOCATION create_alloc;
   memset(&create_alloc, 0, sizeof(create_alloc));
   create_alloc.hDevice = g_wgl_kmt.device;
   create_alloc.pPrivateRuntimeData = &rt_info;
   create_alloc.PrivateRuntimeDataSize = sizeof(rt_info);
   create_alloc.NumAllocations = 1;
   create_alloc.pAllocationInfo = &alloc_info;
   create_alloc.Flags.CreateResource = 1;
   create_alloc.Flags.CreateShared = 1;
   if (D3DKMTCreateAllocation(&create_alloc) < 0 ||
       !create_alloc.hResource || !create_alloc.hGlobalShare || !alloc_info.hAllocation)
      return NULL;

   D3DKMT_LOCK lock_args;
   memset(&lock_args, 0, sizeof(lock_args));
   lock_args.hDevice = g_wgl_kmt.device;
   lock_args.hAllocation = alloc_info.hAllocation;
   lock_args.Flags.IgnoreSync = 1;
   if (D3DKMTLock(&lock_args) < 0 || !lock_args.pData) {
      D3DKMT_DESTROYALLOCATION destroy_args = {};
      destroy_args.hDevice = g_wgl_kmt.device;
      destroy_args.hResource = create_alloc.hResource;
      (void)D3DKMTDestroyAllocation(&destroy_args);
      return NULL;
   }

   struct wgl_softgpu_shared_alloc *holder = CALLOC_STRUCT(wgl_softgpu_shared_alloc);
   if (!holder) {
      D3DKMT_UNLOCK unlock_args = {};
      unlock_args.hDevice = g_wgl_kmt.device;
      unlock_args.NumAllocations = 1;
      unlock_args.phAllocations = &alloc_info.hAllocation;
      (void)D3DKMTUnlock(&unlock_args);
      D3DKMT_DESTROYALLOCATION destroy_args = {};
      destroy_args.hDevice = g_wgl_kmt.device;
      destroy_args.hResource = create_alloc.hResource;
      (void)D3DKMTDestroyAllocation(&destroy_args);
      return NULL;
   }
   holder->device = g_wgl_kmt.device;
   holder->resource = create_alloc.hResource;
   holder->allocation = alloc_info.hAllocation;

   struct gdi_sw_external_buffer ext = {
      .magic = GDI_SW_EXTERNAL_BUFFER_MAGIC,
      .data = lock_args.pData,
      .stride = stride,
      .size = (unsigned)total_bytes,
      .destroy = wgl_softgpu_destroy_shared_alloc,
      .destroy_priv = holder,
   };
   struct winsys_handle whandle = {};
   whandle.type = GDI_SW_HANDLE_TYPE_EXTERNAL_BUFFER;
   whandle.handle = &ext;
   whandle.stride = stride;

   struct pipe_resource layout = *templ;
   layout.bind |= PIPE_BIND_RENDER_TARGET | PIPE_BIND_SHARED | PIPE_BIND_DISPLAY_TARGET;
   struct pipe_resource *res = screen->resource_from_handle(
      screen, &layout, &whandle, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
   if (!res) {
      wgl_softgpu_destroy_shared_alloc(holder);
      return NULL;
   }

   *global_share = create_alloc.hGlobalShare;
   return res;
}
#endif

static struct pipe_resource *
wgl_shared_texture_create(struct pipe_screen *screen,
                          const struct pipe_resource *templ,
                          bool scanout,
                          HANDLE *share)
{
   struct pipe_resource *resource = NULL;
   uint32_t global_share = 0;

   *share = NULL;
#ifdef GALLIUM_V3D
   if (use_v3d) {
      resource = v3d_d3dkmt_create_shared_texture(screen, templ, scanout,
                                                  &global_share);
      *share = (HANDLE)(uintptr_t)global_share;
      return resource;
   }
#endif
#if defined(GALLIUM_LLVMPIPE) || defined(GALLIUM_SOFTPIPE)
   if (
#ifdef GALLIUM_LLVMPIPE
       use_llvmpipe ||
#endif
#ifdef GALLIUM_SOFTPIPE
       strcmp(created_driver_name ? created_driver_name : "", "softpipe") == 0 ||
#endif
       false) {
      resource = wgl_softgpu_create_shared_texture(screen, templ, scanout, &global_share);
      *share = (HANDLE)(uintptr_t)global_share;
      return resource;
   }
#endif
   (void)screen;
   (void)templ;
   (void)scanout;
   return NULL;
}

static bool
wgl_signal_completion(struct pipe_screen *screen,
                      struct pipe_context *context,
                      HANDLE event)
{
   struct pipe_fence_handle *fence = NULL;
   bool complete = false;

   if (!context || !event)
      return false;
#ifdef GALLIUM_V3D
   if (use_v3d) {
      context->flush(context, &fence, 0);
      if (!fence)
         return false;
      complete = v3d_d3dkmt_fence_signal_event(screen, fence, event);
      screen->fence_reference(screen, &fence, NULL);
      return complete;
   }
#endif
#if defined(GALLIUM_LLVMPIPE) || defined(GALLIUM_SOFTPIPE)
   context->flush(context, &fence, PIPE_FLUSH_END_OF_FRAME);
   if (fence) {
      if (screen && screen->fence_finish)
         (void)screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
      if (screen && screen->fence_reference)
         screen->fence_reference(screen, &fence, NULL);
   }
   complete = SetEvent(event) != FALSE;
   return complete;
#else
   (void)screen;
   return false;
#endif
}

static bool
wgl_present_region(struct pipe_screen *screen, struct pipe_context *ctx,
                   struct pipe_resource *res, HDC hdc, const RECT *damage)
{
#ifdef GALLIUM_VC4
   if (use_vc4) {
      struct pipe_box box;
      if (damage)
         u_box_2d(damage->left, damage->top,
                  damage->right - damage->left,
                  damage->bottom - damage->top, &box);
      return vc4_d3dkmt_present(screen, ctx, res, 0, 0, hdc,
                                damage ? 1 : 0, damage ? &box : NULL);
   }
#endif
#ifdef GALLIUM_V3D
   if (use_v3d)
      return v3d_d3dkmt_present_frontbuffer(screen, ctx, res, 0, 0, hdc);
#endif
   wgl_present(screen, ctx, res, hdc);
   return true;
}

static bool
wgl_can_compose(void)
{
#ifdef GALLIUM_VC4
   if (use_vc4)
      return true;
#endif
#ifdef GALLIUM_V3D
   if (use_v3d)
      return true;
#endif
#ifdef GALLIUM_CROCUS
   if (use_crocus)
      return true;
#endif
#ifdef GALLIUM_LLVMPIPE
   if (use_llvmpipe)
      return wgl_softgpu_kmt_ready();
#endif
#ifdef GALLIUM_SOFTPIPE
   if (created_driver_name && strcmp(created_driver_name, "softpipe") == 0)
      return wgl_softgpu_kmt_ready();
#endif
   return false;
}

static struct stw_winsys stw_winsys = {
   &wgl_screen_create,
   &wgl_present,
#if WINVER >= 0xA00
   &wgl_get_adapter_luid,
#else
   NULL, /* get_adapter_luid */
#endif
#if defined(GALLIUM_VC4) || defined(GALLIUM_V3D) || defined(GALLIUM_CROCUS)
   &wgl_shared_surface_open,
   &wgl_shared_surface_close,
   &wgl_compose,
#else
   NULL, /* shared_surface_open */
   NULL, /* shared_surface_close */
   NULL, /* compose */
#endif
   &wgl_create_framebuffer,
   &wgl_get_name,
   NULL,
   NULL,
   &wgl_present_region,
   &wgl_can_compose,
   &wgl_shared_texture_create,
   &wgl_signal_completion,
};


EXTERN_C BOOL WINAPI
DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved);


BOOL WINAPI
DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
   switch (fdwReason) {
   case DLL_PROCESS_ATTACH:
      stw_init(&stw_winsys);
      stw_init_thread();
      break;

   case DLL_THREAD_ATTACH:
      stw_init_thread();
      break;

   case DLL_THREAD_DETACH:
      stw_cleanup_thread();
      break;

   case DLL_PROCESS_DETACH:
      if (lpvReserved == NULL) {
         // We're being unloaded from the process.
         stw_cleanup_thread();
         stw_cleanup();
      } else {
         // Process itself is terminating, and all threads and modules are
         // being detached.
         //
         // The order threads (including llvmpipe rasterizer threads) are
         // destroyed can not be relied up, so it's not safe to cleanup.
         //
         // However global destructors (e.g., LLVM's) will still be called, and
         // if Microsoft OPENGL32.DLL's DllMain is called after us, it will
         // still try to invoke DrvDeleteContext to destroys all outstanding,
         // so set stw_dev to NULL to return immediately if that happens.
         stw_dev = NULL;
      }
      break;
   }
   return true;
}
