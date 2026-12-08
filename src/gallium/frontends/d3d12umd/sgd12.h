/*
 * PROJECT:     LiberNT Direct3D 12 software user-mode driver
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Objects of the Gallium D3D12 user-mode driver
 * COPYRIGHT:   Copyright 2026 Earzu Chan <contact@earzuchan.me>
 */

#ifndef SGD12_H
#define SGD12_H

#include "DriverIncludes.h"

#include <d3d12.h>
#include <d3d12umddi.h>

#include <assert.h>
#include <map>
#include <new>
#include <unordered_map>
#include <vector>

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"

#include "ShaderNIRCore.h"

#define SGD12_DESCRIPTOR_SIZE   64u
#define SGD12_MAX_ROOT_PARAMS   64u
#define SGD12_MAX_ROOT_DWORDS   64u
#define SGD12_MAX_VIEWPORTS     16u
#define SGD12_MAX_VERTEX_BUFFERS 32u
#define SGD12_MAX_RTS           8u
#define SGD12_MAX_CBS           14u
#define SGD12_MAX_SRVS          128u
#define SGD12_MAX_SAMPLERS      16u
#define SGD12_MAX_UAVS          64u
#define SGD12_STAGES            (MESA_SHADER_COMPUTE + 1)

struct sgd12_device;
struct sgd12_resource;

struct sgd12_adapter
{
   D3D12DDI_HRTADAPTER rt;
   const D3DDDI_ADAPTERCALLBACKS *callbacks;
};

struct sgd12_heap
{
   uint8_t *memory;
   uint64_t size;
   bool owned;
   D3DKMT_HANDLE allocation;
   HANDLE rt_resource;
   struct sgd12_resource *buffer;
};

enum sgd12_view_kind
{
   SGD12_VIEW_SRV,
   SGD12_VIEW_UAV,
   SGD12_VIEW_RTV,
   SGD12_VIEW_DSV,
};

struct sgd12_view
{
   enum sgd12_view_kind kind;
   struct sgd12_resource *resource;
   uint8_t key[96];
   unsigned key_size;
   struct pipe_sampler_view *sampler_view;
   struct pipe_image_view image;
   struct pipe_surface surface;
   struct sgd12_resource *counter;
   uint64_t counter_offset;
   bool read_only_depth;
   bool read_only_stencil;
   struct sgd12_view *next;
};

struct sgd12_resource
{
   struct sgd12_device *device;
   D3D12DDI_RESOURCE_TYPE type;
   uint64_t width;
   unsigned height;
   unsigned depth_or_array;
   unsigned mip_levels;
   DXGI_FORMAT format;
   unsigned samples;
   unsigned flags;
   D3D12DDI_TEXTURE_LAYOUT layout;
   struct sgd12_heap *heap;
   uint64_t offset;
   uint64_t size;
   uint8_t *cpu;
   struct pipe_resource *pipe;
   SRWLOCK view_lock;
   struct sgd12_view *views;
   bool mapped_va;
};

enum sgd12_descriptor_type
{
   SGD12_DESC_NONE,
   SGD12_DESC_CBV,
   SGD12_DESC_VIEW,
   SGD12_DESC_SAMPLER,
};

struct sgd12_sampler
{
   struct pipe_sampler_state state;
   void *cso;
};

struct sgd12_descriptor
{
   uint32_t type;
   uint32_t cbv_size;
   union {
      uint64_t cbv_va;
      struct sgd12_view *view;
      struct sgd12_sampler *sampler;
   };
};
static_assert(sizeof(struct sgd12_descriptor) <= SGD12_DESCRIPTOR_SIZE, "descriptor size");

struct sgd12_descriptor_heap
{
   D3D12DDI_DESCRIPTOR_HEAP_TYPE type;
   unsigned count;
   uint8_t *memory;
};

enum sgd12_binding_kind
{
   SGD12_BIND_CBV,
   SGD12_BIND_SRV,
   SGD12_BIND_UAV,
   SGD12_BIND_SAMPLER,
};

enum sgd12_binding_source
{
   SGD12_SOURCE_TABLE,
   SGD12_SOURCE_ROOT_CONSTANTS,
   SGD12_SOURCE_ROOT_DESCRIPTOR,
   SGD12_SOURCE_STATIC_SAMPLER,
   SGD12_SOURCE_NONE,
};

struct sgd12_binding
{
   enum sgd12_binding_kind kind;
   enum sgd12_binding_source source;
   unsigned slot;
   unsigned count;
   unsigned root_index;
   unsigned table_offset;
   unsigned counter;
   bool buffer;
};

struct sgd12_range
{
   D3D12DDI_DESCRIPTOR_RANGE_TYPE type;
   unsigned count;
   unsigned base_register;
   unsigned space;
   unsigned offset;
};

struct sgd12_root_param
{
   D3D12DDI_ROOT_PARAMETER_TYPE type;
   D3D12DDI_SHADER_VISIBILITY visibility;
   unsigned shader_register;
   unsigned space;
   unsigned constants;
   std::vector<struct sgd12_range> ranges;
};

struct sgd12_static_sampler
{
   unsigned shader_register;
   unsigned space;
   D3D12DDI_SHADER_VISIBILITY visibility;
   struct sgd12_sampler *sampler;
};

struct sgd12_root_signature
{
   std::vector<struct sgd12_root_param> params;
   std::vector<struct sgd12_static_sampler> static_samplers;
   unsigned flags;
};

struct sgd12_shader
{
   uint64_t id;
   mesa_shader_stage stage;
   nir_shader *nir;
   struct pipe_stream_output_info so_info;
   bool has_so;
   unsigned tess_output_prim;
   unsigned tess_partitioning;
   std::vector<struct sgd12_binding> bindings;
   unsigned counter_base;
   uint8_t vs_input_driver_loc[PIPE_MAX_ATTRIBS];
   unsigned num_vs_inputs;
   unsigned block[3];
   bool failed;
};

