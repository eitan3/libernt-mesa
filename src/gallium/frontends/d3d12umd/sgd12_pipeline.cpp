/*
 * PROJECT:     LiberNT Direct3D 12 software user-mode driver
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Root signatures, shaders, pipeline states, command signatures and query heaps
 * COPYRIGHT:   Copyright 2026 Earzu Chan <contact@earzuchan.me>
 */

#include "sgd12.h"
#include "Format.h"
#include "ShaderParse.h"

#include "compiler/nir/nir.h"
#include "util/ralloc.h"
#include "util/u_math.h"
#include "util/u_memory.h"

static bool
sgd12_stage_visible(D3D12DDI_SHADER_VISIBILITY visibility, mesa_shader_stage stage)
{
   switch (visibility) {
   case D3D12DDI_SHADER_VISIBILITY_ALL: return true;
   case D3D12DDI_SHADER_VISIBILITY_VERTEX: return stage == MESA_SHADER_VERTEX;
   case D3D12DDI_SHADER_VISIBILITY_HULL: return stage == MESA_SHADER_TESS_CTRL;
   case D3D12DDI_SHADER_VISIBILITY_DOMAIN: return stage == MESA_SHADER_TESS_EVAL;
   case D3D12DDI_SHADER_VISIBILITY_GEOMETRY: return stage == MESA_SHADER_GEOMETRY;
   case D3D12DDI_SHADER_VISIBILITY_PIXEL: return stage == MESA_SHADER_FRAGMENT;
   default: return false;
   }
}

static D3D12DDI_DESCRIPTOR_RANGE_TYPE
sgd12_range_type_for_vkd3d(enum vkd3d_shader_descriptor_type type)
{
   switch (type) {
   case VKD3D_SHADER_DESCRIPTOR_TYPE_CBV: return D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV;
   case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV: return D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV;
   case VKD3D_SHADER_DESCRIPTOR_TYPE_UAV: return D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV;
   case VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER: return D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER;
   default: return (D3D12DDI_DESCRIPTOR_RANGE_TYPE)~0u;
   }
}

static enum sgd12_binding_kind
sgd12_binding_kind_for_vkd3d(enum vkd3d_shader_descriptor_type type)
{
   switch (type) {
   case VKD3D_SHADER_DESCRIPTOR_TYPE_CBV: return SGD12_BIND_CBV;
   case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV: return SGD12_BIND_SRV;
   case VKD3D_SHADER_DESCRIPTOR_TYPE_UAV: return SGD12_BIND_UAV;
   default: return SGD12_BIND_SAMPLER;
   }
}

static struct sgd12_sampler *
sgd12_create_static_sampler(struct sgd12_device *device,
                            D3D12DDI_FILTER filter,
                            D3D12DDI_TEXTURE_ADDRESS_MODE u,
                            D3D12DDI_TEXTURE_ADDRESS_MODE v,
                            D3D12DDI_TEXTURE_ADDRESS_MODE w,
                            FLOAT lod_bias,
                            UINT max_anisotropy,
                            D3D12DDI_COMPARISON_FUNC comparison,
                            D3D12DDI_STATIC_BORDER_COLOR border_color,
                            FLOAT min_lod,
                            FLOAT max_lod)
{
   D3D12DDI_SAMPLER_DESC_0096 desc = {};
   desc.Filter = filter;
   desc.AddressU = u;
   desc.AddressV = v;
   desc.AddressW = w;
   desc.MipLODBias = lod_bias;
   desc.MaxAnisotropy = max_anisotropy;
   desc.ComparisonFunc = comparison;
   desc.MinLOD = min_lod;
   desc.MaxLOD = max_lod;
   switch (border_color) {
   case D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_BLACK:
      desc.FloatBorderColor[3] = 1.0f;
      break;
   case D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE:
      desc.FloatBorderColor[0] = 1.0f;
      desc.FloatBorderColor[1] = 1.0f;
      desc.FloatBorderColor[2] = 1.0f;
      desc.FloatBorderColor[3] = 1.0f;
      break;
   default:
      break;
   }
   struct pipe_sampler_state state;
   sgd12_sampler_state(&desc, false, &state);
   return sgd12_intern_sampler(device, &state);
}

static SIZE_T APIENTRY
sgd12_calc_root_signature_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_root_signature);
}

