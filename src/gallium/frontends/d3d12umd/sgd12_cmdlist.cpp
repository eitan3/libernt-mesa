/*
 * PROJECT:     LiberNT Direct3D 12 software user-mode driver
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Command pools, recorders, command list recording and execution
 * COPYRIGHT:   Copyright 2026 Earzu Chan <contact@earzuchan.me>
 */

#include "sgd12.h"
#include "Format.h"
#include "ShaderParse.h"

#include "cso_cache/cso_context.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_framebuffer.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_upload_mgr.h"

enum sgd12_cmd_op : uint16_t
{
   SGD12_CMD_SET_PSO = 1,
   SGD12_CMD_CLEAR_ROOT,
   SGD12_CMD_SET_ROOT_SIG,
   SGD12_CMD_SET_ROOT_TABLE,
   SGD12_CMD_SET_ROOT_CONSTANTS,
   SGD12_CMD_SET_ROOT_DESCRIPTOR,
   SGD12_CMD_IA_TOPOLOGY,
   SGD12_CMD_IA_VB,
   SGD12_CMD_IA_IB,
   SGD12_CMD_SO_TARGETS,
   SGD12_CMD_RS_VIEWPORTS,
   SGD12_CMD_RS_SCISSORS,
   SGD12_CMD_OM_BLEND_FACTOR,
   SGD12_CMD_OM_STENCIL_REF,
   SGD12_CMD_OM_RENDER_TARGETS,
   SGD12_CMD_CLEAR_RTV,
   SGD12_CMD_CLEAR_DSV,
   SGD12_CMD_CLEAR_UAV_UINT,
   SGD12_CMD_CLEAR_UAV_FLOAT,
   SGD12_CMD_DRAW,
   SGD12_CMD_DRAW_INDEXED,
   SGD12_CMD_DISPATCH,
   SGD12_CMD_EXECUTE_INDIRECT,
   SGD12_CMD_EXECUTE_BUNDLE,
   SGD12_CMD_COPY_BUFFER,
   SGD12_CMD_COPY_TEXTURE,
   SGD12_CMD_COPY_RESOURCE,
   SGD12_CMD_RESOLVE,
   SGD12_CMD_BARRIER,
   SGD12_CMD_BEGIN_QUERY,
   SGD12_CMD_END_QUERY,
   SGD12_CMD_RESOLVE_QUERY,
   SGD12_CMD_SET_PREDICATION,
   SGD12_CMD_WRITE_IMMEDIATE,
};

struct sgd12_cmd_hdr
{
   uint16_t op;
   uint16_t aux;
   uint32_t size;
};

static inline struct sgd12_command_list *
sgd12_list_from(D3D12DDI_HCOMMANDLIST handle)
{
   return static_cast<struct sgd12_command_list *>(handle.pDrvPrivate);
}

static void
sgd12_emit(struct sgd12_command_list *list, enum sgd12_cmd_op op, uint16_t aux, const void *payload, size_t size)
{
   struct sgd12_cmd_hdr hdr = { (uint16_t)op, aux, (uint32_t)size };
   const size_t base = list->commands.size();
   list->commands.resize(base + sizeof(hdr) + size);
   memcpy(list->commands.data() + base, &hdr, sizeof(hdr));
   if (size && payload)
      memcpy(list->commands.data() + base + sizeof(hdr), payload, size);
}

static void
sgd12_emit_two(struct sgd12_command_list *list, enum sgd12_cmd_op op, uint16_t aux,
               const void *a, size_t sa, const void *b, size_t sb)
{
   struct sgd12_cmd_hdr hdr = { (uint16_t)op, aux, (uint32_t)(sa + sb) };
   const size_t base = list->commands.size();
   list->commands.resize(base + sizeof(hdr) + sa + sb);
   memcpy(list->commands.data() + base, &hdr, sizeof(hdr));
   if (sa && a)
      memcpy(list->commands.data() + base + sizeof(hdr), a, sa);
   if (sb && b)
      memcpy(list->commands.data() + base + sizeof(hdr) + sa, b, sb);
}

/* Command pools and recorders */

static SIZE_T APIENTRY
sgd12_calc_pool_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_command_pool);
}

static HRESULT APIENTRY
sgd12_create_pool(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *args,
                  D3D12DDI_HCOMMANDPOOL_0040 out)
{
   (void)handle;
   struct sgd12_command_pool *pool = new (out.pDrvPrivate) sgd12_command_pool();
   pool->flags = args ? (unsigned)args->PoolFlags : 0;
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_pool(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDPOOL_0040 pool)
{
   (void)handle;
   if (pool.pDrvPrivate)
      static_cast<struct sgd12_command_pool *>(pool.pDrvPrivate)->~sgd12_command_pool();
}

static VOID APIENTRY
sgd12_reset_pool(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDPOOL_0040 pool)
{
   (void)handle;
   (void)pool;
}

static SIZE_T APIENTRY
sgd12_calc_recorder_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *args)
{
   (void)handle;
   (void)args;
   return sizeof(void *);
}

static HRESULT APIENTRY
sgd12_create_recorder(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *args,
                      D3D12DDI_HCOMMANDRECORDER_0040 out)
{
   (void)handle;
   (void)args;
   if (out.pDrvPrivate)
      memset(out.pDrvPrivate, 0, sizeof(void *));
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_recorder(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDRECORDER_0040 recorder)
{
   (void)handle;
   (void)recorder;
}

static VOID APIENTRY
sgd12_recorder_set_pool(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDRECORDER_0040 recorder, D3D12DDI_HCOMMANDPOOL_0040 pool)
{
   (void)handle;
   if (recorder.pDrvPrivate)
      *static_cast<void **>(recorder.pDrvPrivate) = pool.pDrvPrivate;
}

static SIZE_T APIENTRY
sgd12_calc_list_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_command_list);
}

static HRESULT APIENTRY
sgd12_create_list(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *args,
                  D3D12DDI_HCOMMANDLIST out, D3D12DDI_HRTCOMMANDLIST rt)
{
   if (!args || !out.pDrvPrivate)
      return E_INVALIDARG;
   struct sgd12_command_list *list = new (out.pDrvPrivate) sgd12_command_list();
   list->device = sgd12_device_from(handle);
   list->type = args->Type;
   list->rt = rt;
   list->commands.reserve(1024);
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_list(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDLIST list_handle)
{
   (void)handle;
   if (list_handle.pDrvPrivate)
      static_cast<struct sgd12_command_list *>(list_handle.pDrvPrivate)->~sgd12_command_list();
}

void
sgd12_fill_cmdlist_device_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs)
{
   funcs->pfnCalcPrivateCommandPoolSize = sgd12_calc_pool_size;
   funcs->pfnCreateCommandPool = sgd12_create_pool;
   funcs->pfnDestroyCommandPool = sgd12_destroy_pool;
   funcs->pfnResetCommandPool = sgd12_reset_pool;
   funcs->pfnCalcPrivateCommandRecorderSize = sgd12_calc_recorder_size;
   funcs->pfnCreateCommandRecorder = sgd12_create_recorder;
   funcs->pfnDestroyCommandRecorder = sgd12_destroy_recorder;
   funcs->pfnCommandRecorderSetCommandPoolAsTarget = sgd12_recorder_set_pool;
   funcs->pfnCalcPrivateCommandListSize = sgd12_calc_list_size;
   funcs->pfnCreateCommandList = sgd12_create_list;
   funcs->pfnDestroyCommandList = sgd12_destroy_list;
}

/* Command list recording DDI */

struct sgd12_root_const_cmd { uint32_t index; uint32_t offset; uint32_t count; };
struct sgd12_root_u64_cmd { uint32_t index; uint32_t kind; uint64_t value; };
struct sgd12_draw_cmd { uint32_t count; uint32_t instances; uint32_t start; int32_t base_vertex; uint32_t start_inst; };
struct sgd12_dispatch_cmd { uint32_t x, y, z; };
struct sgd12_copy_buf_cmd { struct sgd12_resource *dst; uint64_t dst_off; struct sgd12_resource *src; uint64_t src_off; uint64_t bytes; };
struct sgd12_copy_tex_cmd {
   struct sgd12_resource *dst;
   uint64_t dst_off_or_sub;
   uint8_t dst_pitched;
   uint8_t src_pitched;
   uint8_t has_box;
   uint8_t pad;
   D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT dst_layout;
   uint32_t dst_x, dst_y, dst_z;
   struct sgd12_resource *src;
   uint64_t src_off_or_sub;
   D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT src_layout;
   D3D12DDI_BOX box;
};
struct sgd12_copy_res_cmd { struct sgd12_resource *dst; struct sgd12_resource *src; };
struct sgd12_resolve_cmd {
   struct sgd12_resource *dst;
   uint32_t dst_sub;
   uint32_t dst_x, dst_y;
   struct sgd12_resource *src;
   uint32_t src_sub;
   DXGI_FORMAT format;
   uint8_t has_rect;
   D3D12DDI_RECT rect;
};
struct sgd12_rt_cmd { uint32_t count; uint32_t has_dsv; struct sgd12_view *rtvs[SGD12_MAX_RTS]; struct sgd12_view *dsv; };
struct sgd12_clear_rtv_cmd { struct sgd12_view *view; float color[4]; uint32_t rect_count; };
struct sgd12_clear_dsv_cmd { struct sgd12_view *view; uint32_t flags; float depth; uint8_t stencil; uint32_t rect_count; };
struct sgd12_clear_uav_cmd { struct sgd12_view *view; struct sgd12_resource *res; uint32_t values[4]; uint32_t rect_count; };
struct sgd12_query_cmd { struct sgd12_query_heap *heap; D3D12DDI_QUERY_TYPE type; uint32_t index; };
struct sgd12_resolve_query_cmd {
   struct sgd12_query_heap *heap;
   D3D12DDI_QUERY_TYPE type;
   uint32_t start;
   uint32_t count;
   struct sgd12_resource *dst;
   uint64_t dst_offset;
};
struct sgd12_pred_cmd { struct sgd12_resource *buf; uint64_t offset; D3D12DDI_PREDICATION_OP op; };
struct sgd12_indirect_cmd {
   struct sgd12_command_signature *sig;
   uint32_t max_count;
   struct sgd12_resource *arg_buf;
   uint64_t arg_off;
   struct sgd12_resource *cnt_buf;
   uint64_t cnt_off;
};

static VOID APIENTRY sgd12_cmd_close(D3D12DDI_HCOMMANDLIST) {}

static VOID APIENTRY
sgd12_cmd_reset(D3D12DDI_HCOMMANDLIST list_handle, const D3D12DDIARG_RESETCOMMANDLIST_0040 *args)
{
   (void)args;
   sgd12_list_from(list_handle)->commands.clear();
}

static VOID APIENTRY
sgd12_cmd_set_pso(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HPIPELINESTATE pso)
{
   struct sgd12_pipeline_state *p = static_cast<struct sgd12_pipeline_state *>(pso.pDrvPrivate);
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_PSO, 0, &p, sizeof(p));
}

static VOID APIENTRY
sgd12_cmd_clear_root(D3D12DDI_HCOMMANDLIST list_handle)
{
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_CLEAR_ROOT, 0, NULL, 0);
}

static VOID APIENTRY
sgd12_cmd_set_gfx_rs(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HROOTSIGNATURE rs)
{
   struct sgd12_root_signature *p = static_cast<struct sgd12_root_signature *>(rs.pDrvPrivate);
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_SIG, 0, &p, sizeof(p));
}

