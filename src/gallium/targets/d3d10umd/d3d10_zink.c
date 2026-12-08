/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Ahmed ARIF <arif.ing@outlook.com>
 *
 * Direct3D Gallium target that renders through Zink on the adapter's Vulkan driver.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <windows.h>
#include "winddk_compat.h"
#include <d3dkmthk.h>

#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "target-helpers/inline_debug_helper.h"
#include "zink/zink_public.h"
#include "Resource.h"

static bool
d3d10_zink_resolve_hardware_luid(D3DKMT_HANDLE hAdapter, uint64_t *luid_out)
{
   D3DKMT_ADAPTERTYPE adapter_type;
   D3DKMT_QUERYADAPTERINFO query;
   GUID target_guid;
   D3DKMT_ENUMADAPTERS2 enum_adapters;
   D3DKMT_ADAPTERINFO infos[16];

   *luid_out = 0;
   if (!hAdapter)
      return false;

   memset(&adapter_type, 0, sizeof(adapter_type));
   memset(&query, 0, sizeof(query));
   query.hAdapter = hAdapter;
   query.Type = KMTQAITYPE_ADAPTERTYPE;
   query.pPrivateDriverData = &adapter_type;
   query.PrivateDriverDataSize = sizeof(adapter_type);
   if (D3DKMTQueryAdapterInfo(&query) < 0 ||
       adapter_type.SoftwareDevice || !adapter_type.RenderSupported)
      return false;

   memset(&target_guid, 0, sizeof(target_guid));
   query.Type = KMTQAITYPE_ADAPTERGUID;
   query.pPrivateDriverData = &target_guid;
   query.PrivateDriverDataSize = sizeof(target_guid);
   if (D3DKMTQueryAdapterInfo(&query) < 0)
      return true;

   memset(&enum_adapters, 0, sizeof(enum_adapters));
   memset(infos, 0, sizeof(infos));
   enum_adapters.NumAdapters = sizeof(infos) / sizeof(infos[0]);
   enum_adapters.pAdapters = infos;
   if (D3DKMTEnumAdapters2(&enum_adapters) >= 0) {
      for (ULONG i = 0; i < enum_adapters.NumAdapters && i < sizeof(infos) / sizeof(infos[0]); ++i) {
         GUID guid;
         memset(&guid, 0, sizeof(guid));
         query.hAdapter = infos[i].hAdapter;
         query.Type = KMTQAITYPE_ADAPTERGUID;
         query.pPrivateDriverData = &guid;
         query.PrivateDriverDataSize = sizeof(guid);
         if (*luid_out == 0 &&
             D3DKMTQueryAdapterInfo(&query) >= 0 &&
             memcmp(&guid, &target_guid, sizeof(guid)) == 0) {
            memcpy(luid_out, &infos[i].AdapterLuid, sizeof(*luid_out));
         }
         D3DKMT_CLOSEADAPTER close_arg = { infos[i].hAdapter };
         (void)D3DKMTCloseAdapter(&close_arg);
      }
   }

   return true;
}

struct pipe_screen *
d3d10_create_screen(void *adapter, void *device, const void *callbacks);

UINT
d3d10_get_pipeline_support_caps(void);

struct pipe_resource *
d3d10_create_resource(struct pipe_screen *screen,
                      const struct pipe_resource *templ,
                      const D3D10GalliumResourceDesc *desc,
                      void *runtime_resource, D3DKMT_HANDLE *allocation);

bool
d3d10_get_open_resource_desc(
   const D3D10DDIARG_OPENRESOURCE *open_resource,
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

struct pipe_screen *
d3d10_create_screen(void *adapter, void *device, const void *callbacks)
{
   struct pipe_screen *screen;
   D3DKMT_HANDLE hAdapter = (D3DKMT_HANDLE)(ULONG_PTR)adapter;
   uint64_t luid64 = 0;

   (void)device;
   (void)callbacks;

   if (hAdapter && !d3d10_zink_resolve_hardware_luid(hAdapter, &luid64))
      return NULL;

   screen = luid64 ? zink_win32_create_screen(luid64) : zink_create_screen(NULL, NULL);
   if (!screen)
      return NULL;
   return debug_screen_wrap(screen);
}

UINT
d3d10_get_pipeline_support_caps(void)
{
#ifdef HAVE_VKD3D_SHADER
   return D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) |
          D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1) |
          D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0);
#else
   return D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0);
#endif
}

void *
d3d10_get_present_context(struct pipe_screen *screen)
{
   (void)screen;
   return NULL;
}

void
d3d10_finish_present(struct pipe_context *pipe)
{
   (void)pipe;
}

bool
d3d10_rotate_resource_identities(struct pipe_context *pipe,
                                 struct pipe_resource *const *resources,
                                 void *const *runtime_resources,
                                 unsigned count)
{
   (void)pipe;
   (void)resources;
   (void)runtime_resources;
   (void)count;
   return false;
}

struct pipe_resource *
d3d10_create_resource(struct pipe_screen *screen,
                      const struct pipe_resource *templ,
                      const D3D10GalliumResourceDesc *desc,
                      void *runtime_resource, D3DKMT_HANDLE *allocation)
{
   struct pipe_resource local = *templ;

   (void)desc;
   (void)runtime_resource;
   if (allocation)
      *allocation = 0;
   local.bind &= ~(PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED);
   return screen->resource_create(screen, &local);
}

bool
d3d10_get_open_resource_desc(
   const D3D10DDIARG_OPENRESOURCE *open_resource,
   D3D10GalliumResourceDesc *desc)
{
   (void)open_resource;
   (void)desc;
   return false;
}

struct pipe_resource *
d3d10_open_resource(struct pipe_screen *screen,
                    const struct pipe_resource *templ,
                    const D3D10DDIARG_OPENRESOURCE *open_resource,
                    void *runtime_resource,
                    D3DKMT_HANDLE *allocation)
{
   (void)screen;
   (void)templ;
   (void)open_resource;
   (void)runtime_resource;
   if (allocation)
      *allocation = 0;
   return NULL;
}

void
d3d10_destroy_resource(struct pipe_context *pipe,
                       struct pipe_resource *resource);

void
d3d10_destroy_resource(struct pipe_context *pipe,
                       struct pipe_resource *resource)
{
   (void)pipe;
   (void)resource;
}