static HRESULT APIENTRY
sgd12_create_root_signature(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *args,
                            D3D12DDI_HROOTSIGNATURE rs_handle)
{
   struct sgd12_device *device = sgd12_device_from(handle);

   if (!args || !rs_handle.pDrvPrivate)
      return E_INVALIDARG;

   UINT num_params = 0;
   const D3D12DDI_ROOT_PARAMETER_0013 *params = NULL;
   UINT num_samplers = 0;
   const D3D12DDI_STATIC_SAMPLER *samplers_0013 = NULL;
   const D3D12DDI_STATIC_SAMPLER_0100 *samplers_0100 = NULL;
   D3D12DDI_ROOT_SIGNATURE_FLAGS flags = D3D12DDI_ROOT_SIGNATURE_FLAG_NONE;

   if (args->Version == D3D12DDI_ROOT_SIGNATURE_VERSION_1_1) {
      const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *args13 =
         reinterpret_cast<const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *>(args);
      if (!args13->pRootSignature_1_1)
         return E_INVALIDARG;
      num_params = args13->pRootSignature_1_1->NumParameters;
      params = args13->pRootSignature_1_1->pRootParameters;
      num_samplers = args13->pRootSignature_1_1->NumStaticSamplers;
      samplers_0013 = args13->pRootSignature_1_1->pStaticSamplers;
      flags = args13->pRootSignature_1_1->Flags;
   } else if (args->Version == D3D12DDI_ROOT_SIGNATURE_VERSION_1_2) {
      if (!args->pRootSignature_1_2)
         return E_INVALIDARG;
      num_params = args->pRootSignature_1_2->NumParameters;
      params = args->pRootSignature_1_2->pRootParameters;
      num_samplers = args->pRootSignature_1_2->NumStaticSamplers;
      samplers_0100 = args->pRootSignature_1_2->pStaticSamplers;
      flags = args->pRootSignature_1_2->Flags;
   } else {
      return E_INVALIDARG;
   }

   struct sgd12_root_signature *rs = new (rs_handle.pDrvPrivate) sgd12_root_signature();
   rs->flags = (unsigned)flags;
   rs->params.resize(num_params);
   for (UINT i = 0; i < num_params; ++i) {
      const D3D12DDI_ROOT_PARAMETER_0013 &src = params[i];
      struct sgd12_root_param &dst = rs->params[i];
      dst.type = src.ParameterType;
      dst.visibility = src.ShaderVisibility;
      dst.shader_register = 0;
      dst.space = 0;
      dst.constants = 0;
      switch (src.ParameterType) {
      case D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
         unsigned next_offset = 0;
         dst.ranges.reserve(src.DescriptorTable.NumDescriptorRanges);
         for (UINT j = 0; j < src.DescriptorTable.NumDescriptorRanges; ++j) {
            const D3D12DDI_DESCRIPTOR_RANGE_0013 &sr = src.DescriptorTable.pDescriptorRanges[j];
            struct sgd12_range r = {};
            r.type = sr.RangeType;
            r.count = sr.NumDescriptors;
            r.base_register = sr.BaseShaderRegister;
            r.space = sr.RegisterSpace;
            r.offset = sr.OffsetInDescriptorsFromTableStart == 0xffffffffu
                       ? next_offset : sr.OffsetInDescriptorsFromTableStart;
            if (sr.NumDescriptors != 0xffffffffu)
               next_offset = r.offset + sr.NumDescriptors;
            dst.ranges.push_back(r);
         }
         break;
      }
      case D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
         dst.shader_register = src.Constants.ShaderRegister;
         dst.space = src.Constants.RegisterSpace;
         dst.constants = src.Constants.Num32BitValues;
         break;
      case D3D12DDI_ROOT_PARAMETER_TYPE_CBV:
      case D3D12DDI_ROOT_PARAMETER_TYPE_SRV:
      case D3D12DDI_ROOT_PARAMETER_TYPE_UAV:
         dst.shader_register = src.Descriptor.ShaderRegister;
         dst.space = src.Descriptor.RegisterSpace;
         break;
      default:
         break;
      }
   }

   rs->static_samplers.reserve(num_samplers);
   for (UINT i = 0; i < num_samplers; ++i) {
      struct sgd12_static_sampler ss = {};
      if (samplers_0013) {
         const D3D12DDI_STATIC_SAMPLER &s = samplers_0013[i];
         ss.shader_register = s.ShaderRegister;
         ss.space = s.RegisterSpace;
         ss.visibility = s.ShaderVisibility;
         ss.sampler = sgd12_create_static_sampler(device, s.Filter, s.AddressU, s.AddressV, s.AddressW,
                                                  s.MipLODBias, s.MaxAnisotropy, s.ComparisonFunc,
                                                  s.BorderColor, s.MinLOD, s.MaxLOD);
      } else {
         const D3D12DDI_STATIC_SAMPLER_0100 &s = samplers_0100[i];
         ss.shader_register = s.ShaderRegister;
         ss.space = s.RegisterSpace;
         ss.visibility = s.ShaderVisibility;
         ss.sampler = sgd12_create_static_sampler(device, s.Filter, s.AddressU, s.AddressV, s.AddressW,
                                                  s.MipLODBias, s.MaxAnisotropy, s.ComparisonFunc,
                                                  s.BorderColor, s.MinLOD, s.MaxLOD);
      }
      rs->static_samplers.push_back(ss);
   }
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_root_signature(D3D12DDI_HDEVICE handle, D3D12DDI_HROOTSIGNATURE rs_handle)
{
   (void)handle;
   if (rs_handle.pDrvPrivate)
      static_cast<struct sgd12_root_signature *>(rs_handle.pDrvPrivate)->~sgd12_root_signature();
}

static bool
sgd12_resolve_root_binding(const struct sgd12_root_signature *rs, mesa_shader_stage stage,
                           enum vkd3d_shader_descriptor_type type, unsigned space, unsigned reg,
                           struct sgd12_binding *out)
{
   out->source = SGD12_SOURCE_NONE;
   out->root_index = 0;
   out->table_offset = 0;
   if (!rs)
      return false;

   if (type == VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER) {
      for (unsigned i = 0; i < rs->static_samplers.size(); ++i) {
         const struct sgd12_static_sampler &ss = rs->static_samplers[i];
         if (ss.space == space && ss.shader_register == reg && sgd12_stage_visible(ss.visibility, stage)) {
            out->source = SGD12_SOURCE_STATIC_SAMPLER;
            out->root_index = i;
            return true;
         }
      }
   }

   const D3D12DDI_DESCRIPTOR_RANGE_TYPE range_type = sgd12_range_type_for_vkd3d(type);
   for (unsigned i = 0; i < rs->params.size(); ++i) {
      const struct sgd12_root_param &p = rs->params[i];
      if (!sgd12_stage_visible(p.visibility, stage))
         continue;
      if (p.type == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
          type == VKD3D_SHADER_DESCRIPTOR_TYPE_CBV &&
          p.space == space && p.shader_register == reg) {
         out->source = SGD12_SOURCE_ROOT_CONSTANTS;
         out->root_index = i;
         return true;
      }
      if ((p.type == D3D12DDI_ROOT_PARAMETER_TYPE_CBV && type == VKD3D_SHADER_DESCRIPTOR_TYPE_CBV) ||
          (p.type == D3D12DDI_ROOT_PARAMETER_TYPE_SRV && type == VKD3D_SHADER_DESCRIPTOR_TYPE_SRV) ||
          (p.type == D3D12DDI_ROOT_PARAMETER_TYPE_UAV && type == VKD3D_SHADER_DESCRIPTOR_TYPE_UAV)) {
         if (p.space == space && p.shader_register == reg) {
            out->source = SGD12_SOURCE_ROOT_DESCRIPTOR;
            out->root_index = i;
            return true;
         }
      }
      if (p.type == D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
         for (const struct sgd12_range &r : p.ranges) {
            if (r.type != range_type || r.space != space)
               continue;
            if (reg < r.base_register)
               continue;
            const unsigned delta = reg - r.base_register;
            if (r.count == 0xffffffffu || delta < r.count) {
               out->source = SGD12_SOURCE_TABLE;
               out->root_index = i;
               out->table_offset = r.offset + delta;
               return true;
            }
         }
      }
   }
   return false;
}

static void
sgd12_convert_signatures(const D3D12DDIARG_SIGNATURE_ENTRY_0012 *src, UINT count,
                         std::vector<D3D10DDIARG_SIGNATURE_ENTRY> &dst)
{
   dst.resize(count);
   for (UINT i = 0; i < count; ++i) {
      dst[i].SystemValue = src[i].SystemValue;
      dst[i].Register = src[i].Register;
      dst[i].Mask = src[i].Mask;
   }
}