static VOID APIENTRY
sgd12_cmd_set_cs_rs(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HROOTSIGNATURE rs)
{
   struct sgd12_root_signature *p = static_cast<struct sgd12_root_signature *>(rs.pDrvPrivate);
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_SIG, 1, &p, sizeof(p));
}

static VOID APIENTRY
sgd12_cmd_set_gfx_table(D3D12DDI_HCOMMANDLIST list_handle, UINT index, D3D12DDI_GPU_DESCRIPTOR_HANDLE h)
{
   struct sgd12_root_u64_cmd c = { index, 0, h.ptr };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_TABLE, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_set_cs_table(D3D12DDI_HCOMMANDLIST list_handle, UINT index, D3D12DDI_GPU_DESCRIPTOR_HANDLE h)
{
   struct sgd12_root_u64_cmd c = { index, 0, h.ptr };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_TABLE, 1, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_set_gfx_const(D3D12DDI_HCOMMANDLIST list_handle, UINT index, UINT val, UINT offset)
{
   struct sgd12_root_const_cmd c = { index, offset, 1 };
   sgd12_emit_two(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_CONSTANTS, 0, &c, sizeof(c), &val, sizeof(val));
}

static VOID APIENTRY
sgd12_cmd_set_cs_const(D3D12DDI_HCOMMANDLIST list_handle, UINT index, UINT val, UINT offset)
{
   struct sgd12_root_const_cmd c = { index, offset, 1 };
   sgd12_emit_two(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_CONSTANTS, 1, &c, sizeof(c), &val, sizeof(val));
}

static VOID APIENTRY
sgd12_cmd_set_gfx_consts(D3D12DDI_HCOMMANDLIST list_handle, UINT index, UINT count, const void *data, UINT offset)
{
   if (!count || !data)
      return;
   struct sgd12_root_const_cmd c = { index, offset, count };
   sgd12_emit_two(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_CONSTANTS, 0,
                  &c, sizeof(c), data, (size_t)count * sizeof(uint32_t));
}

static VOID APIENTRY
sgd12_cmd_set_cs_consts(D3D12DDI_HCOMMANDLIST list_handle, UINT index, UINT count, const void *data, UINT offset)
{
   if (!count || !data)
      return;
   struct sgd12_root_const_cmd c = { index, offset, count };
   sgd12_emit_two(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_CONSTANTS, 1,
                  &c, sizeof(c), data, (size_t)count * sizeof(uint32_t));
}

static VOID APIENTRY
sgd12_cmd_set_gfx_cbv(D3D12DDI_HCOMMANDLIST list_handle, UINT index, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
   struct sgd12_root_u64_cmd c = { index, SGD12_BIND_CBV, va };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_DESCRIPTOR, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_set_cs_cbv(D3D12DDI_HCOMMANDLIST list_handle, UINT index, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
   struct sgd12_root_u64_cmd c = { index, SGD12_BIND_CBV, va };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_DESCRIPTOR, 1, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_set_gfx_srv(D3D12DDI_HCOMMANDLIST list_handle, UINT index, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
   struct sgd12_root_u64_cmd c = { index, SGD12_BIND_SRV, va };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_DESCRIPTOR, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_set_cs_srv(D3D12DDI_HCOMMANDLIST list_handle, UINT index, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
   struct sgd12_root_u64_cmd c = { index, SGD12_BIND_SRV, va };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_DESCRIPTOR, 1, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_set_gfx_uav(D3D12DDI_HCOMMANDLIST list_handle, UINT index, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
   struct sgd12_root_u64_cmd c = { index, SGD12_BIND_UAV, va };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_DESCRIPTOR, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_set_cs_uav(D3D12DDI_HCOMMANDLIST list_handle, UINT index, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
   struct sgd12_root_u64_cmd c = { index, SGD12_BIND_UAV, va };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_ROOT_DESCRIPTOR, 1, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_ia_topology(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_PRIMITIVE_TOPOLOGY topo)
{
   uint32_t v = (uint32_t)topo;
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_IA_TOPOLOGY, 0, &v, sizeof(v));
}

static VOID APIENTRY
sgd12_cmd_ia_vb(D3D12DDI_HCOMMANDLIST list_handle, UINT start_slot, UINT count, const D3D12DDI_VERTEX_BUFFER_VIEW *views)
{
   if (!count)
      return;
   if (views) {
      sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_IA_VB, (uint16_t)start_slot,
                 views, (size_t)count * sizeof(*views));
   } else {
      std::vector<D3D12DDI_VERTEX_BUFFER_VIEW> empty(count);
      memset(empty.data(), 0, count * sizeof(*views));
      sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_IA_VB, (uint16_t)start_slot,
                 empty.data(), (size_t)count * sizeof(*views));
   }
}

static VOID APIENTRY
sgd12_cmd_ia_ib(D3D12DDI_HCOMMANDLIST list_handle, const D3D12DDI_INDEX_BUFFER_VIEW *view)
{
   D3D12DDI_INDEX_BUFFER_VIEW v = {};
   if (view)
      v = *view;
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_IA_IB, 0, &v, sizeof(v));
}

static VOID APIENTRY
sgd12_cmd_so_targets(D3D12DDI_HCOMMANDLIST list_handle, UINT start_slot, UINT count,
                     const D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *views)
{
   if (!count)
      return;
   if (views) {
      sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SO_TARGETS, (uint16_t)start_slot,
                 views, (size_t)count * sizeof(*views));
   } else {
      std::vector<D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW> empty(count);
      memset(empty.data(), 0, count * sizeof(*views));
      sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SO_TARGETS, (uint16_t)start_slot,
                 empty.data(), (size_t)count * sizeof(*views));
   }
}

static VOID APIENTRY
sgd12_cmd_rs_viewports(D3D12DDI_HCOMMANDLIST list_handle, UINT count, const D3D12DDI_VIEWPORT *vps)
{
   count = MIN2(count, SGD12_MAX_VIEWPORTS);
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_RS_VIEWPORTS, (uint16_t)count,
              vps, (size_t)count * sizeof(*vps));
}

static VOID APIENTRY
sgd12_cmd_rs_scissors(D3D12DDI_HCOMMANDLIST list_handle, UINT count, const D3D12DDI_RECT *rects)
{
   count = MIN2(count, SGD12_MAX_VIEWPORTS);
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_RS_SCISSORS, (uint16_t)count,
              rects, (size_t)count * sizeof(*rects));
}

static VOID APIENTRY
sgd12_cmd_om_blend_factor(D3D12DDI_HCOMMANDLIST list_handle, const FLOAT factor[4])
{
   float v[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
   if (factor)
      memcpy(v, factor, sizeof(v));
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_OM_BLEND_FACTOR, 0, v, sizeof(v));
}

static VOID APIENTRY
sgd12_cmd_om_stencil_ref(D3D12DDI_HCOMMANDLIST list_handle, UINT ref)
{
   uint32_t v = ref;
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_OM_STENCIL_REF, 0, &v, sizeof(v));
}