struct sgd12_blend_state { struct pipe_blend_state state; bool alpha_to_coverage; };
struct sgd12_depth_stencil_state { struct pipe_depth_stencil_alpha_state state; };
struct sgd12_rasterizer_state { struct pipe_rasterizer_state state; };

struct sgd12_element_layout
{
   std::vector<D3D12DDIARG_INPUT_ELEMENT_DESC> elements;
};

struct sgd12_pipeline_state
{
   struct sgd12_shader *shaders[SGD12_STAGES];
   struct sgd12_root_signature *root_signature;
   struct sgd12_blend_state *blend;
   struct sgd12_depth_stencil_state *depth_stencil;
   struct sgd12_rasterizer_state *rasterizer;
   struct sgd12_element_layout *layout;
   unsigned sample_mask;
   D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut;
   bool compute;
};

struct sgd12_command_signature
{
   unsigned stride;
   std::vector<D3D12DDI_INDIRECT_ARGUMENT_DESC> arguments;
};

struct sgd12_query_heap
{
   D3D12DDI_QUERY_HEAP_TYPE type;
   unsigned count;
   unsigned element_size;
   uint8_t *results;
};

struct sgd12_fence
{
   uint64_t base_address;
};

struct sgd12_command_pool
{
   unsigned flags;
};

struct sgd12_command_list
{
   struct sgd12_device *device;
   D3D12DDI_COMMAND_LIST_TYPE type;
   std::vector<uint8_t> commands;
   D3D12DDI_HRTCOMMANDLIST rt;
};

struct sgd12_submission
{
   uint64_t sequence;
   bool wait_admit;
   std::vector<std::vector<uint8_t>> buffers;
};

struct sgd12_queue_shader
{
   mesa_shader_stage stage;
   void *cso;
};

struct sgd12_queue
{
   struct sgd12_device *device;
   D3D12DDI_HRTCOMMANDQUEUE rt;
   HANDLE context;
   D3DKMT_HANDLE admit;
   D3DKMT_HANDLE done;
   HANDLE admit_event;
   HANDLE stop_event;
   uint64_t sequence;
   uint64_t completed_sequence;
   struct pipe_context *pipe;
   struct cso_context *cso;
   struct u_upload_mgr *upload;
   HANDLE thread;
   SRWLOCK submit_lock;
   SRWLOCK lock;
   CONDITION_VARIABLE wake;
   CONDITION_VARIABLE progress;
   std::vector<struct sgd12_submission *> pending;
   std::unordered_map<uint64_t, struct sgd12_queue_shader> shader_cache;
   std::vector<struct sgd12_queue_shader> retired_shaders;
   bool stopping;
};

struct sgd12_device
{
   D3D12DDI_HRTDEVICE rt;
   D3DDDI_DEVICECALLBACKS kt;
   D3D12DDI_CORELAYER_DEVICECALLBACKS_0062 core;
   struct pipe_screen *screen;
   struct pipe_context *aux;
   SRWLOCK aux_lock;
   SRWLOCK va_lock;
   std::map<uint64_t, struct sgd12_resource *> buffers;
   SRWLOCK sampler_lock;
   std::vector<struct sgd12_sampler *> samplers;
   SRWLOCK queue_lock;
   std::vector<struct sgd12_queue *> queues;
   volatile LONG64 next_shader_id;
};

static inline struct sgd12_device *sgd12_device_from(D3D12DDI_HDEVICE handle) { return static_cast<struct sgd12_device *>(handle.pDrvPrivate); }
static inline struct sgd12_resource *sgd12_resource_from(D3D12DDI_HRESOURCE handle) { return static_cast<struct sgd12_resource *>(handle.pDrvPrivate); }
static inline struct sgd12_descriptor *sgd12_descriptor_from(SIZE_T ptr) { return reinterpret_cast<struct sgd12_descriptor *>(ptr); }

/* Device */
extern "C" struct pipe_screen *sgd12_create_screen(void);
void sgd12_fill_device_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs);
void sgd12_fill_list_funcs(D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 *funcs);
void sgd12_fill_queue_funcs(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *funcs);
void sgd12_set_error(struct sgd12_device *device, HRESULT hr);

/* Resources and views */
void sgd12_fill_resource_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs);
struct sgd12_resource *sgd12_lookup_buffer(struct sgd12_device *device, uint64_t va, uint64_t *offset);
struct pipe_sampler_view *sgd12_buffer_sampler_view(struct sgd12_device *device, struct sgd12_resource *resource,
                                                    uint64_t offset, uint64_t size, enum pipe_format format);
struct sgd12_sampler *sgd12_intern_sampler(struct sgd12_device *device, const struct pipe_sampler_state *state);
void sgd12_sampler_state(const D3D12DDI_SAMPLER_DESC_0096 *desc, bool uint_border, struct pipe_sampler_state *state);
enum pipe_format sgd12_format(DXGI_FORMAT format);

/* Pipeline objects */
void sgd12_fill_pipeline_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs);
void *sgd12_queue_get_shader_cso(struct sgd12_queue *queue, struct sgd12_shader *shader);
void sgd12_queue_flush_retired_shaders(struct sgd12_queue *queue);
void sgd12_retire_shader(struct sgd12_device *device, uint64_t shader_id);

/* Command lists and queues */
void sgd12_fill_cmdlist_device_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs);
void sgd12_fill_queue_device_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs);
void sgd12_execute_buffer(struct sgd12_queue *queue, const uint8_t *data, size_t size);

#endif /* SGD12_H */