static void
sgd12_compile_shader(struct sgd12_device *device, mesa_shader_stage stage,
                     const D3D12DDIARG_CREATE_SHADER_0026 *args,
                     const struct pipe_stream_output_info *so_info,
                     D3D12DDI_HSHADER shader_handle)
{
   struct sgd12_shader *shader = new (shader_handle.pDrvPrivate) sgd12_shader();
   shader->id = (uint64_t)InterlockedIncrement64(&device->next_shader_id);
   shader->stage = stage;
   shader->failed = true;
   if (so_info) {
      shader->so_info = *so_info;
      shader->has_so = true;
   }
   if (!args || !args->pShaderCode)
      return;

   std::vector<D3D10DDIARG_SIGNATURE_ENTRY> in_sig, out_sig, patch_sig;
   if (stage == MESA_SHADER_TESS_CTRL || stage == MESA_SHADER_TESS_EVAL) {
      if (args->IOSignatures.Tessellation) {
         sgd12_convert_signatures(args->IOSignatures.Tessellation->pInputSignature,
                                  args->IOSignatures.Tessellation->NumInputSignatureEntries, in_sig);
         sgd12_convert_signatures(args->IOSignatures.Tessellation->pOutputSignature,
                                  args->IOSignatures.Tessellation->NumOutputSignatureEntries, out_sig);
         sgd12_convert_signatures(args->IOSignatures.Tessellation->pPatchConstantSignature,
                                  args->IOSignatures.Tessellation->NumPatchConstantSignatureEntries, patch_sig);
      }
   } else if (args->IOSignatures.Standard) {
      sgd12_convert_signatures(args->IOSignatures.Standard->pInputSignature,
                               args->IOSignatures.Standard->NumInputSignatureEntries, in_sig);
      sgd12_convert_signatures(args->IOSignatures.Standard->pOutputSignature,
                               args->IOSignatures.Standard->NumOutputSignatureEntries, out_sig);
   }

   struct vkd3d_shader_code dxbc = {};
   if (!ShaderNIRWrapDxbc(args->pShaderCode, stage,
                          in_sig.empty() ? NULL : in_sig.data(), (UINT)in_sig.size(),
                          out_sig.empty() ? NULL : out_sig.data(), (UINT)out_sig.size(),
                          patch_sig.empty() ? NULL : patch_sig.data(), (UINT)patch_sig.size(),
                          &dxbc)) {
      sgd12_set_error(device, E_INVALIDARG);
      return;
   }

   struct vkd3d_shader_scan_descriptor_info scan_desc = {};
   struct vkd3d_shader_scan_hull_shader_tessellation_info hs_tess = {};
   const enum vkd3d_shader_source_type source =
      ShaderNIRIsDxil(args->pShaderCode) ? VKD3D_SHADER_SOURCE_DXBC_DXIL : VKD3D_SHADER_SOURCE_DXBC_TPF;
   if (!ShaderNIRScan(&dxbc, source, stage, &scan_desc, &hs_tess)) {
      vkd3d_shader_free_shader_code(&dxbc);
      sgd12_set_error(device, E_INVALIDARG);
      return;
   }
   if (stage == MESA_SHADER_TESS_CTRL) {
      shader->tess_output_prim = hs_tess.output_primitive;
      shader->tess_partitioning = hs_tess.partitioning;
   }

   const struct sgd12_root_signature *rs =
      static_cast<const struct sgd12_root_signature *>(args->hRootSignature.pDrvPrivate);

   std::vector<struct vkd3d_shader_resource_binding> vk_bindings;
   std::vector<struct vkd3d_shader_uav_counter_binding> uav_counters;
   unsigned next_cbv = 0;
   unsigned next_srv = 0;
   unsigned next_sampler = 0;
   unsigned next_uav = 0;
   unsigned next_counter = 0;
   uint32_t samplers_mask = 0;
   uint64_t images_mask = 0;
   uint64_t image_buffers_mask = 0;
   uint64_t msaa_images_mask = 0;

   for (unsigned i = 0; i < scan_desc.descriptor_count; ++i) {
      const struct vkd3d_shader_descriptor_info &d = scan_desc.descriptors[i];
      const unsigned count = (d.count == ~0u || d.count == 0) ? 1u : d.count;

      struct vkd3d_shader_resource_binding vb = {};
      vb.type = d.type;
      vb.register_space = d.register_space;
      vb.register_index = d.register_index;
      vb.shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
      vb.flags = VKD3D_SHADER_BINDING_FLAG_BUFFER | VKD3D_SHADER_BINDING_FLAG_IMAGE;
      vb.binding.count = count;

      struct sgd12_binding sb = {};
      sb.kind = sgd12_binding_kind_for_vkd3d(d.type);
      sb.count = count;
      sb.buffer = (d.resource_type == VKD3D_SHADER_RESOURCE_BUFFER);
      sgd12_resolve_root_binding(rs, stage, d.type, d.register_space, d.register_index, &sb);

      switch (d.type) {
      case VKD3D_SHADER_DESCRIPTOR_TYPE_CBV:
         if (next_cbv + count > SGD12_MAX_CBS)
            continue;
         vb.binding.set = D3D10UMD_DESC_SET_CBV;
         vb.binding.binding = next_cbv;
         sb.slot = next_cbv;
         next_cbv += count;
         break;
      case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV:
         if (next_srv + count > SGD12_MAX_SRVS)
            continue;
         vb.binding.set = D3D10UMD_DESC_SET_SRV;
         vb.binding.binding = next_srv;
         sb.slot = next_srv;
         next_srv += count;
         break;
      case VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER:
         if (next_sampler + count > SGD12_MAX_SAMPLERS)
            continue;
         vb.binding.set = D3D10UMD_DESC_SET_SAMPLER;
         vb.binding.binding = next_sampler;
         sb.slot = next_sampler;
         for (unsigned k = 0; k < count && (next_sampler + k) < 32u; ++k)
            samplers_mask |= (1u << (next_sampler + k));
         next_sampler += count;
         break;
      case VKD3D_SHADER_DESCRIPTOR_TYPE_UAV:
         if (next_uav + count > SGD12_MAX_UAVS)
            continue;
         vb.binding.set = D3D10UMD_DESC_SET_UAV;
         vb.binding.binding = next_uav;
         sb.slot = next_uav;
         sb.counter = ~0u;
         for (unsigned k = 0; k < count; ++k) {
            const uint64_t bit = 1ull << (next_uav + k);
            images_mask |= bit;
            if (d.resource_type == VKD3D_SHADER_RESOURCE_BUFFER)
               image_buffers_mask |= bit;
            if (d.resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_2DMS ||
                d.resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY)
               msaa_images_mask |= bit;
         }
         if (d.flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_UAV_COUNTER) {
            struct vkd3d_shader_uav_counter_binding cb = {};
            cb.register_space = d.register_space;
            cb.register_index = d.register_index;
            cb.shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
            /* Counters follow the shader's UAV slots, in the order they are declared. */
            cb.binding.set = D3D10UMD_DESC_SET_UAV_COUNTER;
            cb.binding.binding = next_counter;
            cb.binding.count = count;
            uav_counters.push_back(cb);
            sb.counter = next_counter;
            next_counter += count;
         }
         next_uav += count;
         break;
      default:
         continue;
      }
      vk_bindings.push_back(vb);
      shader->bindings.push_back(sb);
   }
   vkd3d_shader_free_scan_descriptor_info(&scan_desc);

   shader->counter_base = next_uav;
   if (next_uav + next_counter > PIPE_MAX_SHADER_IMAGES) {
      /* TODO: more UAVs and counters than the driver's image slots */
      vkd3d_shader_free_shader_code(&dxbc);
      sgd12_set_error(device, E_INVALIDARG);
      return;
   }
   for (unsigned k = 0; k < next_counter; ++k) {
      const uint64_t cbit = 1ull << (next_uav + k);
      images_mask |= cbit;
      image_buffers_mask |= cbit;
   }

   struct vkd3d_shader_code spirv = {};
   const bool ok = ShaderNIRCompileSpirv(&dxbc, source, stage,
                                         vk_bindings.data(), (unsigned)vk_bindings.size(),
                                         uav_counters.data(), (unsigned)uav_counters.size(),
                                         NULL, 0, &spirv);
   vkd3d_shader_free_shader_code(&dxbc);
   if (!ok) {
      sgd12_set_error(device, E_INVALIDARG);
      return;
   }

   nir_shader *nir = ShaderNIRFromSpirv(device->screen, stage, &spirv,
                                        shader->vs_input_driver_loc, &shader->num_vs_inputs,
                                        shader->counter_base);
   vkd3d_shader_free_shader_code(&spirv);
   if (!nir) {
      sgd12_set_error(device, E_OUTOFMEMORY);
      return;
   }

   const unsigned num_ubos = next_cbv ? Shader_pipe_constant_buffer_index(next_cbv - 1) + 1u : 0u;
   ShaderNIRFinalize(device->screen, nir, next_srv, samplers_mask, images_mask,
                     image_buffers_mask, msaa_images_mask, num_ubos);
   if (stage == MESA_SHADER_COMPUTE) {
      shader->block[0] = MAX2(nir->info.workgroup_size[0], 1u);
      shader->block[1] = MAX2(nir->info.workgroup_size[1], 1u);
      shader->block[2] = MAX2(nir->info.workgroup_size[2], 1u);
   }

   shader->nir = nir;
   shader->failed = false;
}