static VOID APIENTRY
sgd12_cmd_om_render_targets(D3D12DDI_HCOMMANDLIST list_handle, UINT count,
                            const D3D12DDI_CPU_DESCRIPTOR_HANDLE *rtvs, BOOL single,
                            const D3D12DDI_CPU_DESCRIPTOR_HANDLE *dsv)
{
   struct sgd12_rt_cmd c = {};
   c.count = MIN2(count, SGD12_MAX_RTS);
   for (uint32_t i = 0; i < c.count; ++i) {
      SIZE_T ptr = 0;
      if (rtvs)
         ptr = single ? (rtvs[0].ptr + (SIZE_T)i * SGD12_DESCRIPTOR_SIZE) : rtvs[i].ptr;
      struct sgd12_descriptor *d = ptr ? sgd12_descriptor_from(ptr) : NULL;
      c.rtvs[i] = (d && d->type == SGD12_DESC_VIEW) ? d->view : NULL;
   }
   if (dsv && dsv->ptr) {
      struct sgd12_descriptor *d = sgd12_descriptor_from(dsv->ptr);
      if (d && d->type == SGD12_DESC_VIEW) {
         c.has_dsv = 1;
         c.dsv = d->view;
      }
   }
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_OM_RENDER_TARGETS, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_clear_rtv(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_CPU_DESCRIPTOR_HANDLE rtv,
                    const FLOAT color[4], UINT rect_count, const D3D12DDI_RECT *rects)
{
   if (!rtv.ptr || !color)
      return;
   struct sgd12_descriptor *d = sgd12_descriptor_from(rtv.ptr);
   if (!d || d->type != SGD12_DESC_VIEW || !d->view)
      return;
   struct sgd12_clear_rtv_cmd c = {};
   c.view = d->view;
   memcpy(c.color, color, sizeof(c.color));
   c.rect_count = rects ? rect_count : 0;
   sgd12_emit_two(sgd12_list_from(list_handle), SGD12_CMD_CLEAR_RTV, 0,
                  &c, sizeof(c), rects, (size_t)c.rect_count * sizeof(*rects));
}

static VOID APIENTRY
sgd12_cmd_clear_dsv(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_CPU_DESCRIPTOR_HANDLE dsv,
                    UINT flags, FLOAT depth, UINT8 stencil, UINT rect_count, const D3D12DDI_RECT *rects)
{
   if (!dsv.ptr)
      return;
   struct sgd12_descriptor *d = sgd12_descriptor_from(dsv.ptr);
   if (!d || d->type != SGD12_DESC_VIEW || !d->view)
      return;
   struct sgd12_clear_dsv_cmd c = {};
   c.view = d->view;
   c.flags = flags;
   c.depth = depth;
   c.stencil = stencil;
   c.rect_count = rects ? rect_count : 0;
   sgd12_emit_two(sgd12_list_from(list_handle), SGD12_CMD_CLEAR_DSV, 0,
                  &c, sizeof(c), rects, (size_t)c.rect_count * sizeof(*rects));
}

static VOID APIENTRY
sgd12_cmd_clear_uav_uint(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu,
                         D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE res,
                         const UINT values[4], UINT rect_count, const D3D12DDI_RECT *rects)
{
   (void)gpu;
   if (!cpu.ptr || !values)
      return;
   struct sgd12_descriptor *d = sgd12_descriptor_from(cpu.ptr);
   struct sgd12_clear_uav_cmd c = {};
   c.view = (d && d->type == SGD12_DESC_VIEW) ? d->view : NULL;
   c.res = sgd12_resource_from(res);
   memcpy(c.values, values, sizeof(c.values));
   c.rect_count = rects ? rect_count : 0;
   sgd12_emit_two(sgd12_list_from(list_handle), SGD12_CMD_CLEAR_UAV_UINT, 0,
                  &c, sizeof(c), rects, (size_t)c.rect_count * sizeof(*rects));
}

static VOID APIENTRY
sgd12_cmd_clear_uav_float(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu,
                          D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE res,
                          const FLOAT values[4], UINT rect_count, const D3D12DDI_RECT *rects)
{
   (void)gpu;
   if (!cpu.ptr || !values)
      return;
   struct sgd12_descriptor *d = sgd12_descriptor_from(cpu.ptr);
   struct sgd12_clear_uav_cmd c = {};
   c.view = (d && d->type == SGD12_DESC_VIEW) ? d->view : NULL;
   c.res = sgd12_resource_from(res);
   memcpy(c.values, values, sizeof(c.values));
   c.rect_count = rects ? rect_count : 0;
   sgd12_emit_two(sgd12_list_from(list_handle), SGD12_CMD_CLEAR_UAV_FLOAT, 0,
                  &c, sizeof(c), rects, (size_t)c.rect_count * sizeof(*rects));
}

static VOID APIENTRY
sgd12_cmd_draw(D3D12DDI_HCOMMANDLIST list_handle, UINT vcount, UINT icount, UINT vstart, UINT istart)
{
   struct sgd12_draw_cmd c = { vcount, icount, vstart, 0, istart };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_DRAW, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_draw_indexed(D3D12DDI_HCOMMANDLIST list_handle, UINT idx_count, UINT icount, UINT istart_idx,
                       INT base_vertex, UINT istart)
{
   struct sgd12_draw_cmd c = { idx_count, icount, istart_idx, base_vertex, istart };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_DRAW_INDEXED, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_dispatch(D3D12DDI_HCOMMANDLIST list_handle, UINT x, UINT y, UINT z)
{
   struct sgd12_dispatch_cmd c = { x, y, z };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_DISPATCH, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_execute_indirect(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HCOMMANDSIGNATURE sig, UINT max_count,
                           D3D12DDIARG_BUFFER_PLACEMENT arg_buf, D3D12DDIARG_BUFFER_PLACEMENT cnt_buf)
{
   struct sgd12_indirect_cmd c = {};
   c.sig = static_cast<struct sgd12_command_signature *>(sig.pDrvPrivate);
   c.max_count = max_count;
   c.arg_buf = sgd12_resource_from(arg_buf.BaseAddress.UMD.hResource);
   c.arg_off = arg_buf.BaseAddress.UMD.Offset;
   c.cnt_buf = sgd12_resource_from(cnt_buf.BaseAddress.UMD.hResource);
   c.cnt_off = cnt_buf.BaseAddress.UMD.Offset;
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_EXECUTE_INDIRECT, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_execute_bundle(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HCOMMANDLIST bundle_handle)
{
   struct sgd12_command_list *bundle = sgd12_list_from(bundle_handle);
   if (bundle && !bundle->commands.empty()) {
      sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_EXECUTE_BUNDLE, 0,
                 bundle->commands.data(), bundle->commands.size());
   }
}

static VOID APIENTRY
sgd12_cmd_copy_buffer(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDIARG_BUFFER_PLACEMENT dst,
                      D3D12DDIARG_BUFFER_PLACEMENT src, UINT64 bytes)
{
   struct sgd12_copy_buf_cmd c = {
      sgd12_resource_from(dst.BaseAddress.UMD.hResource), dst.BaseAddress.UMD.Offset,
      sgd12_resource_from(src.BaseAddress.UMD.hResource), src.BaseAddress.UMD.Offset,
      bytes,
   };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_COPY_BUFFER, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_copy_texture(D3D12DDI_HCOMMANDLIST list_handle,
                       const D3D12DDIARG_BUFFER_PLACEMENT *dst, D3D12DDIARG_PLACED_RESOURCE dst_placed,
                       UINT dst_x, UINT dst_y, UINT dst_z,
                       const D3D12DDIARG_BUFFER_PLACEMENT *src, D3D12DDIARG_PLACED_RESOURCE src_placed,
                       const D3D12DDI_BOX *src_box)
{
   if (!dst || !src)
      return;
   struct sgd12_copy_tex_cmd c = {};
   c.dst = sgd12_resource_from(dst->BaseAddress.UMD.hResource);
   c.dst_off_or_sub = dst->BaseAddress.UMD.Offset;
   c.dst_pitched = (dst_placed.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED && dst_placed.pLayout) ? 1 : 0;
   if (c.dst_pitched)
      c.dst_layout = *static_cast<const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *>(dst_placed.pLayout);
   c.dst_x = dst_x;
   c.dst_y = dst_y;
   c.dst_z = dst_z;
   c.src = sgd12_resource_from(src->BaseAddress.UMD.hResource);
   c.src_off_or_sub = src->BaseAddress.UMD.Offset;
   c.src_pitched = (src_placed.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED && src_placed.pLayout) ? 1 : 0;
   if (c.src_pitched)
      c.src_layout = *static_cast<const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *>(src_placed.pLayout);
   if (src_box) {
      c.has_box = 1;
      c.box = *src_box;
   }
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_COPY_TEXTURE, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_copy_resource(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HRESOURCE dst, D3D12DDI_HRESOURCE src)
{
   struct sgd12_copy_res_cmd c = { sgd12_resource_from(dst), sgd12_resource_from(src) };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_COPY_RESOURCE, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_resolve(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HRESOURCE dst, UINT dst_sub,
                  D3D12DDI_HRESOURCE src, UINT src_sub, DXGI_FORMAT format)
{
   struct sgd12_resolve_cmd c = {};
   c.dst = sgd12_resource_from(dst);
   c.dst_sub = dst_sub;
   c.src = sgd12_resource_from(src);
   c.src_sub = src_sub;
   c.format = format;
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_RESOLVE, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_resolve_region(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HRESOURCE dst, UINT dst_sub,
                         UINT dst_x, UINT dst_y, D3D12DDI_HRESOURCE src, UINT src_sub,
                         D3D12DDI_RECT *src_rect, DXGI_FORMAT format, D3D12DDI_RESOLVE_MODE mode)
{
   (void)mode;
   struct sgd12_resolve_cmd c = {};
   c.dst = sgd12_resource_from(dst);
   c.dst_sub = dst_sub;
   c.dst_x = dst_x;
   c.dst_y = dst_y;
   c.src = sgd12_resource_from(src);
   c.src_sub = src_sub;
   c.format = format;
   if (src_rect) {
      c.has_rect = 1;
      c.rect = *src_rect;
   }
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_RESOLVE, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_barrier(D3D12DDI_HCOMMANDLIST list_handle, UINT count, const D3D12DDIARG_RESOURCE_BARRIER_0022 *barriers)
{
   (void)barriers;
   if (count)
      sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_BARRIER, 0, NULL, 0);
}

static VOID APIENTRY
sgd12_cmd_begin_query(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HQUERYHEAP heap, D3D12DDI_QUERY_TYPE type, UINT index)
{
   struct sgd12_query_cmd c = { static_cast<struct sgd12_query_heap *>(heap.pDrvPrivate), type, index };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_BEGIN_QUERY, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_end_query(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HQUERYHEAP heap, D3D12DDI_QUERY_TYPE type, UINT index)
{
   struct sgd12_query_cmd c = { static_cast<struct sgd12_query_heap *>(heap.pDrvPrivate), type, index };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_END_QUERY, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_resolve_query(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HQUERYHEAP heap, D3D12DDI_QUERY_TYPE type,
                        UINT start, UINT count, D3D12DDI_HRESOURCE dst, UINT64 dst_off)
{
   struct sgd12_resolve_query_cmd c = {
      static_cast<struct sgd12_query_heap *>(heap.pDrvPrivate), type, start, count, sgd12_resource_from(dst), dst_off
   };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_RESOLVE_QUERY, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_set_predication(D3D12DDI_HCOMMANDLIST list_handle, D3D12DDI_HRESOURCE buf, UINT64 offset,
                          D3D12DDI_PREDICATION_OP op)
{
   struct sgd12_pred_cmd c = { sgd12_resource_from(buf), offset, op };
   sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_SET_PREDICATION, 0, &c, sizeof(c));
}

static VOID APIENTRY
sgd12_cmd_write_immediate(D3D12DDI_HCOMMANDLIST list_handle, UINT count,
                          const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *params,
                          const D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *modes)
{
   (void)modes;
   if (count && params) {
      sgd12_emit(sgd12_list_from(list_handle), SGD12_CMD_WRITE_IMMEDIATE, (uint16_t)count,
                 params, (size_t)count * sizeof(*params));
   }
}

static VOID APIENTRY sgd12_cmd_set_descriptor_heaps(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_HDESCRIPTORHEAP *) {}
static VOID APIENTRY sgd12_cmd_discard_resource(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE, const D3D12DDIARG_DISCARD_RESOURCE_0003 *) {}
static VOID APIENTRY sgd12_cmd_set_marker(D3D12DDI_HCOMMANDLIST, UINT64) {}
static VOID APIENTRY sgd12_cmd_set_depth_bounds(D3D12DDI_HCOMMANDLIST, FLOAT, FLOAT) {}
static VOID APIENTRY sgd12_cmd_set_sample_positions(D3D12DDI_HCOMMANDLIST, UINT, UINT, D3D12DDI_SAMPLE_POSITION *) {}
static VOID APIENTRY sgd12_cmd_set_protected_session(D3D12DDI_HCOMMANDLIST, D3D12DDI_HPROTECTEDRESOURCESESSION_0030) {}
static VOID APIENTRY sgd12_cmd_set_view_instance_mask(D3D12DDI_HCOMMANDLIST, UINT) {}
static VOID APIENTRY sgd12_cmd_copy_tiles(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE, const D3D12DDI_TILED_RESOURCE_COORDINATE *,
                                          const D3D12DDI_TILE_REGION_SIZE *, D3D12DDI_HRESOURCE, UINT64, D3D12DDI_TILE_COPY_FLAGS) {}

void
sgd12_fill_list_funcs(D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 *funcs)
{
   funcs->pfnCloseCommandList = sgd12_cmd_close;
   funcs->pfnResetCommandList = sgd12_cmd_reset;
   funcs->pfnDrawInstanced = sgd12_cmd_draw;
   funcs->pfnDrawIndexedInstanced = sgd12_cmd_draw_indexed;
   funcs->pfnDispatch = sgd12_cmd_dispatch;
   funcs->pfnClearUnorderedAccessViewUint = sgd12_cmd_clear_uav_uint;
   funcs->pfnClearUnorderedAccessViewFloat = sgd12_cmd_clear_uav_float;
   funcs->pfnClearRenderTargetView = sgd12_cmd_clear_rtv;
   funcs->pfnClearDepthStencilView = sgd12_cmd_clear_dsv;
   funcs->pfnDiscardResource = sgd12_cmd_discard_resource;
   funcs->pfnCopyTextureRegion = sgd12_cmd_copy_texture;
   funcs->pfnResourceCopy = sgd12_cmd_copy_resource;
   funcs->pfnCopyTiles = sgd12_cmd_copy_tiles;
   funcs->pfnCopyBufferRegion = sgd12_cmd_copy_buffer;
   funcs->pfnResourceResolveSubresource = sgd12_cmd_resolve;
   funcs->pfnExecuteBundle = sgd12_cmd_execute_bundle;
   funcs->pfnExecuteIndirect = sgd12_cmd_execute_indirect;
   funcs->pfnResourceBarrier = sgd12_cmd_barrier;
   funcs->pfnBeginQuery = sgd12_cmd_begin_query;
   funcs->pfnEndQuery = sgd12_cmd_end_query;
   funcs->pfnResolveQueryData = sgd12_cmd_resolve_query;
   funcs->pfnSetPredication = sgd12_cmd_set_predication;
   funcs->pfnIaSetTopology = sgd12_cmd_ia_topology;
   funcs->pfnRsSetViewports = sgd12_cmd_rs_viewports;
   funcs->pfnRsSetScissorRects = sgd12_cmd_rs_scissors;
   funcs->pfnOmSetBlendFactor = sgd12_cmd_om_blend_factor;
   funcs->pfnOmSetStencilRef = sgd12_cmd_om_stencil_ref;
   funcs->pfnSetPipelineState = sgd12_cmd_set_pso;
   funcs->pfnSetDescriptorHeaps = sgd12_cmd_set_descriptor_heaps;
   funcs->pfnSetComputeRootSignature = sgd12_cmd_set_cs_rs;
   funcs->pfnSetGraphicsRootSignature = sgd12_cmd_set_gfx_rs;
   funcs->pfnSetComputeRootDescriptorTable = sgd12_cmd_set_cs_table;
   funcs->pfnSetGraphicsRootDescriptorTable = sgd12_cmd_set_gfx_table;
   funcs->pfnSetComputeRoot32BitConstant = sgd12_cmd_set_cs_const;
   funcs->pfnSetGraphicsRoot32BitConstant = sgd12_cmd_set_gfx_const;
   funcs->pfnSetComputeRoot32BitConstants = sgd12_cmd_set_cs_consts;
   funcs->pfnSetGraphicsRoot32BitConstants = sgd12_cmd_set_gfx_consts;
   funcs->pfnSetComputeRootConstantBufferView = sgd12_cmd_set_cs_cbv;
   funcs->pfnSetGraphicsRootConstantBufferView = sgd12_cmd_set_gfx_cbv;
   funcs->pfnSetComputeRootShaderResourceView = sgd12_cmd_set_cs_srv;
   funcs->pfnSetGraphicsRootShaderResourceView = sgd12_cmd_set_gfx_srv;
   funcs->pfnSetComputeRootUnorderedAccessView = sgd12_cmd_set_cs_uav;
   funcs->pfnSetGraphicsRootUnorderedAccessView = sgd12_cmd_set_gfx_uav;
   funcs->pfnIASetIndexBuffer = sgd12_cmd_ia_ib;
   funcs->pfnIASetVertexBuffers = sgd12_cmd_ia_vb;
   funcs->pfnSOSetTargets = sgd12_cmd_so_targets;
   funcs->pfnOMSetRenderTargets = sgd12_cmd_om_render_targets;
   funcs->pfnSetMarker = sgd12_cmd_set_marker;
   funcs->pfnClearRootArguments = sgd12_cmd_clear_root;
   funcs->pfnAtomicCopyBufferRegion = sgd12_cmd_copy_buffer;
   funcs->pfnOMSetDepthBounds = sgd12_cmd_set_depth_bounds;
   funcs->pfnSetSamplePositions = sgd12_cmd_set_sample_positions;
   funcs->pfnResourceResolveSubresourceRegion = sgd12_cmd_resolve_region;
   funcs->pfnSetProtectedResourceSession = sgd12_cmd_set_protected_session;
   funcs->pfnWriteBufferImmediate = sgd12_cmd_write_immediate;
   funcs->pfnSetViewInstanceMask = sgd12_cmd_set_view_instance_mask;
}

/* Execution engine */

struct sgd12_root_arg_state
{
   struct sgd12_root_signature *sig = NULL;
   uint64_t values[SGD12_MAX_ROOT_PARAMS] = {};
   uint32_t constants[SGD12_MAX_ROOT_PARAMS][SGD12_MAX_ROOT_DWORDS] = {};
   uint32_t constant_counts[SGD12_MAX_ROOT_PARAMS] = {};
};

struct sgd12_exec_state
{
   struct sgd12_queue *queue = NULL;
   struct sgd12_pipeline_state *gfx_pso = NULL;
   struct sgd12_pipeline_state *cs_pso = NULL;
   struct sgd12_root_arg_state root[2];
   D3D12DDI_PRIMITIVE_TOPOLOGY topology = D3D12DDI_PRIMITIVE_TOPOLOGY_UNDEFINED;
   D3D12DDI_VERTEX_BUFFER_VIEW vbs[SGD12_MAX_VERTEX_BUFFERS] = {};
   D3D12DDI_INDEX_BUFFER_VIEW ib = {};
   struct pipe_framebuffer_state fb = {};
   struct pipe_viewport_state vps[SGD12_MAX_VIEWPORTS] = {};
   unsigned num_vps = 0;
   struct pipe_scissor_state scissors[SGD12_MAX_VIEWPORTS] = {};
   unsigned num_scissors = 0;
   struct pipe_blend_color blend_color = { { 1.0f, 1.0f, 1.0f, 1.0f } };
   struct pipe_stencil_ref stencil_ref = {};
   struct sgd12_resource *pred_buf = NULL;
   uint64_t pred_offset = 0;
   D3D12DDI_PREDICATION_OP pred_op = D3D12DDI_PREDICATION_OP_EQUAL_ZERO;
   struct pipe_query *active_query = NULL;
   struct sgd12_query_heap *active_query_heap = NULL;
   unsigned active_query_index = 0;
   bool gfx_dirty = true;
   int rs_multisample = -1;
};

static enum mesa_prim
sgd12_prim_mode(D3D12DDI_PRIMITIVE_TOPOLOGY topo, unsigned *patch_verts)
{
   *patch_verts = 0;
   if (topo >= D3D12DDI_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
       topo <= D3D12DDI_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) {
      *patch_verts = (unsigned)(topo - D3D12DDI_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + 1u;
      return MESA_PRIM_PATCHES;
   }
   switch (topo) {
   case D3D12DDI_PRIMITIVE_TOPOLOGY_POINTLIST: return MESA_PRIM_POINTS;
   case D3D12DDI_PRIMITIVE_TOPOLOGY_LINELIST: return MESA_PRIM_LINES;
   case D3D12DDI_PRIMITIVE_TOPOLOGY_LINESTRIP: return MESA_PRIM_LINE_STRIP;
   case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST: return MESA_PRIM_TRIANGLES;
   case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: return MESA_PRIM_TRIANGLE_STRIP;
   case D3D12DDI_PRIMITIVE_TOPOLOGY_LINELIST_ADJ: return MESA_PRIM_LINES_ADJACENCY;
   case D3D12DDI_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: return MESA_PRIM_LINE_STRIP_ADJACENCY;
   case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ: return MESA_PRIM_TRIANGLES_ADJACENCY;
   case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ: return MESA_PRIM_TRIANGLE_STRIP_ADJACENCY;
   default: return MESA_PRIM_TRIANGLES;
   }
}

static bool
sgd12_predicated_out(const struct sgd12_exec_state *st)
{
   if (!st->pred_buf || !st->pred_buf->cpu || st->pred_offset + sizeof(uint64_t) > st->pred_buf->size)
      return false;
   uint64_t val = 0;
   memcpy(&val, st->pred_buf->cpu + st->pred_offset, sizeof(val));
   return st->pred_op == D3D12DDI_PREDICATION_OP_NOT_EQUAL_ZERO ? (val != 0) : (val == 0);
}

static void
sgd12_bind_stage_resources(struct sgd12_exec_state *st, struct sgd12_shader *shader,
                           const struct sgd12_root_arg_state &args,
                           const struct sgd12_root_signature *rs)
{
   struct pipe_context *pipe = st->queue->pipe;
   struct sgd12_device *device = st->queue->device;
   const mesa_shader_stage stage = shader->stage;

   struct pipe_sampler_view *srvs[SGD12_MAX_SRVS] = {};
   unsigned num_srvs = 0;
   void *samplers[SGD12_MAX_SAMPLERS] = {};
   unsigned num_samplers = 0;
   struct pipe_image_view images[PIPE_MAX_SHADER_IMAGES] = {};
   unsigned num_images = 0;

   for (const struct sgd12_binding &b : shader->bindings) {
      for (unsigned k = 0; k < b.count; ++k) {
         const unsigned slot = b.slot + k;
         switch (b.kind) {
         case SGD12_BIND_CBV: {
            struct pipe_constant_buffer cb = {};
            if (b.source == SGD12_SOURCE_ROOT_CONSTANTS && b.root_index < SGD12_MAX_ROOT_PARAMS) {
               unsigned dwords = args.constant_counts[b.root_index];
               if (rs && b.root_index < rs->params.size())
                  dwords = MAX2(dwords, rs->params[b.root_index].constants);
               if (dwords) {
                  const unsigned bytes = align(dwords * 4u, 16u);
                  unsigned up_off = 0;
                  void *ptr = NULL;
                  u_upload_alloc_ref(st->queue->upload, 0, bytes, 16, &up_off, &cb.buffer, &ptr);
                  if (ptr) {
                     memset(ptr, 0, bytes);
                     memcpy(ptr, args.constants[b.root_index], MIN2(dwords, SGD12_MAX_ROOT_DWORDS) * 4u);
                     cb.buffer_offset = up_off;
                     cb.buffer_size = bytes;
                  }
               }
            } else if (b.source == SGD12_SOURCE_ROOT_DESCRIPTOR && b.root_index < SGD12_MAX_ROOT_PARAMS) {
               uint64_t off = 0;
               struct sgd12_resource *res = sgd12_lookup_buffer(device, args.values[b.root_index], &off);
               if (res && res->pipe) {
                  cb.buffer = res->pipe;
                  cb.buffer_offset = (unsigned)off;
                  cb.buffer_size = (unsigned)(res->size - off);
               }
            } else if (b.source == SGD12_SOURCE_TABLE && b.root_index < SGD12_MAX_ROOT_PARAMS &&
                       args.values[b.root_index]) {
               const struct sgd12_descriptor *d =
                  sgd12_descriptor_from((SIZE_T)(args.values[b.root_index] +
                                                 (uint64_t)(b.table_offset + k) * SGD12_DESCRIPTOR_SIZE));
               if (d && d->type == SGD12_DESC_CBV && d->cbv_va) {
                  uint64_t off = 0;
                  struct sgd12_resource *res = sgd12_lookup_buffer(device, d->cbv_va, &off);
                  if (res && res->pipe) {
                     cb.buffer = res->pipe;
                     cb.buffer_offset = (unsigned)off;
                     cb.buffer_size = MIN2(d->cbv_size, (unsigned)(res->size - off));
                  }
               }
            }
            const unsigned pipe_slot = Shader_pipe_constant_buffer_index(slot);
            if (pipe_slot < PIPE_MAX_CONSTANT_BUFFERS)
               pipe->set_constant_buffer(pipe, stage, pipe_slot, &cb);
            if (b.source == SGD12_SOURCE_ROOT_CONSTANTS && cb.buffer)
               pipe_resource_reference(&cb.buffer, NULL);
            break;
         }
         case SGD12_BIND_SRV: {
            if (slot >= SGD12_MAX_SRVS)
               break;
            struct pipe_sampler_view *sv = NULL;
            if (b.source == SGD12_SOURCE_ROOT_DESCRIPTOR && b.root_index < SGD12_MAX_ROOT_PARAMS) {
               uint64_t off = 0;
               struct sgd12_resource *res = sgd12_lookup_buffer(device, args.values[b.root_index], &off);
               if (res)
                  sv = sgd12_buffer_sampler_view(device, res, off, res->size - off, PIPE_FORMAT_R32_UINT);
            } else if (b.source == SGD12_SOURCE_TABLE && b.root_index < SGD12_MAX_ROOT_PARAMS &&
                       args.values[b.root_index]) {
               const struct sgd12_descriptor *d =
                  sgd12_descriptor_from((SIZE_T)(args.values[b.root_index] +
                                                 (uint64_t)(b.table_offset + k) * SGD12_DESCRIPTOR_SIZE));
               if (d && d->type == SGD12_DESC_VIEW && d->view)
                  sv = d->view->sampler_view;
            }
            srvs[slot] = sv;
            num_srvs = MAX2(num_srvs, slot + 1u);
            break;
         }
         case SGD12_BIND_SAMPLER: {
            if (slot >= SGD12_MAX_SAMPLERS)
               break;
            void *cso = NULL;
            if (b.source == SGD12_SOURCE_STATIC_SAMPLER && rs && b.root_index < rs->static_samplers.size()) {
               if (rs->static_samplers[b.root_index].sampler)
                  cso = rs->static_samplers[b.root_index].sampler->cso;
            } else if (b.source == SGD12_SOURCE_TABLE && b.root_index < SGD12_MAX_ROOT_PARAMS &&
                       args.values[b.root_index]) {
               const struct sgd12_descriptor *d =
                  sgd12_descriptor_from((SIZE_T)(args.values[b.root_index] +
                                                 (uint64_t)(b.table_offset + k) * SGD12_DESCRIPTOR_SIZE));
               if (d && d->type == SGD12_DESC_SAMPLER && d->sampler)
                  cso = d->sampler->cso;
            }
            samplers[slot] = cso;
            num_samplers = MAX2(num_samplers, slot + 1u);
            break;
         }
         case SGD12_BIND_UAV: {
            if (slot >= SGD12_MAX_UAVS)
               break;
            if (b.source == SGD12_SOURCE_ROOT_DESCRIPTOR && b.root_index < SGD12_MAX_ROOT_PARAMS) {
               uint64_t off = 0;
               struct sgd12_resource *res = sgd12_lookup_buffer(device, args.values[b.root_index], &off);
               if (res && res->pipe) {
                  images[slot].resource = res->pipe;
                  images[slot].format = PIPE_FORMAT_R32_UINT;
                  images[slot].access = PIPE_IMAGE_ACCESS_READ_WRITE;
                  images[slot].shader_access = PIPE_IMAGE_ACCESS_READ_WRITE;
                  images[slot].u.buf.offset = (unsigned)off;
                  images[slot].u.buf.size = (unsigned)(res->size - off);
               }
            } else if (b.source == SGD12_SOURCE_TABLE && b.root_index < SGD12_MAX_ROOT_PARAMS &&
                       args.values[b.root_index]) {
               const struct sgd12_descriptor *d =
                  sgd12_descriptor_from((SIZE_T)(args.values[b.root_index] +
                                                 (uint64_t)(b.table_offset + k) * SGD12_DESCRIPTOR_SIZE));
               if (d && d->type == SGD12_DESC_VIEW && d->view) {
                  images[slot] = d->view->image;
                  if (b.counter != ~0u && d->view->counter && d->view->counter->pipe) {
                     const unsigned cslot = shader->counter_base + b.counter + k;
                     assert(cslot < PIPE_MAX_SHADER_IMAGES);
                     images[cslot].resource = d->view->counter->pipe;
                     images[cslot].format = PIPE_FORMAT_R32_UINT;
                     images[cslot].access = PIPE_IMAGE_ACCESS_READ_WRITE;
                     images[cslot].shader_access = PIPE_IMAGE_ACCESS_READ_WRITE;
                     images[cslot].u.buf.offset = (unsigned)d->view->counter_offset;
                     images[cslot].u.buf.size = 4u;
                     num_images = MAX2(num_images, cslot + 1u);
                  }
               }
            }
            num_images = MAX2(num_images, slot + 1u);
            break;
         }
         }
      }
   }

   pipe->set_sampler_views(pipe, stage, 0, num_srvs, 0, num_srvs ? srvs : NULL);
   pipe->bind_sampler_states(pipe, stage, 0, num_samplers, num_samplers ? samplers : NULL);
   if (pipe->set_shader_images)
      pipe->set_shader_images(pipe, stage, 0, num_images, 0, num_images ? images : NULL);
}

static void
sgd12_prepare_graphics(struct sgd12_exec_state *st)
{
   struct pipe_context *pipe = st->queue->pipe;
   struct cso_context *cso = st->queue->cso;
   struct sgd12_device *device = st->queue->device;
   struct sgd12_pipeline_state *pso = st->gfx_pso;

   if (!pso)
      return;

   /* Triangles rasterize per sample on a multisampled target, and the sample
    * mask applies to the single sample of any other target. */
   const int multisample = util_framebuffer_get_num_samples(&st->fb) > 1 || !(pso->sample_mask & 1);
   if (pso->rasterizer && (st->gfx_dirty || multisample != st->rs_multisample)) {
      struct pipe_rasterizer_state rs = pso->rasterizer->state;
      rs.multisample = multisample;
      cso_set_rasterizer(cso, &rs);
      st->rs_multisample = multisample;
   }

   if (st->gfx_dirty) {
      if (pso->blend)
         cso_set_blend(cso, &pso->blend->state);
      if (pso->depth_stencil)
         cso_set_depth_stencil_alpha(cso, &pso->depth_stencil->state);
      pipe->set_sample_mask(pipe, pso->sample_mask);
      pipe->set_blend_color(pipe, &st->blend_color);
      pipe->set_stencil_ref(pipe, st->stencil_ref);

      void *vs = sgd12_queue_get_shader_cso(st->queue, pso->shaders[MESA_SHADER_VERTEX]);
      void *fs = sgd12_queue_get_shader_cso(st->queue, pso->shaders[MESA_SHADER_FRAGMENT]);
      void *gs = sgd12_queue_get_shader_cso(st->queue, pso->shaders[MESA_SHADER_GEOMETRY]);
      void *tcs = sgd12_queue_get_shader_cso(st->queue, pso->shaders[MESA_SHADER_TESS_CTRL]);
      void *tes = sgd12_queue_get_shader_cso(st->queue, pso->shaders[MESA_SHADER_TESS_EVAL]);
      cso_set_vertex_shader_handle(cso, vs);
      cso_set_fragment_shader_handle(cso, fs);
      cso_set_geometry_shader_handle(cso, gs);
      if (pipe->bind_tcs_state)
         cso_set_tessctrl_shader_handle(cso, tcs);
      if (pipe->bind_tes_state)
         cso_set_tesseval_shader_handle(cso, tes);
      st->gfx_dirty = false;
   }

   /* Vertex elements matched to VS NIR driver locations + bound VB strides */
   struct cso_velems_state velems = {};
   struct sgd12_shader *vs = pso->shaders[MESA_SHADER_VERTEX];
   if (vs && vs->num_vs_inputs) {
      velems.count = MIN2(vs->num_vs_inputs, PIPE_MAX_ATTRIBS);
      for (unsigned dloc = 0; dloc < velems.count; ++dloc) {
         bool matched = false;
         if (pso->layout) {
            for (const D3D12DDIARG_INPUT_ELEMENT_DESC &e : pso->layout->elements) {
               if (e.InputRegister < PIPE_MAX_ATTRIBS && vs->vs_input_driver_loc[e.InputRegister] == dloc) {
                  velems.velems[dloc].src_offset = e.AlignedByteOffset;
                  velems.velems[dloc].vertex_buffer_index = e.InputSlot;
                  velems.velems[dloc].src_format = sgd12_format(e.Format);
                  velems.velems[dloc].instance_divisor =
                     e.InputSlotClass == D3D12DDI_INPUT_CLASSIFICIATION_PER_INSTANCE_DATA ? e.InstanceDataStepRate : 0;
                  velems.velems[dloc].src_stride =
                     e.InputSlot < SGD12_MAX_VERTEX_BUFFERS ? st->vbs[e.InputSlot].StrideInBytes : 0;
                  matched = true;
                  break;
               }
            }
         }
         if (!matched) {
            velems.velems[dloc].src_offset = 0;
            velems.velems[dloc].vertex_buffer_index = 0;
            velems.velems[dloc].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
            velems.velems[dloc].src_stride = 0;
         }
      }
   }
   cso_set_vertex_elements(cso, &velems);

   /* Vertex buffers */
   struct pipe_vertex_buffer pvbs[SGD12_MAX_VERTEX_BUFFERS] = {};
   unsigned num_vbs = 0;
   for (unsigned i = 0; i < SGD12_MAX_VERTEX_BUFFERS; ++i) {
      if (!st->vbs[i].BufferLocation || !st->vbs[i].SizeInBytes)
         continue;
      uint64_t off = 0;
      struct sgd12_resource *res = sgd12_lookup_buffer(device, st->vbs[i].BufferLocation, &off);
      if (res && res->pipe) {
         pvbs[i].buffer.resource = res->pipe;
         pvbs[i].buffer_offset = (unsigned)off;
         num_vbs = i + 1u;
      }
   }
   pipe->set_vertex_buffers(pipe, num_vbs, num_vbs ? pvbs : NULL);

   /* Viewports and scissors */
   if (st->num_vps)
      pipe->set_viewport_states(pipe, 0, st->num_vps, st->vps);
   if (st->num_scissors) {
      pipe->set_scissor_states(pipe, 0, st->num_scissors, st->scissors);
   } else if (st->fb.width && st->fb.height) {
      struct pipe_scissor_state def_sc = { 0, 0, st->fb.width, st->fb.height };
      pipe->set_scissor_states(pipe, 0, 1, &def_sc);
   }

   /* Shader bindings */
   const struct sgd12_root_signature *rs = st->root[0].sig ? st->root[0].sig : pso->root_signature;
   static const mesa_shader_stage gfx_stages[] = {
      MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT, MESA_SHADER_GEOMETRY,
      MESA_SHADER_TESS_CTRL, MESA_SHADER_TESS_EVAL,
   };
   for (mesa_shader_stage stage : gfx_stages) {
      if (pso->shaders[stage])
         sgd12_bind_stage_resources(st, pso->shaders[stage], st->root[0], rs);
   }
}

static void
sgd12_do_draw(struct sgd12_exec_state *st, bool indexed, uint32_t count, uint32_t instances,
              uint32_t start, int32_t base_vertex, uint32_t start_instance)
{
   if (!count || !instances || !st->gfx_pso || sgd12_predicated_out(st))
      return;

   sgd12_prepare_graphics(st);
   struct pipe_context *pipe = st->queue->pipe;
   unsigned patch_verts = 0;
   struct pipe_draw_info info = {};
   info.mode = sgd12_prim_mode(st->topology, &patch_verts);
   if (patch_verts && pipe->set_patch_vertices)
      pipe->set_patch_vertices(pipe, (uint8_t)patch_verts);
   info.instance_count = instances;
   info.start_instance = start_instance;

   struct pipe_draw_start_count_bias draw = {};
   draw.start = start;
   draw.count = count;
   draw.index_bias = base_vertex;

   if (indexed) {
      uint64_t off = 0;
      struct sgd12_resource *ib_res = sgd12_lookup_buffer(st->queue->device, st->ib.BufferLocation, &off);
      if (!ib_res || !ib_res->pipe)
         return;
      const unsigned index_size = st->ib.Format == DXGI_FORMAT_R32_UINT ? 4u : 2u;
      info.index_size = (uint8_t)index_size;
      info.index.resource = ib_res->pipe;
      draw.start = start + (unsigned)(off / index_size);
      if (st->gfx_pso->strip_cut != D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED) {
         info.primitive_restart = true;
         info.restart_index = st->gfx_pso->strip_cut == D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF
                              ? 0xffffffffu : 0xffffu;
      }
   }
   pipe->draw_vbo(pipe, &info, 0, NULL, &draw, 1);
}

static void
sgd12_do_dispatch(struct sgd12_exec_state *st, uint32_t x, uint32_t y, uint32_t z)
{
   if (!x || !y || !z || !st->cs_pso || !st->cs_pso->shaders[MESA_SHADER_COMPUTE] || sgd12_predicated_out(st))
      return;
   struct pipe_context *pipe = st->queue->pipe;
   struct sgd12_shader *cs = st->cs_pso->shaders[MESA_SHADER_COMPUTE];
   void *cso = sgd12_queue_get_shader_cso(st->queue, cs);
   if (!cso || !pipe->bind_compute_state || !pipe->launch_grid)
      return;

   pipe->bind_compute_state(pipe, cso);
   const struct sgd12_root_signature *rs = st->root[1].sig ? st->root[1].sig : st->cs_pso->root_signature;
   sgd12_bind_stage_resources(st, cs, st->root[1], rs);

   struct pipe_grid_info grid = {};
   grid.block[0] = MAX2(cs->block[0], 1u);
   grid.block[1] = MAX2(cs->block[1], 1u);
   grid.block[2] = MAX2(cs->block[2], 1u);
   grid.grid[0] = x;
   grid.grid[1] = y;
   grid.grid[2] = z;
   pipe->launch_grid(pipe, &grid);
   if (pipe->memory_barrier)
      pipe->memory_barrier(pipe, PIPE_BARRIER_ALL);
}

static void
sgd12_do_copy_texture(struct sgd12_exec_state *st, const struct sgd12_copy_tex_cmd *c)
{
   if (!c->dst || !c->src || !c->dst->pipe || !c->src->pipe)
      return;
   struct pipe_context *pipe = st->queue->pipe;

   if (!c->dst_pitched && c->src_pitched) {
      /* Buffer (pitched footprint) -> Texture subresource */
      const unsigned sub = (unsigned)c->dst_off_or_sub;
      const unsigned mip = sub % MAX2(c->dst->mip_levels, 1u);
      const unsigned layer = sub / MAX2(c->dst->mip_levels, 1u);
      const enum pipe_format fmt = c->dst->pipe->format;
      const unsigned bx = c->has_box ? (unsigned)c->box.Left : 0;
      const unsigned by = c->has_box ? (unsigned)c->box.Top : 0;
      const unsigned bz = c->has_box ? (unsigned)c->box.Front : 0;
      const unsigned w = c->has_box ? (unsigned)(c->box.Right - c->box.Left) : c->src_layout.PhysicalWidth;
      const unsigned h = c->has_box ? (unsigned)(c->box.Bottom - c->box.Top) : c->src_layout.PhysicalHeight;
      const unsigned d = c->has_box ? (unsigned)(c->box.Back - c->box.Front) : c->src_layout.PhysicalDepth;
      const unsigned mw = u_minify(c->dst->pipe->width0, mip);
      const unsigned mh = u_minify(c->dst->pipe->height0, mip);
      const unsigned md = c->dst->type == D3D12DDI_RT_TEXTURE3D ? u_minify(c->dst->pipe->depth0, mip) : 1u;
      struct pipe_box dst_box = {};
      dst_box.x = (int)c->dst_x;
      dst_box.y = (int)c->dst_y;
      dst_box.z = (int)(c->dst->type == D3D12DDI_RT_TEXTURE3D ? c->dst_z : layer);
      dst_box.width = (int)MIN2(w, mw > c->dst_x ? mw - c->dst_x : 0);
      dst_box.height = (int)MIN2(h, mh > c->dst_y ? mh - c->dst_y : 0);
      dst_box.depth = (int)MIN2(d, md > c->dst_z ? md - c->dst_z : 0);
      if (dst_box.width <= 0 || dst_box.height <= 0 || dst_box.depth <= 0 || !c->src->cpu)
         return;
      const unsigned bw = util_format_get_blockwidth(fmt);
      const unsigned bh = util_format_get_blockheight(fmt);
      const unsigned bs = util_format_get_blocksize(fmt);
      const uint64_t src_off = c->src_off_or_sub +
                               (uint64_t)bz * c->src_layout.SlicePitch +
                               (uint64_t)(by / bh) * c->src_layout.Pitch +
                               (uint64_t)(bx / bw) * bs;
      if (src_off >= c->src->size)
         return;
      pipe->texture_subdata(pipe, c->dst->pipe, mip, PIPE_MAP_WRITE, &dst_box,
                            c->src->cpu + src_off, c->src_layout.Pitch, c->src_layout.SlicePitch);
      return;
   }

   if (c->dst_pitched && !c->src_pitched) {
      /* Texture subresource -> Buffer (pitched footprint) */
      const unsigned sub = (unsigned)c->src_off_or_sub;
      const unsigned mip = sub % MAX2(c->src->mip_levels, 1u);
      const unsigned layer = sub / MAX2(c->src->mip_levels, 1u);
      const unsigned mw = u_minify(c->src->pipe->width0, mip);
      const unsigned mh = u_minify(c->src->pipe->height0, mip);
      const unsigned md = c->src->type == D3D12DDI_RT_TEXTURE3D ? u_minify(c->src->pipe->depth0, mip) : 1u;
      struct pipe_box src_box = {};
      src_box.x = c->has_box ? (int)c->box.Left : 0;
      src_box.y = c->has_box ? (int)c->box.Top : 0;
      src_box.z = (int)(c->src->type == D3D12DDI_RT_TEXTURE3D ? (c->has_box ? c->box.Front : 0) : layer);
      src_box.width = (int)(c->has_box ? (c->box.Right - c->box.Left) : mw);
      src_box.height = (int)(c->has_box ? (c->box.Bottom - c->box.Top) : mh);
      src_box.depth = (int)(c->has_box ? (c->box.Back - c->box.Front) : md);
      if (src_box.width <= 0 || src_box.height <= 0 || src_box.depth <= 0 || !c->dst->cpu)
         return;
      struct pipe_transfer *xfer = NULL;
      uint8_t *mapped = static_cast<uint8_t *>(pipe->texture_map(pipe, c->src->pipe, mip, PIPE_MAP_READ, &src_box, &xfer));
      if (!mapped)
         return;
      const enum pipe_format fmt = c->src->pipe->format;
      const unsigned bw = util_format_get_blockwidth(fmt);
      const unsigned bh = util_format_get_blockheight(fmt);
      const unsigned bs = util_format_get_blocksize(fmt);
      const unsigned row_bytes = DIV_ROUND_UP((unsigned)src_box.width, bw) * bs;
      const unsigned rows = DIV_ROUND_UP((unsigned)src_box.height, bh);
      for (int z = 0; z < src_box.depth; ++z) {
         for (unsigned y = 0; y < rows; ++y) {
            const uint64_t dst_off = c->dst_off_or_sub +
                                     (uint64_t)(c->dst_z + (unsigned)z) * c->dst_layout.SlicePitch +
                                     (uint64_t)(c->dst_y / bh + y) * c->dst_layout.Pitch +
                                     (uint64_t)(c->dst_x / bw) * bs;
            if (dst_off + row_bytes <= c->dst->size) {
               memcpy(c->dst->cpu + dst_off,
                      mapped + (size_t)z * xfer->layer_stride + (size_t)y * xfer->stride,
                      row_bytes);
            }
         }
      }
      pipe->texture_unmap(pipe, xfer);
      return;
   }

   if (!c->dst_pitched && !c->src_pitched) {
      /* Texture subresource -> Texture subresource */
      const unsigned dst_sub = (unsigned)c->dst_off_or_sub;
      const unsigned dst_mip = dst_sub % MAX2(c->dst->mip_levels, 1u);
      const unsigned dst_layer = dst_sub / MAX2(c->dst->mip_levels, 1u);
      const unsigned src_sub = (unsigned)c->src_off_or_sub;
      const unsigned src_mip = src_sub % MAX2(c->src->mip_levels, 1u);
      const unsigned src_layer = src_sub / MAX2(c->src->mip_levels, 1u);
      const unsigned mw = u_minify(c->src->pipe->width0, src_mip);
      const unsigned mh = u_minify(c->src->pipe->height0, src_mip);
      const unsigned md = c->src->type == D3D12DDI_RT_TEXTURE3D ? u_minify(c->src->pipe->depth0, src_mip) : 1u;
      struct pipe_box src_box = {};
      src_box.x = c->has_box ? (int)c->box.Left : 0;
      src_box.y = c->has_box ? (int)c->box.Top : 0;
      src_box.z = (int)(c->src->type == D3D12DDI_RT_TEXTURE3D ? (c->has_box ? c->box.Front : 0) : src_layer);
      src_box.width = (int)(c->has_box ? (c->box.Right - c->box.Left) : mw);
      src_box.height = (int)(c->has_box ? (c->box.Bottom - c->box.Top) : mh);
      src_box.depth = (int)(c->has_box ? (c->box.Back - c->box.Front) : md);
      const unsigned dst_z = c->dst->type == D3D12DDI_RT_TEXTURE3D ? c->dst_z : dst_layer;
      pipe->resource_copy_region(pipe, c->dst->pipe, dst_mip, c->dst_x, c->dst_y, dst_z,
                                 c->src->pipe, src_mip, &src_box);
   }
}

static void
sgd12_execute_stream(struct sgd12_exec_state *st, const uint8_t *data, size_t size)
{
   struct pipe_context *pipe = st->queue->pipe;
   size_t pos = 0;

   while (pos + sizeof(struct sgd12_cmd_hdr) <= size) {
      struct sgd12_cmd_hdr hdr;
      memcpy(&hdr, data + pos, sizeof(hdr));
      pos += sizeof(hdr);
      if (pos + hdr.size > size)
         break;
      const uint8_t *payload = data + pos;
      pos += hdr.size;

      switch ((enum sgd12_cmd_op)hdr.op) {
      case SGD12_CMD_SET_PSO: {
         struct sgd12_pipeline_state *pso = NULL;
         memcpy(&pso, payload, sizeof(pso));
         if (pso) {
            if (pso->compute) {
               st->cs_pso = pso;
            } else {
               st->gfx_pso = pso;
               st->gfx_dirty = true;
            }
         }
         break;
      }
      case SGD12_CMD_CLEAR_ROOT:
         st->root[0] = sgd12_root_arg_state();
         st->root[1] = sgd12_root_arg_state();
         break;
      case SGD12_CMD_SET_ROOT_SIG: {
         struct sgd12_root_signature *rs = NULL;
         memcpy(&rs, payload, sizeof(rs));
         st->root[hdr.aux & 1u].sig = rs;
         break;
      }
      case SGD12_CMD_SET_ROOT_TABLE:
      case SGD12_CMD_SET_ROOT_DESCRIPTOR: {
         struct sgd12_root_u64_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (c.index < SGD12_MAX_ROOT_PARAMS)
            st->root[hdr.aux & 1u].values[c.index] = c.value;
         break;
      }
      case SGD12_CMD_SET_ROOT_CONSTANTS: {
         struct sgd12_root_const_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (c.index < SGD12_MAX_ROOT_PARAMS && c.offset < SGD12_MAX_ROOT_DWORDS) {
            const uint32_t n = MIN2(c.count, SGD12_MAX_ROOT_DWORDS - c.offset);
            memcpy(&st->root[hdr.aux & 1u].constants[c.index][c.offset], payload + sizeof(c), n * sizeof(uint32_t));
            st->root[hdr.aux & 1u].constant_counts[c.index] =
               MAX2(st->root[hdr.aux & 1u].constant_counts[c.index], c.offset + n);
         }
         break;
      }
      case SGD12_CMD_IA_TOPOLOGY: {
         uint32_t v = 0;
         memcpy(&v, payload, sizeof(v));
         st->topology = (D3D12DDI_PRIMITIVE_TOPOLOGY)v;
         break;
      }
      case SGD12_CMD_IA_VB: {
         const unsigned count = hdr.size / sizeof(D3D12DDI_VERTEX_BUFFER_VIEW);
         for (unsigned i = 0; i < count && (hdr.aux + i) < SGD12_MAX_VERTEX_BUFFERS; ++i)
            memcpy(&st->vbs[hdr.aux + i], payload + i * sizeof(D3D12DDI_VERTEX_BUFFER_VIEW),
                   sizeof(D3D12DDI_VERTEX_BUFFER_VIEW));
         break;
      }
      case SGD12_CMD_IA_IB:
         memcpy(&st->ib, payload, sizeof(st->ib));
         break;
      case SGD12_CMD_SO_TARGETS:
         break;
      case SGD12_CMD_RS_VIEWPORTS: {
         const unsigned count = MIN2((unsigned)hdr.aux, SGD12_MAX_VIEWPORTS);
         const D3D12DDI_VIEWPORT *vps = reinterpret_cast<const D3D12DDI_VIEWPORT *>(payload);
         st->num_vps = count;
         for (unsigned i = 0; i < count; ++i) {
            st->vps[i].scale[0] = vps[i].Width * 0.5f;
            st->vps[i].scale[1] = -vps[i].Height * 0.5f;
            st->vps[i].scale[2] = vps[i].MaxDepth - vps[i].MinDepth;
            st->vps[i].translate[0] = vps[i].TopLeftX + vps[i].Width * 0.5f;
            st->vps[i].translate[1] = vps[i].TopLeftY + vps[i].Height * 0.5f;
            st->vps[i].translate[2] = vps[i].MinDepth;
            st->vps[i].swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X;
            st->vps[i].swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y;
            st->vps[i].swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z;
            st->vps[i].swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W;
         }
         break;
      }
      case SGD12_CMD_RS_SCISSORS: {
         const unsigned count = MIN2((unsigned)hdr.aux, SGD12_MAX_VIEWPORTS);
         const D3D12DDI_RECT *rects = reinterpret_cast<const D3D12DDI_RECT *>(payload);
         st->num_scissors = count;
         for (unsigned i = 0; i < count; ++i) {
            st->scissors[i].minx = rects[i].left > 0 ? (unsigned)rects[i].left : 0u;
            st->scissors[i].miny = rects[i].top > 0 ? (unsigned)rects[i].top : 0u;
            st->scissors[i].maxx = rects[i].right > 0 ? (unsigned)rects[i].right : 0u;
            st->scissors[i].maxy = rects[i].bottom > 0 ? (unsigned)rects[i].bottom : 0u;
         }
         break;
      }
      case SGD12_CMD_OM_BLEND_FACTOR:
         memcpy(st->blend_color.color, payload, sizeof(st->blend_color.color));
         pipe->set_blend_color(pipe, &st->blend_color);
         break;
      case SGD12_CMD_OM_STENCIL_REF: {
         uint32_t v = 0;
         memcpy(&v, payload, sizeof(v));
         st->stencil_ref.ref_value[0] = (uint8_t)v;
         st->stencil_ref.ref_value[1] = (uint8_t)v;
         pipe->set_stencil_ref(pipe, st->stencil_ref);
         break;
      }
      case SGD12_CMD_OM_RENDER_TARGETS: {
         struct sgd12_rt_cmd c;
         memcpy(&c, payload, sizeof(c));
         st->fb.nr_cbufs = 0;
         uint32_t width = 0, height = 0;
         for (unsigned i = 0; i < PIPE_MAX_COLOR_BUFS; ++i) {
            struct sgd12_view *v = (i < c.count) ? c.rtvs[i] : NULL;
            struct pipe_resource *tex = (v && v->surface.texture) ? v->surface.texture : NULL;
            pipe_resource_reference(&st->fb.cbufs[i].texture, tex);
            if (tex) {
               st->fb.cbufs[i] = v->surface;
               st->fb.nr_cbufs = (uint8_t)(i + 1u);
               if (!width) {
                  width = u_minify(tex->width0, v->surface.level);
                  height = u_minify(tex->height0, v->surface.level);
               }
            } else {
               memset(&st->fb.cbufs[i], 0, sizeof(st->fb.cbufs[i]));
            }
         }
         struct pipe_resource *dtex = (c.has_dsv && c.dsv && c.dsv->surface.texture) ? c.dsv->surface.texture : NULL;
         pipe_resource_reference(&st->fb.zsbuf.texture, dtex);
         if (dtex) {
            st->fb.zsbuf = c.dsv->surface;
            if (!width) {
               width = u_minify(dtex->width0, c.dsv->surface.level);
               height = u_minify(dtex->height0, c.dsv->surface.level);
            }
         } else {
            memset(&st->fb.zsbuf, 0, sizeof(st->fb.zsbuf));
         }
         st->fb.width = width ? width : 1u;
         st->fb.height = height ? height : 1u;
         pipe->set_framebuffer_state(pipe, &st->fb);
         break;
      }
      case SGD12_CMD_CLEAR_RTV: {
         struct sgd12_clear_rtv_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (sgd12_predicated_out(st))
            break;
         if (!c.view || !c.view->surface.texture)
            break;
         union pipe_color_union col;
         memcpy(col.f, c.color, sizeof(c.color));
         const unsigned w = u_minify(c.view->surface.texture->width0, c.view->surface.level);
         const unsigned h = u_minify(c.view->surface.texture->height0, c.view->surface.level);
         if (!c.rect_count) {
            pipe->clear_render_target(pipe, &c.view->surface, &col, 0, 0, w, h, false);
         } else {
            const D3D12DDI_RECT *rects = reinterpret_cast<const D3D12DDI_RECT *>(payload + sizeof(c));
            for (uint32_t i = 0; i < c.rect_count; ++i) {
               const unsigned x0 = rects[i].left > 0 ? (unsigned)rects[i].left : 0u;
               const unsigned y0 = rects[i].top > 0 ? (unsigned)rects[i].top : 0u;
               const unsigned x1 = MIN2(rects[i].right > 0 ? (unsigned)rects[i].right : 0u, w);
               const unsigned y1 = MIN2(rects[i].bottom > 0 ? (unsigned)rects[i].bottom : 0u, h);
               if (x1 > x0 && y1 > y0)
                  pipe->clear_render_target(pipe, &c.view->surface, &col, x0, y0, x1 - x0, y1 - y0, false);
            }
         }
         break;
      }
      case SGD12_CMD_CLEAR_DSV: {
         struct sgd12_clear_dsv_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (sgd12_predicated_out(st))
            break;
         if (!c.view || !c.view->surface.texture)
            break;
         unsigned pflags = 0;
         if (c.flags & D3D12_CLEAR_FLAG_DEPTH) pflags |= PIPE_CLEAR_DEPTH;
         if (c.flags & D3D12_CLEAR_FLAG_STENCIL) pflags |= PIPE_CLEAR_STENCIL;
         if (!pflags)
            break;
         const unsigned w = u_minify(c.view->surface.texture->width0, c.view->surface.level);
         const unsigned h = u_minify(c.view->surface.texture->height0, c.view->surface.level);
         if (!c.rect_count) {
            pipe->clear_depth_stencil(pipe, &c.view->surface, pflags, c.depth, c.stencil, 0, 0, w, h, false);
         } else {
            const D3D12DDI_RECT *rects = reinterpret_cast<const D3D12DDI_RECT *>(payload + sizeof(c));
            for (uint32_t i = 0; i < c.rect_count; ++i) {
               const unsigned x0 = rects[i].left > 0 ? (unsigned)rects[i].left : 0u;
               const unsigned y0 = rects[i].top > 0 ? (unsigned)rects[i].top : 0u;
               const unsigned x1 = MIN2(rects[i].right > 0 ? (unsigned)rects[i].right : 0u, w);
               const unsigned y1 = MIN2(rects[i].bottom > 0 ? (unsigned)rects[i].bottom : 0u, h);
               if (x1 > x0 && y1 > y0)
                  pipe->clear_depth_stencil(pipe, &c.view->surface, pflags, c.depth, c.stencil,
                                            x0, y0, x1 - x0, y1 - y0, false);
            }
         }
         break;
      }
      case SGD12_CMD_CLEAR_UAV_UINT:
      case SGD12_CMD_CLEAR_UAV_FLOAT: {
         struct sgd12_clear_uav_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (sgd12_predicated_out(st))
            break;
         if (!c.view || !c.view->image.resource)
            break;
         if (c.view->image.resource->target == PIPE_BUFFER) {
            const unsigned bs = MAX2(util_format_get_blocksize(c.view->image.format), 4u);
            pipe->clear_buffer(pipe, c.view->image.resource, c.view->image.u.buf.offset,
                               c.view->image.u.buf.size, c.values, MIN2(bs, 16u));
         } else if (pipe->clear_texture) {
            struct pipe_box box = {};
            box.width = u_minify(c.view->image.resource->width0, c.view->image.u.tex.level);
            box.height = u_minify(c.view->image.resource->height0, c.view->image.u.tex.level);
            box.z = c.view->image.u.tex.first_layer;
            box.depth = c.view->image.u.tex.last_layer - c.view->image.u.tex.first_layer + 1;
            pipe->clear_texture(pipe, c.view->image.resource, c.view->image.u.tex.level, &box, c.values);
         }
         break;
      }
      case SGD12_CMD_DRAW: {
         struct sgd12_draw_cmd c;
         memcpy(&c, payload, sizeof(c));
         sgd12_do_draw(st, false, c.count, c.instances, c.start, 0, c.start_inst);
         break;
      }
      case SGD12_CMD_DRAW_INDEXED: {
         struct sgd12_draw_cmd c;
         memcpy(&c, payload, sizeof(c));
         sgd12_do_draw(st, true, c.count, c.instances, c.start, c.base_vertex, c.start_inst);
         break;
      }
      case SGD12_CMD_DISPATCH: {
         struct sgd12_dispatch_cmd c;
         memcpy(&c, payload, sizeof(c));
         sgd12_do_dispatch(st, c.x, c.y, c.z);
         break;
      }
      case SGD12_CMD_EXECUTE_INDIRECT: {
         struct sgd12_indirect_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (!c.sig || !c.arg_buf || !c.arg_buf->cpu)
            break;
         uint32_t count = c.max_count;
         if (c.cnt_buf && c.cnt_buf->cpu && c.cnt_off + sizeof(uint32_t) <= c.cnt_buf->size) {
            uint32_t actual = 0;
            memcpy(&actual, c.cnt_buf->cpu + c.cnt_off, sizeof(actual));
            count = MIN2(count, actual);
         }
         for (uint32_t i = 0; i < count; ++i) {
            uint64_t off = c.arg_off + (uint64_t)i * c.sig->stride;
            for (const D3D12DDI_INDIRECT_ARGUMENT_DESC &a : c.sig->arguments) {
               if (off >= c.arg_buf->size)
                  break;
               const uint8_t *p = c.arg_buf->cpu + off;
               switch (a.Type) {
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW: {
                  D3D12_DRAW_ARGUMENTS da;
                  memcpy(&da, p, sizeof(da));
                  sgd12_do_draw(st, false, da.VertexCountPerInstance, da.InstanceCount,
                                da.StartVertexLocation, 0, da.StartInstanceLocation);
                  off += sizeof(da);
                  break;
               }
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: {
                  D3D12_DRAW_INDEXED_ARGUMENTS da;
                  memcpy(&da, p, sizeof(da));
                  sgd12_do_draw(st, true, da.IndexCountPerInstance, da.InstanceCount,
                                da.StartIndexLocation, da.BaseVertexLocation, da.StartInstanceLocation);
                  off += sizeof(da);
                  break;
               }
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH: {
                  D3D12_DISPATCH_ARGUMENTS da;
                  memcpy(&da, p, sizeof(da));
                  sgd12_do_dispatch(st, da.ThreadGroupCountX, da.ThreadGroupCountY, da.ThreadGroupCountZ);
                  off += sizeof(da);
                  break;
               }
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                  if (a.VertexBuffer.Slot < SGD12_MAX_VERTEX_BUFFERS)
                     memcpy(&st->vbs[a.VertexBuffer.Slot], p, sizeof(D3D12DDI_VERTEX_BUFFER_VIEW));
                  off += sizeof(D3D12DDI_VERTEX_BUFFER_VIEW);
                  break;
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                  memcpy(&st->ib, p, sizeof(D3D12DDI_INDEX_BUFFER_VIEW));
                  off += sizeof(D3D12DDI_INDEX_BUFFER_VIEW);
                  break;
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                  if (a.Constant.RootParameterIndex < SGD12_MAX_ROOT_PARAMS &&
                      a.Constant.DestOffsetIn32BitValues < SGD12_MAX_ROOT_DWORDS) {
                     const unsigned n = MIN2(a.Constant.Num32BitValuesToSet,
                                             SGD12_MAX_ROOT_DWORDS - a.Constant.DestOffsetIn32BitValues);
                     memcpy(&st->root[0].constants[a.Constant.RootParameterIndex][a.Constant.DestOffsetIn32BitValues],
                            p, n * sizeof(uint32_t));
                     memcpy(&st->root[1].constants[a.Constant.RootParameterIndex][a.Constant.DestOffsetIn32BitValues],
                            p, n * sizeof(uint32_t));
                  }
                  off += (uint64_t)a.Constant.Num32BitValuesToSet * sizeof(uint32_t);
                  break;
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
               case D3D12DDI_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
                  uint64_t va = 0;
                  memcpy(&va, p, sizeof(va));
                  const unsigned idx = a.ConstantBufferView.RootParameterIndex;
                  if (idx < SGD12_MAX_ROOT_PARAMS) {
                     st->root[0].values[idx] = va;
                     st->root[1].values[idx] = va;
                  }
                  off += sizeof(va);
                  break;
               }
               default:
                  break;
               }
            }
         }
         break;
      }
      case SGD12_CMD_EXECUTE_BUNDLE:
         sgd12_execute_stream(st, payload, hdr.size);
         break;
      case SGD12_CMD_COPY_BUFFER: {
         struct sgd12_copy_buf_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (sgd12_predicated_out(st))
            break;
         if (c.dst && c.src && c.dst->cpu && c.src->cpu && c.bytes &&
             c.dst_off + c.bytes <= c.dst->size && c.src_off + c.bytes <= c.src->size) {
            memmove(c.dst->cpu + c.dst_off, c.src->cpu + c.src_off, (size_t)c.bytes);
         }
         break;
      }
      case SGD12_CMD_COPY_TEXTURE: {
         struct sgd12_copy_tex_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (sgd12_predicated_out(st))
            break;
         sgd12_do_copy_texture(st, &c);
         break;
      }
      case SGD12_CMD_COPY_RESOURCE: {
         struct sgd12_copy_res_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (sgd12_predicated_out(st))
            break;
         if (!c.dst || !c.src || !c.dst->pipe || !c.src->pipe)
            break;
         if (c.dst->type == D3D12DDI_RT_BUFFER && c.src->type == D3D12DDI_RT_BUFFER) {
            const uint64_t bytes = MIN2(c.dst->size, c.src->size);
            if (c.dst->cpu && c.src->cpu && bytes)
               memmove(c.dst->cpu, c.src->cpu, (size_t)bytes);
         } else {
            const unsigned mips = MIN2(c.dst->mip_levels, c.src->mip_levels);
            const unsigned layers = MIN2(c.dst->pipe->array_size, c.src->pipe->array_size);
            for (unsigned mip = 0; mip < mips; ++mip) {
               struct pipe_box box = {};
               box.width = u_minify(c.src->pipe->width0, mip);
               box.height = u_minify(c.src->pipe->height0, mip);
               box.depth = c.src->type == D3D12DDI_RT_TEXTURE3D ? u_minify(c.src->pipe->depth0, mip) : layers;
               pipe->resource_copy_region(pipe, c.dst->pipe, mip, 0, 0, 0, c.src->pipe, mip, &box);
            }
         }
         break;
      }
      case SGD12_CMD_RESOLVE: {
         struct sgd12_resolve_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (sgd12_predicated_out(st))
            break;
         if (!c.dst || !c.src || !c.dst->pipe || !c.src->pipe)
            break;
         const unsigned dst_mip = c.dst_sub % MAX2(c.dst->mip_levels, 1u);
         const unsigned dst_layer = c.dst_sub / MAX2(c.dst->mip_levels, 1u);
         const unsigned src_mip = c.src_sub % MAX2(c.src->mip_levels, 1u);
         const unsigned src_layer = c.src_sub / MAX2(c.src->mip_levels, 1u);
         struct pipe_blit_info blit = {};
         blit.dst.resource = c.dst->pipe;
         blit.dst.level = dst_mip;
         blit.dst.format = sgd12_format(c.format);
         if (blit.dst.format == PIPE_FORMAT_NONE)
            blit.dst.format = c.dst->pipe->format;
         blit.src.resource = c.src->pipe;
         blit.src.level = src_mip;
         blit.src.format = blit.dst.format;
         const unsigned sw = u_minify(c.src->pipe->width0, src_mip);
         const unsigned sh = u_minify(c.src->pipe->height0, src_mip);
         blit.src.box.x = c.has_rect ? c.rect.left : 0;
         blit.src.box.y = c.has_rect ? c.rect.top : 0;
         blit.src.box.z = (int)src_layer;
         blit.src.box.width = c.has_rect ? (c.rect.right - c.rect.left) : (int)sw;
         blit.src.box.height = c.has_rect ? (c.rect.bottom - c.rect.top) : (int)sh;
         blit.src.box.depth = 1;
         blit.dst.box.x = (int)c.dst_x;
         blit.dst.box.y = (int)c.dst_y;
         blit.dst.box.z = (int)dst_layer;
         blit.dst.box.width = blit.src.box.width;
         blit.dst.box.height = blit.src.box.height;
         blit.dst.box.depth = 1;
         blit.mask = PIPE_MASK_RGBA;
         blit.filter = PIPE_TEX_FILTER_NEAREST;
         pipe->blit(pipe, &blit);
         break;
      }
      case SGD12_CMD_BARRIER:
         if (pipe->memory_barrier)
            pipe->memory_barrier(pipe, PIPE_BARRIER_ALL);
         break;
      case SGD12_CMD_BEGIN_QUERY: {
         struct sgd12_query_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (c.heap && c.index < c.heap->count &&
             (c.type == D3D12DDI_QUERY_TYPE_OCCLUSION || c.type == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION)) {
            if (st->active_query)
               pipe->destroy_query(pipe, st->active_query);
            st->active_query = pipe->create_query(pipe, PIPE_QUERY_OCCLUSION_COUNTER, 0);
            st->active_query_heap = c.heap;
            st->active_query_index = c.index;
            if (st->active_query)
               pipe->begin_query(pipe, st->active_query);
         }
         break;
      }
      case SGD12_CMD_END_QUERY: {
         struct sgd12_query_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (!c.heap || c.index >= c.heap->count)
            break;
         if (c.type == D3D12DDI_QUERY_TYPE_TIMESTAMP) {
            LARGE_INTEGER qpc;
            QueryPerformanceCounter(&qpc);
            uint64_t ts = (uint64_t)qpc.QuadPart;
            memcpy(c.heap->results + (size_t)c.index * c.heap->element_size, &ts, sizeof(ts));
         } else if (st->active_query && st->active_query_heap == c.heap && st->active_query_index == c.index) {
            pipe->end_query(pipe, st->active_query);
            union pipe_query_result res = {};
            pipe->get_query_result(pipe, st->active_query, true, &res);
            uint64_t val = c.type == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION ? (res.u64 ? 1ull : 0ull) : res.u64;
            memcpy(c.heap->results + (size_t)c.index * c.heap->element_size, &val, sizeof(val));
            pipe->destroy_query(pipe, st->active_query);
            st->active_query = NULL;
         }
         break;
      }
      case SGD12_CMD_RESOLVE_QUERY: {
         struct sgd12_resolve_query_cmd c;
         memcpy(&c, payload, sizeof(c));
         if (c.heap && c.dst && c.dst->cpu && c.start < c.heap->count) {
            const uint32_t n = MIN2(c.count, c.heap->count - c.start);
            const size_t bytes = (size_t)n * c.heap->element_size;
            if (c.dst_offset + bytes <= c.dst->size)
               memcpy(c.dst->cpu + c.dst_offset, c.heap->results + (size_t)c.start * c.heap->element_size, bytes);
         }
         break;
      }
      case SGD12_CMD_SET_PREDICATION: {
         struct sgd12_pred_cmd c;
         memcpy(&c, payload, sizeof(c));
         st->pred_buf = c.buf;
         st->pred_offset = c.offset;
         st->pred_op = c.op;
         break;
      }
      case SGD12_CMD_WRITE_IMMEDIATE: {
         const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *params =
            reinterpret_cast<const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *>(payload);
         for (unsigned i = 0; i < hdr.aux; ++i) {
            uint64_t off = 0;
            struct sgd12_resource *res = sgd12_lookup_buffer(st->queue->device, params[i].Dst, &off);
            if (res && res->cpu && off + sizeof(uint32_t) <= res->size)
               memcpy(res->cpu + off, &params[i].Value, sizeof(uint32_t));
         }
         break;
      }
      default:
         break;
      }
   }
}

void
sgd12_execute_buffer(struct sgd12_queue *queue, const uint8_t *data, size_t size)
{
   struct sgd12_exec_state st;
   st.queue = queue;
   sgd12_execute_stream(&st, data, size);
   if (st.active_query)
      queue->pipe->destroy_query(queue->pipe, st.active_query);
   for (unsigned i = 0; i < PIPE_MAX_COLOR_BUFS; ++i)
      pipe_resource_reference(&st.fb.cbufs[i].texture, NULL);
   pipe_resource_reference(&st.fb.zsbuf.texture, NULL);
   struct pipe_framebuffer_state empty_fb = {};
   queue->pipe->set_framebuffer_state(queue->pipe, &empty_fb);
   queue->pipe->set_vertex_buffers(queue->pipe, 0, NULL);
   for (unsigned s = 0; s < SGD12_STAGES; ++s) {
      queue->pipe->set_sampler_views(queue->pipe, (mesa_shader_stage)s, 0, 0, SGD12_MAX_SRVS, NULL);
      queue->pipe->bind_sampler_states(queue->pipe, (mesa_shader_stage)s, 0, 0, NULL);
      if (queue->pipe->set_shader_images)
         queue->pipe->set_shader_images(queue->pipe, (mesa_shader_stage)s, 0, 0, PIPE_MAX_SHADER_IMAGES, NULL);
   }
}
