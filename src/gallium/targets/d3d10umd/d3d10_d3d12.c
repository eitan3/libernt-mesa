/*
 * PROJECT:     LiberNT Direct3D 11-on-D3D12 user-mode driver
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Gallium D3D10/11 bridge target backed by native hardware D3D12
 * COPYRIGHT:   Copyright 2026 LiberNT Team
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
#include "d3d12/d3d12_public.h"
#include "Resource.h"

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

static bool
d3d10_d3d12_umd_is_bridge_or_software(const WCHAR *path)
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
d3d10_d3d12_resolve_hardware_luid(D3DKMT_HANDLE hAdapter, LUID *luid_out, bool *has_luid)
{
   D3DKMT_ADAPTERTYPE adapter_type;
   D3DKMT_UMDFILENAMEINFO umd_name;
   D3DKMT_QUERYADAPTERINFO query;
   GUID target_guid;
   D3DKMT_ENUMADAPTERS2 enum_adapters;
   D3DKMT_ADAPTERINFO infos[16];

   memset(luid_out, 0, sizeof(*luid_out));
   *has_luid = false;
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

   memset(&umd_name, 0, sizeof(umd_name));
   umd_name.Version = KMTUMDVERSION_DX12;
   query.Type = KMTQAITYPE_UMDRIVERNAME;
   query.pPrivateDriverData = &umd_name;
   query.PrivateDriverDataSize = sizeof(umd_name);
   if (D3DKMTQueryAdapterInfo(&query) < 0 ||
       d3d10_d3d12_umd_is_bridge_or_software(umd_name.UmdFileName))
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
         if (!*has_luid &&
             D3DKMTQueryAdapterInfo(&query) >= 0 &&
             memcmp(&guid, &target_guid, sizeof(guid)) == 0) {
            *luid_out = infos[i].AdapterLuid;
            *has_luid = true;
         }
         D3DKMT_CLOSEADAPTER close_arg = { infos[i].hAdapter };
         (void)D3DKMTCloseAdapter(&close_arg);
      }
   }

   return true;
}

struct pipe_screen *
d3d10_create_screen(void *adapter, void *device, const void *callbacks)
{
   struct pipe_screen *screen;
   D3DKMT_HANDLE hAdapter = (D3DKMT_HANDLE)(ULONG_PTR)adapter;
   LUID luid;
   bool has_luid = false;

   (void)device;
   (void)callbacks;

   if (!hAdapter || !d3d10_d3d12_resolve_hardware_luid(hAdapter, &luid, &has_luid))
      return NULL;

   screen = d3d12_create_dxgi_screen(NULL, has_luid ? &luid : NULL);
   if (!screen)
      return NULL;
   return debug_screen_wrap(screen);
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