static SIZE_T APIENTRY
sgd12_calc_shader_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_0026 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_shader);
}

static VOID APIENTRY
sgd12_create_vs(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_0026 *args, D3D12DDI_HSHADER shader)
{
   sgd12_compile_shader(sgd12_device_from(handle), MESA_SHADER_VERTEX, args, NULL, shader);
}

static VOID APIENTRY
sgd12_create_ps(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_0026 *args, D3D12DDI_HSHADER shader)
{
   sgd12_compile_shader(sgd12_device_from(handle), MESA_SHADER_FRAGMENT, args, NULL, shader);
}

static VOID APIENTRY
sgd12_create_gs(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_0026 *args, D3D12DDI_HSHADER shader)
{
   sgd12_compile_shader(sgd12_device_from(handle), MESA_SHADER_GEOMETRY, args, NULL, shader);
}

static VOID APIENTRY
sgd12_create_hs(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_0026 *args, D3D12DDI_HSHADER shader)
{
   sgd12_compile_shader(sgd12_device_from(handle), MESA_SHADER_TESS_CTRL, args, NULL, shader);
}

static VOID APIENTRY
sgd12_create_ds(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_0026 *args, D3D12DDI_HSHADER shader)
{
   sgd12_compile_shader(sgd12_device_from(handle), MESA_SHADER_TESS_EVAL, args, NULL, shader);
}

static VOID APIENTRY
sgd12_create_cs(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_0026 *args, D3D12DDI_HSHADER shader)
{
   sgd12_compile_shader(sgd12_device_from(handle), MESA_SHADER_COMPUTE, args, NULL, shader);
}

static SIZE_T APIENTRY
sgd12_calc_gs_so_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_shader);
}

static VOID APIENTRY
sgd12_create_gs_so(D3D12DDI_HDEVICE handle,
                   const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *args,
                   D3D12DDI_HSHADER shader_handle)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   struct pipe_stream_output_info so = {};

   if (args) {
      for (UINT i = 0; i < args->NumStrides && i < PIPE_MAX_SO_BUFFERS; ++i)
         so.stride[i] = args->BufferStridesInBytes[i] / 4u;
      unsigned offsets[PIPE_MAX_SO_BUFFERS] = {};
      for (UINT i = 0; i < args->NumEntries && so.num_outputs < PIPE_MAX_SO_OUTPUTS; ++i) {
         const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY &e = args->pOutputStreamDecl[i];
         if (e.OutputSlot >= PIPE_MAX_SO_BUFFERS)
            continue;
         unsigned start = 0;
         unsigned count = 0;
         for (unsigned c = 0; c < 4; ++c) {
            if (e.RegisterMask & (1u << c)) {
               if (!count)
                  start = c;
               ++count;
            }
         }
         if (e.RegisterIndex != ~0u && count) {
            struct pipe_stream_output &o = so.output[so.num_outputs++];
            o.register_index = e.RegisterIndex;
            o.start_component = start;
            o.num_components = count;
            o.output_buffer = e.OutputSlot;
            o.dst_offset = offsets[e.OutputSlot];
            o.stream = e.Stream;
         }
         offsets[e.OutputSlot] += count;
      }
   }
   sgd12_compile_shader(device, MESA_SHADER_GEOMETRY, args ? &args->CreateShader : NULL, &so, shader_handle);
}

static void
sgd12_delete_pipe_shader(struct pipe_context *pipe, const struct sgd12_queue_shader &entry)
{
   if (!entry.cso)
      return;
   switch (entry.stage) {
   case MESA_SHADER_VERTEX: pipe->delete_vs_state(pipe, entry.cso); break;
   case MESA_SHADER_FRAGMENT: pipe->delete_fs_state(pipe, entry.cso); break;
   case MESA_SHADER_GEOMETRY: pipe->delete_gs_state(pipe, entry.cso); break;
   case MESA_SHADER_TESS_CTRL: if (pipe->delete_tcs_state) pipe->delete_tcs_state(pipe, entry.cso); break;
   case MESA_SHADER_TESS_EVAL: if (pipe->delete_tes_state) pipe->delete_tes_state(pipe, entry.cso); break;
   case MESA_SHADER_COMPUTE: if (pipe->delete_compute_state) pipe->delete_compute_state(pipe, entry.cso); break;
   default: break;
   }
}

void
sgd12_queue_flush_retired_shaders(struct sgd12_queue *queue)
{
   std::vector<struct sgd12_queue_shader> retired;

   AcquireSRWLockExclusive(&queue->lock);
   retired.swap(queue->retired_shaders);
   ReleaseSRWLockExclusive(&queue->lock);

   for (const struct sgd12_queue_shader &entry : retired)
      sgd12_delete_pipe_shader(queue->pipe, entry);
}

void
sgd12_retire_shader(struct sgd12_device *device, uint64_t shader_id)
{
   AcquireSRWLockShared(&device->queue_lock);
   for (struct sgd12_queue *q : device->queues) {
      AcquireSRWLockExclusive(&q->lock);
      auto it = q->shader_cache.find(shader_id);
      if (it != q->shader_cache.end()) {
         q->retired_shaders.push_back(it->second);
         q->shader_cache.erase(it);
      }
      ReleaseSRWLockExclusive(&q->lock);
   }
   ReleaseSRWLockShared(&device->queue_lock);
}

void *
sgd12_queue_get_shader_cso(struct sgd12_queue *queue, struct sgd12_shader *shader)
{
   if (!shader || shader->failed || !shader->nir)
      return NULL;

   AcquireSRWLockExclusive(&queue->lock);
   auto it = queue->shader_cache.find(shader->id);
   if (it != queue->shader_cache.end()) {
      void *cso = it->second.cso;
      ReleaseSRWLockExclusive(&queue->lock);
      return cso;
   }
   ReleaseSRWLockExclusive(&queue->lock);

   nir_shader *cloned = nir_shader_clone(NULL, shader->nir);
   if (!cloned)
      return NULL;

   void *cso = NULL;
   if (shader->stage == MESA_SHADER_COMPUTE) {
      struct pipe_compute_state cs = {};
      cs.ir_type = PIPE_SHADER_IR_NIR;
      cs.prog = cloned;
      cs.static_shared_mem = cloned->info.shared_size;
      if (queue->pipe->create_compute_state)
         cso = queue->pipe->create_compute_state(queue->pipe, &cs);
      else
         ralloc_free(cloned);
   } else {
      struct pipe_shader_state state = {};
      state.type = PIPE_SHADER_IR_NIR;
      state.ir.nir = cloned;
      if (shader->has_so)
         state.stream_output = shader->so_info;
      switch (shader->stage) {
      case MESA_SHADER_VERTEX: cso = queue->pipe->create_vs_state(queue->pipe, &state); break;
      case MESA_SHADER_FRAGMENT: cso = queue->pipe->create_fs_state(queue->pipe, &state); break;
      case MESA_SHADER_GEOMETRY: cso = queue->pipe->create_gs_state(queue->pipe, &state); break;
      case MESA_SHADER_TESS_CTRL:
         cso = queue->pipe->create_tcs_state ? queue->pipe->create_tcs_state(queue->pipe, &state) : NULL;
         break;
      case MESA_SHADER_TESS_EVAL:
         cso = queue->pipe->create_tes_state ? queue->pipe->create_tes_state(queue->pipe, &state) : NULL;
         break;
      default:
         break;
      }
      if (!cso)
         ralloc_free(cloned);
   }

   if (cso) {
      AcquireSRWLockExclusive(&queue->lock);
      queue->shader_cache[shader->id] = { shader->stage, cso };
      ReleaseSRWLockExclusive(&queue->lock);
   }
   return cso;
}

static VOID APIENTRY
sgd12_destroy_shader(D3D12DDI_HDEVICE handle, D3D12DDI_HSHADER shader_handle)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   if (!shader_handle.pDrvPrivate)
      return;
   struct sgd12_shader *shader = static_cast<struct sgd12_shader *>(shader_handle.pDrvPrivate);
   if (shader->id)
      sgd12_retire_shader(device, shader->id);
   if (shader->nir) {
      ralloc_free(shader->nir);
      shader->nir = NULL;
   }
   shader->~sgd12_shader();
}

/* Fixed-function pipeline state objects */

static unsigned
sgd12_blend_factor(D3D12DDI_BLEND blend)
{
   switch (blend) {
   case D3D12DDI_BLEND_ZERO: return PIPE_BLENDFACTOR_ZERO;
   case D3D12DDI_BLEND_ONE: return PIPE_BLENDFACTOR_ONE;
   case D3D12DDI_BLEND_SRC_COLOR: return PIPE_BLENDFACTOR_SRC_COLOR;
   case D3D12DDI_BLEND_INV_SRC_COLOR: return PIPE_BLENDFACTOR_INV_SRC_COLOR;
   case D3D12DDI_BLEND_SRC_ALPHA: return PIPE_BLENDFACTOR_SRC_ALPHA;
   case D3D12DDI_BLEND_INV_SRC_ALPHA: return PIPE_BLENDFACTOR_INV_SRC_ALPHA;
   case D3D12DDI_BLEND_DEST_ALPHA: return PIPE_BLENDFACTOR_DST_ALPHA;
   case D3D12DDI_BLEND_INV_DEST_ALPHA: return PIPE_BLENDFACTOR_INV_DST_ALPHA;
   case D3D12DDI_BLEND_DEST_COLOR: return PIPE_BLENDFACTOR_DST_COLOR;
   case D3D12DDI_BLEND_INV_DEST_COLOR: return PIPE_BLENDFACTOR_INV_DST_COLOR;
   case D3D12DDI_BLEND_SRC_ALPHASAT: return PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE;
   case D3D12DDI_BLEND_BLEND_FACTOR: return PIPE_BLENDFACTOR_CONST_COLOR;
   case D3D12DDI_BLEND_INVBLEND_FACTOR: return PIPE_BLENDFACTOR_INV_CONST_COLOR;
   case D3D12DDI_BLEND_SRC1_COLOR: return PIPE_BLENDFACTOR_SRC1_COLOR;
   case D3D12DDI_BLEND_INV_SRC1_COLOR: return PIPE_BLENDFACTOR_INV_SRC1_COLOR;
   case D3D12DDI_BLEND_SRC1_ALPHA: return PIPE_BLENDFACTOR_SRC1_ALPHA;
   case D3D12DDI_BLEND_INV_SRC1_ALPHA: return PIPE_BLENDFACTOR_INV_SRC1_ALPHA;
   default: return PIPE_BLENDFACTOR_ONE;
   }
}

static unsigned
sgd12_blend_alpha_factor(D3D12DDI_BLEND blend)
{
   switch (blend) {
   case D3D12DDI_BLEND_BLEND_FACTOR: return PIPE_BLENDFACTOR_CONST_ALPHA;
   case D3D12DDI_BLEND_INVBLEND_FACTOR: return PIPE_BLENDFACTOR_INV_CONST_ALPHA;
   default: return sgd12_blend_factor(blend);
   }
}

static unsigned
sgd12_blend_op(D3D12DDI_BLEND_OP op)
{
   switch (op) {
   case D3D12DDI_BLEND_OP_SUBTRACT: return PIPE_BLEND_SUBTRACT;
   case D3D12DDI_BLEND_OP_REV_SUBTRACT: return PIPE_BLEND_REVERSE_SUBTRACT;
   case D3D12DDI_BLEND_OP_MIN: return PIPE_BLEND_MIN;
   case D3D12DDI_BLEND_OP_MAX: return PIPE_BLEND_MAX;
   default: return PIPE_BLEND_ADD;
   }
}

static unsigned
sgd12_logic_op(D3D12DDI_LOGIC_OP op)
{
   switch (op) {
   case D3D12DDI_LOGIC_OP_CLEAR: return PIPE_LOGICOP_CLEAR;
   case D3D12DDI_LOGIC_OP_SET: return PIPE_LOGICOP_SET;
   case D3D12DDI_LOGIC_OP_COPY: return PIPE_LOGICOP_COPY;
   case D3D12DDI_LOGIC_OP_COPY_INVERTED: return PIPE_LOGICOP_COPY_INVERTED;
   case D3D12DDI_LOGIC_OP_NOOP: return PIPE_LOGICOP_NOOP;
   case D3D12DDI_LOGIC_OP_INVERT: return PIPE_LOGICOP_INVERT;
   case D3D12DDI_LOGIC_OP_AND: return PIPE_LOGICOP_AND;
   case D3D12DDI_LOGIC_OP_NAND: return PIPE_LOGICOP_NAND;
   case D3D12DDI_LOGIC_OP_OR: return PIPE_LOGICOP_OR;
   case D3D12DDI_LOGIC_OP_NOR: return PIPE_LOGICOP_NOR;
   case D3D12DDI_LOGIC_OP_XOR: return PIPE_LOGICOP_XOR;
   case D3D12DDI_LOGIC_OP_EQUIV: return PIPE_LOGICOP_EQUIV;
   case D3D12DDI_LOGIC_OP_AND_REVERSE: return PIPE_LOGICOP_AND_REVERSE;
   case D3D12DDI_LOGIC_OP_AND_INVERTED: return PIPE_LOGICOP_AND_INVERTED;
   case D3D12DDI_LOGIC_OP_OR_REVERSE: return PIPE_LOGICOP_OR_REVERSE;
   case D3D12DDI_LOGIC_OP_OR_INVERTED: return PIPE_LOGICOP_OR_INVERTED;
   default: return PIPE_LOGICOP_NOOP;
   }
}

static SIZE_T APIENTRY
sgd12_calc_blend_size(D3D12DDI_HDEVICE handle, const D3D12DDI_BLEND_DESC_0010 *desc)
{
   (void)handle;
   (void)desc;
   return sizeof(struct sgd12_blend_state);
}

static VOID APIENTRY
sgd12_create_blend(D3D12DDI_HDEVICE handle, const D3D12DDI_BLEND_DESC_0010 *desc, D3D12DDI_HBLENDSTATE out)
{
   (void)handle;
   struct sgd12_blend_state *bs = new (out.pDrvPrivate) sgd12_blend_state();
   memset(&bs->state, 0, sizeof(bs->state));
   if (!desc)
      return;
   bs->alpha_to_coverage = desc->AlphaToCoverageEnable != FALSE;
   bs->state.alpha_to_coverage = desc->AlphaToCoverageEnable ? 1 : 0;
   bs->state.independent_blend_enable = desc->IndependentBlendEnable ? 1 : 0;
   bs->state.max_rt = PIPE_MAX_COLOR_BUFS - 1;
   if (desc->RenderTarget[0].LogicOpEnable) {
      bs->state.logicop_enable = 1;
      bs->state.logicop_func = sgd12_logic_op(desc->RenderTarget[0].LogicOp);
   }
   for (unsigned i = 0; i < SGD12_MAX_RTS; ++i) {
      const D3D12DDI_RENDER_TARGET_BLEND_DESC &src = desc->RenderTarget[desc->IndependentBlendEnable ? i : 0];
      struct pipe_rt_blend_state &rt = bs->state.rt[i];
      rt.blend_enable = src.BlendEnable ? 1 : 0;
      rt.rgb_func = sgd12_blend_op(src.BlendOp);
      rt.rgb_src_factor = sgd12_blend_factor(src.SrcBlend);
      rt.rgb_dst_factor = sgd12_blend_factor(src.DestBlend);
      rt.alpha_func = sgd12_blend_op(src.BlendOpAlpha);
      rt.alpha_src_factor = sgd12_blend_alpha_factor(src.SrcBlendAlpha);
      rt.alpha_dst_factor = sgd12_blend_alpha_factor(src.DestBlendAlpha);
      rt.colormask = src.RenderTargetWriteMask & 0xfu;
   }
}

static VOID APIENTRY
sgd12_destroy_blend(D3D12DDI_HDEVICE handle, D3D12DDI_HBLENDSTATE state)
{
   (void)handle;
   if (state.pDrvPrivate)
      static_cast<struct sgd12_blend_state *>(state.pDrvPrivate)->~sgd12_blend_state();
}

static unsigned
sgd12_compare_func(D3D12DDI_COMPARISON_FUNC func)
{
   switch (func) {
   case D3D12DDI_COMPARISON_FUNC_NEVER: return PIPE_FUNC_NEVER;
   case D3D12DDI_COMPARISON_FUNC_LESS: return PIPE_FUNC_LESS;
   case D3D12DDI_COMPARISON_FUNC_EQUAL: return PIPE_FUNC_EQUAL;
   case D3D12DDI_COMPARISON_FUNC_LESS_EQUAL: return PIPE_FUNC_LEQUAL;
   case D3D12DDI_COMPARISON_FUNC_GREATER: return PIPE_FUNC_GREATER;
   case D3D12DDI_COMPARISON_FUNC_NOT_EQUAL: return PIPE_FUNC_NOTEQUAL;
   case D3D12DDI_COMPARISON_FUNC_GREATER_EQUAL: return PIPE_FUNC_GEQUAL;
   default: return PIPE_FUNC_ALWAYS;
   }
}

static unsigned
sgd12_stencil_op(D3D12DDI_STENCIL_OP op)
{
   switch (op) {
   case D3D12DDI_STENCIL_OP_ZERO: return PIPE_STENCIL_OP_ZERO;
   case D3D12DDI_STENCIL_OP_REPLACE: return PIPE_STENCIL_OP_REPLACE;
   case D3D12DDI_STENCIL_OP_INCR_SAT: return PIPE_STENCIL_OP_INCR;
   case D3D12DDI_STENCIL_OP_DECR_SAT: return PIPE_STENCIL_OP_DECR;
   case D3D12DDI_STENCIL_OP_INVERT: return PIPE_STENCIL_OP_INVERT;
   case D3D12DDI_STENCIL_OP_INCR: return PIPE_STENCIL_OP_INCR_WRAP;
   case D3D12DDI_STENCIL_OP_DECR: return PIPE_STENCIL_OP_DECR_WRAP;
   default: return PIPE_STENCIL_OP_KEEP;
   }
}

static SIZE_T APIENTRY
sgd12_calc_ds_size(D3D12DDI_HDEVICE handle, const D3D12DDI_DEPTH_STENCIL_DESC_0095 *desc)
{
   (void)handle;
   (void)desc;
   return sizeof(struct sgd12_depth_stencil_state);
}

static VOID APIENTRY
sgd12_create_ds(D3D12DDI_HDEVICE handle, const D3D12DDI_DEPTH_STENCIL_DESC_0095 *desc,
                D3D12DDI_HDEPTHSTENCILSTATE out)
{
   (void)handle;
   struct sgd12_depth_stencil_state *ds = new (out.pDrvPrivate) sgd12_depth_stencil_state();
   memset(&ds->state, 0, sizeof(ds->state));
   if (!desc)
      return;
   ds->state.depth_enabled = desc->DepthEnable ? 1 : 0;
   ds->state.depth_writemask = desc->DepthWriteMask != D3D12DDI_DEPTH_WRITE_MASK_ZERO ? 1 : 0;
   ds->state.depth_func = sgd12_compare_func(desc->DepthFunc);
   ds->state.depth_bounds_test = desc->DepthBoundsTestEnable ? 1 : 0;
   if (desc->StencilEnable) {
      ds->state.stencil[0].enabled = desc->FrontEnable ? 1 : 0;
      ds->state.stencil[0].func = sgd12_compare_func(desc->FrontFace.StencilFunc);
      ds->state.stencil[0].fail_op = sgd12_stencil_op(desc->FrontFace.StencilFailOp);
      ds->state.stencil[0].zfail_op = sgd12_stencil_op(desc->FrontFace.StencilDepthFailOp);
      ds->state.stencil[0].zpass_op = sgd12_stencil_op(desc->FrontFace.StencilPassOp);
      ds->state.stencil[0].valuemask = desc->FrontFaceStencilReadMask;
      ds->state.stencil[0].writemask = desc->FrontFaceStencilWriteMask;

      ds->state.stencil[1].enabled = desc->BackEnable ? 1 : 0;
      ds->state.stencil[1].func = sgd12_compare_func(desc->BackFace.StencilFunc);
      ds->state.stencil[1].fail_op = sgd12_stencil_op(desc->BackFace.StencilFailOp);
      ds->state.stencil[1].zfail_op = sgd12_stencil_op(desc->BackFace.StencilDepthFailOp);
      ds->state.stencil[1].zpass_op = sgd12_stencil_op(desc->BackFace.StencilPassOp);
      ds->state.stencil[1].valuemask = desc->BackFaceStencilReadMask;
      ds->state.stencil[1].writemask = desc->BackFaceStencilWriteMask;
   }
}

static VOID APIENTRY
sgd12_destroy_ds(D3D12DDI_HDEVICE handle, D3D12DDI_HDEPTHSTENCILSTATE state)
{
   (void)handle;
   if (state.pDrvPrivate)
      static_cast<struct sgd12_depth_stencil_state *>(state.pDrvPrivate)->~sgd12_depth_stencil_state();
}

static SIZE_T APIENTRY
sgd12_calc_rast_size(D3D12DDI_HDEVICE handle, const D3D12DDI_RASTERIZER_DESC_0102 *desc)
{
   (void)handle;
   (void)desc;
   return sizeof(struct sgd12_rasterizer_state);
}

static VOID APIENTRY
sgd12_create_rast(D3D12DDI_HDEVICE handle, const D3D12DDI_RASTERIZER_DESC_0102 *raw_desc,
                  D3D12DDI_HRASTERIZERSTATE out)
{
   /* Native12 converts to D3D12DDI_RASTERIZER_DESC_0010 for DDI build 0082. */
   const D3D12DDI_RASTERIZER_DESC_0010 *desc =
      reinterpret_cast<const D3D12DDI_RASTERIZER_DESC_0010 *>(raw_desc);
   (void)handle;
   struct sgd12_rasterizer_state *rs = new (out.pDrvPrivate) sgd12_rasterizer_state();
   memset(&rs->state, 0, sizeof(rs->state));
   rs->state.half_pixel_center = 1;
   rs->state.bottom_edge_rule = 0;
   rs->state.clip_halfz = 1;
   rs->state.flatshade_first = 1;
   rs->state.scissor = 1;
   rs->state.line_width = 1.0f;
   rs->state.point_size = 1.0f;
   rs->state.point_quad_rasterization = 1;
   if (!desc)
      return;
   const unsigned fill = desc->FillMode == D3D12DDI_FILL_MODE_WIREFRAME ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
   rs->state.fill_front = fill;
   rs->state.fill_back = fill;
   switch (desc->CullMode) {
   case D3D12DDI_CULL_MODE_FRONT: rs->state.cull_face = PIPE_FACE_FRONT; break;
   case D3D12DDI_CULL_MODE_BACK: rs->state.cull_face = PIPE_FACE_BACK; break;
   default: rs->state.cull_face = PIPE_FACE_NONE; break;
   }
   rs->state.front_ccw = desc->FrontCounterClockwise ? 1 : 0;
   rs->state.depth_clip_near = desc->DepthClipEnable ? 1 : 0;
   rs->state.depth_clip_far = desc->DepthClipEnable ? 1 : 0;
   rs->state.offset_tri = (desc->DepthBias != 0 || desc->SlopeScaledDepthBias != 0.0f) ? 1 : 0;
   rs->state.offset_units = (float)desc->DepthBias;
   rs->state.offset_scale = desc->SlopeScaledDepthBias;
   rs->state.offset_clamp = desc->DepthBiasClamp;
   rs->state.multisample = desc->MultisampleEnable ? 1 : 0;
   rs->state.line_smooth = desc->AntialiasedLineEnable ? 1 : 0;
}

static VOID APIENTRY
sgd12_destroy_rast(D3D12DDI_HDEVICE handle, D3D12DDI_HRASTERIZERSTATE state)
{
   (void)handle;
   if (state.pDrvPrivate)
      static_cast<struct sgd12_rasterizer_state *>(state.pDrvPrivate)->~sgd12_rasterizer_state();
}

static SIZE_T APIENTRY
sgd12_calc_layout_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_element_layout);
}

static VOID APIENTRY
sgd12_create_layout(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *args,
                    D3D12DDI_HELEMENTLAYOUT out)
{
   (void)handle;
   struct sgd12_element_layout *layout = new (out.pDrvPrivate) sgd12_element_layout();
   if (args && args->pVertexElements && args->NumElements)
      layout->elements.assign(args->pVertexElements, args->pVertexElements + args->NumElements);
}

static VOID APIENTRY
sgd12_destroy_layout(D3D12DDI_HDEVICE handle, D3D12DDI_HELEMENTLAYOUT layout)
{
   (void)handle;
   if (layout.pDrvPrivate)
      static_cast<struct sgd12_element_layout *>(layout.pDrvPrivate)->~sgd12_element_layout();
}

static SIZE_T APIENTRY
sgd12_calc_pso_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_pipeline_state);
}

static HRESULT APIENTRY
sgd12_create_pso(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *args,
                 D3D12DDI_HPIPELINESTATE out, D3D12DDI_HRTPIPELINESTATE rt)
{
   (void)handle;
   (void)rt;
   if (!args || !out.pDrvPrivate)
      return E_INVALIDARG;

   struct sgd12_pipeline_state *pso = new (out.pDrvPrivate) sgd12_pipeline_state();
   pso->shaders[MESA_SHADER_VERTEX] = static_cast<struct sgd12_shader *>(args->hVertexShader.pDrvPrivate);
   pso->shaders[MESA_SHADER_FRAGMENT] = static_cast<struct sgd12_shader *>(args->hPixelShader.pDrvPrivate);
   pso->shaders[MESA_SHADER_GEOMETRY] = static_cast<struct sgd12_shader *>(args->hGeometryShader.pDrvPrivate);
   pso->shaders[MESA_SHADER_TESS_CTRL] = static_cast<struct sgd12_shader *>(args->hHullShader.pDrvPrivate);
   pso->shaders[MESA_SHADER_TESS_EVAL] = static_cast<struct sgd12_shader *>(args->hDomainShader.pDrvPrivate);
   pso->shaders[MESA_SHADER_COMPUTE] = static_cast<struct sgd12_shader *>(args->hComputeShader.pDrvPrivate);
   for (unsigned i = 0; i < SGD12_STAGES; ++i) {
      if (pso->shaders[i] && pso->shaders[i]->failed) {
         pso->~sgd12_pipeline_state();
         return E_INVALIDARG;
      }
   }
   pso->root_signature = static_cast<struct sgd12_root_signature *>(args->hRootSignature.pDrvPrivate);
   pso->blend = static_cast<struct sgd12_blend_state *>(args->hBlendState.pDrvPrivate);
   pso->depth_stencil = static_cast<struct sgd12_depth_stencil_state *>(args->hDepthStencilState.pDrvPrivate);
   pso->rasterizer = static_cast<struct sgd12_rasterizer_state *>(args->hRasterizerState.pDrvPrivate);
   pso->layout = static_cast<struct sgd12_element_layout *>(args->hElementLayout.pDrvPrivate);
   pso->sample_mask = args->SampleMask ? args->SampleMask : ~0u;
   pso->strip_cut = args->IBStripCutValue;
   pso->compute = pso->shaders[MESA_SHADER_COMPUTE] != NULL;
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_pso(D3D12DDI_HDEVICE handle, D3D12DDI_HPIPELINESTATE state)
{
   (void)handle;
   if (state.pDrvPrivate)
      static_cast<struct sgd12_pipeline_state *>(state.pDrvPrivate)->~sgd12_pipeline_state();
}

static SIZE_T APIENTRY
sgd12_calc_cmdsig_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_command_signature);
}

static HRESULT APIENTRY
sgd12_create_cmdsig(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *args,
                    D3D12DDI_HCOMMANDSIGNATURE out)
{
   (void)handle;
   if (!args || !out.pDrvPrivate)
      return E_INVALIDARG;
   struct sgd12_command_signature *sig = new (out.pDrvPrivate) sgd12_command_signature();
   sig->stride = args->ByteStride;
   if (args->pArgumentDescs && args->NumArgumentDescs)
      sig->arguments.assign(args->pArgumentDescs, args->pArgumentDescs + args->NumArgumentDescs);
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_cmdsig(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDSIGNATURE sig)
{
   (void)handle;
   if (sig.pDrvPrivate)
      static_cast<struct sgd12_command_signature *>(sig.pDrvPrivate)->~sgd12_command_signature();
}

static SIZE_T APIENTRY
sgd12_calc_query_heap_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_query_heap);
}

static HRESULT APIENTRY
sgd12_create_query_heap(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *args,
                        D3D12DDI_HQUERYHEAP out)
{
   (void)handle;
   if (!args || !args->Count || !out.pDrvPrivate)
      return E_INVALIDARG;

   unsigned elem = sizeof(uint64_t);
   if (args->Type == D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS)
      elem = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
   else if (args->Type == D3D12DDI_QUERY_HEAP_TYPE_SO_STATISTICS)
      elem = sizeof(D3D12_QUERY_DATA_SO_STATISTICS);

   struct sgd12_query_heap *qh = new (out.pDrvPrivate) sgd12_query_heap();
   qh->type = args->Type;
   qh->count = args->Count;
   qh->element_size = elem;
   qh->results = static_cast<uint8_t *>(CALLOC(args->Count, elem));
   if (!qh->results) {
      qh->~sgd12_query_heap();
      return E_OUTOFMEMORY;
   }
   return S_OK;
}

static VOID APIENTRY
sgd12_destroy_query_heap(D3D12DDI_HDEVICE handle, D3D12DDI_HQUERYHEAP heap)
{
   (void)handle;
   if (!heap.pDrvPrivate)
      return;
   struct sgd12_query_heap *qh = static_cast<struct sgd12_query_heap *>(heap.pDrvPrivate);
   FREE(qh->results);
   qh->results = NULL;
   qh->~sgd12_query_heap();
}

void
sgd12_fill_pipeline_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs)
{
   funcs->pfnCalcPrivateRootSignatureSize = sgd12_calc_root_signature_size;
   funcs->pfnCreateRootSignature = sgd12_create_root_signature;
   funcs->pfnDestroyRootSignature = sgd12_destroy_root_signature;
   funcs->pfnCalcPrivateShaderSize = sgd12_calc_shader_size;
   funcs->pfnCalcPrivateTessellationShaderSize = sgd12_calc_shader_size;
   funcs->pfnCreateVertexShader = sgd12_create_vs;
   funcs->pfnCreatePixelShader = sgd12_create_ps;
   funcs->pfnCreateGeometryShader = sgd12_create_gs;
   funcs->pfnCreateHullShader = sgd12_create_hs;
   funcs->pfnCreateDomainShader = sgd12_create_ds;
   funcs->pfnCreateComputeShader = sgd12_create_cs;
   funcs->pfnCalcPrivateGeometryShaderWithStreamOutput = sgd12_calc_gs_so_size;
   funcs->pfnCreateGeometryShaderWithStreamOutput = sgd12_create_gs_so;
   funcs->pfnDestroyShader = sgd12_destroy_shader;
   funcs->pfnCalcPrivateBlendStateSize = sgd12_calc_blend_size;
   funcs->pfnCreateBlendState = sgd12_create_blend;
   funcs->pfnDestroyBlendState = sgd12_destroy_blend;
   funcs->pfnCalcPrivateDepthStencilStateSize = sgd12_calc_ds_size;
   funcs->pfnCreateDepthStencilState = sgd12_create_ds;
   funcs->pfnDestroyDepthStencilState = sgd12_destroy_ds;
   funcs->pfnCalcPrivateRasterizerStateSize = sgd12_calc_rast_size;
   funcs->pfnCreateRasterizerState = sgd12_create_rast;
   funcs->pfnDestroyRasterizerState = sgd12_destroy_rast;
   funcs->pfnCalcPrivateElementLayoutSize = sgd12_calc_layout_size;
   funcs->pfnCreateElementLayout = sgd12_create_layout;
   funcs->pfnDestroyElementLayout = sgd12_destroy_layout;
   funcs->pfnCalcPrivatePipelineStateSize = sgd12_calc_pso_size;
   funcs->pfnCreatePipelineState = sgd12_create_pso;
   funcs->pfnDestroyPipelineState = sgd12_destroy_pso;
   funcs->pfnCalcPrivateCommandSignatureSize = sgd12_calc_cmdsig_size;
   funcs->pfnCreateCommandSignature = sgd12_create_cmdsig;
   funcs->pfnDestroyCommandSignature = sgd12_destroy_cmdsig;
   funcs->pfnCalcPrivateQueryHeapSize = sgd12_calc_query_heap_size;
   funcs->pfnCreateQueryHeap = sgd12_create_query_heap;
   funcs->pfnDestroyQueryHeap = sgd12_destroy_query_heap;
}
