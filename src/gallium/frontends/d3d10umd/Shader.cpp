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
 * Shader.cpp --
 *    Functions that manipulate shader resources.
 */


#include "Shader.h"
#include "ShaderNIR.h"
#include "ShaderParse.h"
#include "State.h"
#include "Query.h"

#include "Debug.h"
#include "Format.h"

#include "tgsi/tgsi_ureg.h"
#include "util/u_gen_mipmap.h"
#include "util/u_pack_color.h"
#include "util/u_sampler.h"
#include "util/format/u_format.h"


static bool
UseLegacyTextureOpcodes(const Device *pDevice, mesa_shader_stage stage)
{
   (void)pDevice;
   (void)stage;

   /* Keep resource views and sampler states independent.  Both native TGSI
    * drivers and tgsi_to_nir understand the Direct3D-style SAMPLE family. */
   return false;
}


/*
 * ----------------------------------------------------------------------
 *
 * CreateEmptyShader --
 *
 *    The CreateEmptyShader function creates a empty shader.
 *
 * ----------------------------------------------------------------------
 */

void *
CreateEmptyShader(Device *pDevice,
                  mesa_shader_stage processor)
{
   struct pipe_context *pipe = pDevice->pipe;
   struct ureg_program *ureg;
   const struct tgsi_token *tokens;
   uint nr_tokens;

   if (processor == MESA_SHADER_GEOMETRY) {
      return NULL;
   }

   ureg = ureg_create(processor);
   if (!ureg)
      return NULL;

   ureg_END(ureg);

   tokens = ureg_get_tokens(ureg, &nr_tokens);
   if (!tokens)
      return NULL;

   ureg_destroy(ureg);

   struct pipe_shader_state state;
   memset(&state, 0, sizeof state);
   state.tokens = tokens;

   void *handle;
   switch (processor) {
   case MESA_SHADER_FRAGMENT:
      handle = pipe->create_fs_state(pipe, &state);
      break;
   case MESA_SHADER_VERTEX:
      handle = pipe->create_vs_state(pipe, &state);
      break;
   case MESA_SHADER_GEOMETRY:
      handle = pipe->create_gs_state(pipe, &state);
      break;
   default:
      handle = NULL;
      assert(0);
   }
   assert(handle);

   ureg_free_tokens(tokens);

   return handle;
}


/*
 * ----------------------------------------------------------------------
 *
 * DeleteEmptyShader --
 *
 *    The DeleteEmptyShader function delete a empty shader.
 *
 * ----------------------------------------------------------------------
 */

void
DeleteEmptyShader(Device *pDevice,
                  mesa_shader_stage processor, void *handle)
{
   struct pipe_context *pipe = pDevice->pipe;

   if (processor == MESA_SHADER_GEOMETRY) {
      assert(handle == NULL);
      return;
   }

   assert(handle != NULL);
   switch (processor) {
   case MESA_SHADER_FRAGMENT:
      pipe->delete_fs_state(pipe, handle);
      break;
   case MESA_SHADER_VERTEX:
      pipe->delete_vs_state(pipe, handle);
      break;
   case MESA_SHADER_GEOMETRY:
      pipe->delete_gs_state(pipe, handle);
      break;
   default:
      assert(0);
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * SetConstantBuffers --
 *
 *    Update the driver's currently bound constant buffers.
 *
 * ----------------------------------------------------------------------
 */

static void
SetConstantBufferRanges(mesa_shader_stage shader_type,    // IN
                        D3D10DDI_HDEVICE hDevice,             // IN
                        UINT StartBuffer,                     // IN
                        UINT NumBuffers,                      // IN
                        const D3D10DDI_HRESOURCE *phBuffers,  // IN
                        const UINT *pFirstConstant,           // IN
                        const UINT *pNumConstants)            // IN
{
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;

   for (UINT i = 0; i < NumBuffers; i++) {
      struct pipe_constant_buffer cb;
      memset(&cb, 0, sizeof cb);
      cb.buffer = CastPipeResource(phBuffers[i]);
      if (cb.buffer) {
         /* A range is counted in 16-byte constants; reads past the buffer return zero. */
         uint64_t offset = pFirstConstant ? (uint64_t)pFirstConstant[i] * 16u : 0;
         uint64_t size = pNumConstants ? (uint64_t)pNumConstants[i] * 16u : cb.buffer->width0;
         offset = MIN2(offset, (uint64_t)cb.buffer->width0);
         size = MIN2(size, (uint64_t)cb.buffer->width0 - offset);
         cb.buffer_offset = (unsigned)offset;
         cb.buffer_size = (unsigned)size;
      }
      const unsigned pipe_index =
         Shader_pipe_constant_buffer_index(StartBuffer + i);
      assert(pipe_index < PIPE_MAX_CONSTANT_BUFFERS);
      pipe->set_constant_buffer(pipe,
                                shader_type,
                                pipe_index,
                                &cb);
   }
}


static void
SetConstantBuffers(mesa_shader_stage shader_type,    // IN
                   D3D10DDI_HDEVICE hDevice,             // IN
                   UINT StartBuffer,                     // IN
                   UINT NumBuffers,                      // IN
                   const D3D10DDI_HRESOURCE *phBuffers) // IN
{
   SetConstantBufferRanges(shader_type, hDevice, StartBuffer, NumBuffers, phBuffers, NULL, NULL);
}


#if SUPPORT_D3D11
#define DEFINE_SET_CONSTANT_BUFFERS1(Name, Stage)                                          \
void APIENTRY                                                                             \
Name(D3D10DDI_HDEVICE hDevice, UINT StartBuffer, UINT NumBuffers,                         \
     const D3D10DDI_HRESOURCE *phBuffers, const UINT *pFirstConstant,                     \
     const UINT *pNumConstants)                                                           \
{                                                                                         \
   LOG_ENTRYPOINT();                                                                      \
   SetConstantBufferRanges(Stage, hDevice, StartBuffer, NumBuffers, phBuffers,            \
                           pFirstConstant, pNumConstants);                                \
}

DEFINE_SET_CONSTANT_BUFFERS1(VsSetConstantBuffers1, MESA_SHADER_VERTEX)
DEFINE_SET_CONSTANT_BUFFERS1(PsSetConstantBuffers1, MESA_SHADER_FRAGMENT)
DEFINE_SET_CONSTANT_BUFFERS1(GsSetConstantBuffers1, MESA_SHADER_GEOMETRY)
DEFINE_SET_CONSTANT_BUFFERS1(HsSetConstantBuffers1, MESA_SHADER_TESS_CTRL)
DEFINE_SET_CONSTANT_BUFFERS1(DsSetConstantBuffers1, MESA_SHADER_TESS_EVAL)
DEFINE_SET_CONSTANT_BUFFERS1(CsSetConstantBuffers1, MESA_SHADER_COMPUTE)
#undef DEFINE_SET_CONSTANT_BUFFERS1
#endif


/*
 * ----------------------------------------------------------------------
 *
 * SetSamplers --
 *
 *    Update the driver's currently bound sampler state.
 *
 * ----------------------------------------------------------------------
 */

static void
SetSamplers(mesa_shader_stage shader_type,     // IN
            D3D10DDI_HDEVICE hDevice,              // IN
            UINT Offset,                          // IN
            UINT NumSamplers,                       // IN
            const D3D10DDI_HSAMPLER *phSamplers)  // IN
{
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   const unsigned max_samplers = MIN2(
         pipe->screen->shader_caps[shader_type].max_texture_samplers,
         PIPE_MAX_SAMPLERS);

   void **samplers = pDevice->samplers[shader_type];
   for (UINT i = 0; i < NumSamplers; i++) {
      assert(Offset + i < PIPE_MAX_SAMPLERS);
      void *sampler = CastPipeSamplerState(phSamplers[i]);
      if (Offset + i < max_samplers) {
         samplers[Offset + i] = sampler;
      } else if (sampler) {
         LOG_UNSUPPORTED(true);
         break;
      }
   }

   if (max_samplers) {
      void *bound[PIPE_MAX_SAMPLERS];

      for (unsigned i = 0; i < max_samplers; ++i)
         bound[i] = samplers[i] ? samplers[i] : pDevice->default_sampler_state;
      pipe->bind_sampler_states(pipe, shader_type, 0, max_samplers, bound);
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * SetShaderResources --
 *
 *    Update the driver's currently shader resources.
 *
 * ----------------------------------------------------------------------
 */

static void
SetShaderResources(mesa_shader_stage shader_type,                  // IN
                   D3D10DDI_HDEVICE hDevice,                                   // IN
                   UINT Offset,                                                // IN
                   UINT NumViews,                                              // IN
                   const D3D10DDI_HSHADERRESOURCEVIEW *phShaderResourceViews)  // IN
{
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   const unsigned max_views = MIN2(
         pipe->screen->shader_caps[shader_type].max_sampler_views,
         PIPE_MAX_SHADER_SAMPLER_VIEWS);

   assert(Offset + NumViews <= D3D10_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);

   ShaderResourceView **srvs = pDevice->srvs[shader_type];
   for (UINT i = 0; i < NumViews; i++) {
      srvs[Offset + i] = CastShaderResourceView(phShaderResourceViews[i]);
   }

   if (max_views)
      pDevice->sampler_views_dirty[shader_type] = true;
}


/*
 * ----------------------------------------------------------------------
 *
 * CalcPrivateShaderSize --
 *
 *    The CalcPrivateShaderSize function determines the size of
 *    the user-mode display driver's private region of memory
 *    (that is, the size of internal driver structures, not the
 *    size of the resource video memory) for a shader.
 *
 * ----------------------------------------------------------------------
 */

SIZE_T APIENTRY
CalcPrivateShaderSize(D3D10DDI_HDEVICE hDevice,                                  // IN
                      __in_ecount (pShaderCode[1]) const UINT *pShaderCode,      // IN
                      __in const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures)   // IN
{
   return sizeof(Shader);
}


/*
 * ----------------------------------------------------------------------
 *
 * DestroyShader --
 *
 *    The DestroyShader function destroys the specified shader object.
 *    The shader object can be destoyed only if it is not currently
 *    bound to a display device.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
DestroyShader(D3D10DDI_HDEVICE hDevice,   // IN
              D3D10DDI_HSHADER hShader)   // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = CastPipeContext(hDevice);
   Shader *pShader = CastShader(hShader);

   if (pDevice->bound_vs == pShader)
      pDevice->bound_vs = NULL;
   if (pDevice->bound_hs == pShader)
      pDevice->bound_hs = NULL;
   if (pDevice->bound_ds == pShader) {
      pDevice->bound_ds = NULL;
      pDevice->bound_ds_handle = NULL;
   }
   if (pDevice->bound_gs == pShader)
      pDevice->bound_gs = NULL;
   if (pDevice->bound_ps == pShader)
      pDevice->bound_ps = NULL;
   if (pDevice->bound_cs == pShader)
      pDevice->bound_cs = NULL;

   if (pDevice->element_layout && pDevice->element_layout->cached_nir_vs == pShader) {
      pDevice->element_layout->cached_nir_vs = NULL;
      pDevice->velems_changed = true;
   }

   if (pDevice->so_variant_handle &&
       (pDevice->so_variant_vs == pShader || pDevice->so_variant_gs == pShader)) {
      pipe->delete_vs_state(pipe, pDevice->so_variant_handle);
      pDevice->so_variant_handle = NULL;
      pDevice->so_variant_vs = NULL;
      pDevice->so_variant_gs = NULL;
   }

#if HAVE_VKD3D_SHADER
   if (pShader->is_nir)
      ShaderDestroyNIR(pDevice, pShader);
#endif

   if (pShader->handle) {
      switch (pShader->type) {
      case MESA_SHADER_FRAGMENT:
         pipe->delete_fs_state(pipe, pShader->handle);
         break;
      case MESA_SHADER_VERTEX:
         pipe->delete_vs_state(pipe, pShader->handle);
         break;
      case MESA_SHADER_GEOMETRY:
         pipe->delete_gs_state(pipe, pShader->handle);
         break;
      case MESA_SHADER_TESS_CTRL:
         if (pipe->delete_tcs_state)
            pipe->delete_tcs_state(pipe, pShader->handle);
         break;
      case MESA_SHADER_TESS_EVAL:
         if (pipe->delete_tes_state)
            pipe->delete_tes_state(pipe, pShader->handle);
         break;
      case MESA_SHADER_COMPUTE:
         if (pipe->delete_compute_state)
            pipe->delete_compute_state(pipe, pShader->handle);
         break;
      default:
         assert(0);
      }
      pShader->handle = NULL;
   }

   if (pShader->state.tokens) {
      ureg_free_tokens(pShader->state.tokens);
      pShader->state.tokens = NULL;
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * CalcPrivateSamplerSize --
 *
 *    The CalcPrivateSamplerSize function determines the size of the
 *    user-mode display driver's private region of memory (that is,
 *    the size of internal driver structures, not the size of the
 *    resource video memory) for a sampler.
 *
 * ----------------------------------------------------------------------
 */

SIZE_T APIENTRY
CalcPrivateSamplerSize(D3D10DDI_HDEVICE hDevice,                        // IN
                       __in const D3D10_DDI_SAMPLER_DESC *pSamplerDesc) // IN
{
   return sizeof(SamplerState);
}


static uint
translate_address_mode(D3D10_DDI_TEXTURE_ADDRESS_MODE AddressMode)
{
   switch (AddressMode) {
   case D3D10_DDI_TEXTURE_ADDRESS_WRAP:
      return PIPE_TEX_WRAP_REPEAT;
   case D3D10_DDI_TEXTURE_ADDRESS_MIRROR:
      return PIPE_TEX_WRAP_MIRROR_REPEAT;
   case D3D10_DDI_TEXTURE_ADDRESS_CLAMP:
      return PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   case D3D10_DDI_TEXTURE_ADDRESS_BORDER:
      return PIPE_TEX_WRAP_CLAMP_TO_BORDER;
   case D3D10_DDI_TEXTURE_ADDRESS_MIRRORONCE:
      return PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE;
   default:
      assert(0);
      return PIPE_TEX_WRAP_REPEAT;
   }
}

static uint
translate_comparison(D3D10_DDI_COMPARISON_FUNC Func)
{
   switch (Func) {
   case D3D10_DDI_COMPARISON_NEVER:
      return PIPE_FUNC_NEVER;
   case D3D10_DDI_COMPARISON_LESS:
      return PIPE_FUNC_LESS;
   case D3D10_DDI_COMPARISON_EQUAL:
      return PIPE_FUNC_EQUAL;
   case D3D10_DDI_COMPARISON_LESS_EQUAL:
      return PIPE_FUNC_LEQUAL;
   case D3D10_DDI_COMPARISON_GREATER:
      return PIPE_FUNC_GREATER;
   case D3D10_DDI_COMPARISON_NOT_EQUAL:
      return PIPE_FUNC_NOTEQUAL;
   case D3D10_DDI_COMPARISON_GREATER_EQUAL:
      return PIPE_FUNC_GEQUAL;
   case D3D10_DDI_COMPARISON_ALWAYS:
      return PIPE_FUNC_ALWAYS;
   default:
      assert(0);
      return PIPE_FUNC_ALWAYS;
   }
}

static uint
translate_filter(D3D10_DDI_FILTER_TYPE Filter)
{
   switch (Filter) {
   case D3D10_DDI_FILTER_TYPE_POINT:
      return PIPE_TEX_FILTER_NEAREST;
   case D3D10_DDI_FILTER_TYPE_LINEAR:
      return PIPE_TEX_FILTER_LINEAR;
   default:
      assert(0);
      return PIPE_TEX_FILTER_NEAREST;
   }
}

static uint
translate_min_filter(D3D10_DDI_FILTER Filter)
{
   return translate_filter(D3D10_DDI_DECODE_MIN_FILTER(Filter));
}

static uint
translate_mag_filter(D3D10_DDI_FILTER Filter)
{
   return translate_filter(D3D10_DDI_DECODE_MAG_FILTER(Filter));
}

/* Gallium uses a different enum for mipfilters, to accomodate the GL
 * MIPFILTER_NONE mode.
 */
static uint
translate_mip_filter(D3D10_DDI_FILTER Filter)
{
   switch (D3D10_DDI_DECODE_MIP_FILTER(Filter)) {
   case D3D10_DDI_FILTER_TYPE_POINT:
      return PIPE_TEX_MIPFILTER_NEAREST;
   case D3D10_DDI_FILTER_TYPE_LINEAR:
      return PIPE_TEX_MIPFILTER_LINEAR;
   default:
      assert(0);
      return PIPE_TEX_MIPFILTER_NEAREST;
   }
}

/*
 * ----------------------------------------------------------------------
 *
 * CreateSampler --
 *
 *    The CreateSampler function creates a sampler.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
CreateSampler(D3D10DDI_HDEVICE hDevice,                        // IN
              __in const D3D10_DDI_SAMPLER_DESC *pSamplerDesc, // IN
              D3D10DDI_HSAMPLER hSampler,                      // IN
              D3D10DDI_HRTSAMPLER hRTSampler)                  // IN
{
   LOG_ENTRYPOINT();

   struct pipe_context *pipe = CastPipeContext(hDevice);
   SamplerState *pSamplerState = CastSamplerState(hSampler);

   struct pipe_sampler_state state;

   memset(&state, 0, sizeof state);

   /* d3d10 has seamless cube filtering always enabled */
   state.seamless_cube_map = 1;

   /* Wrapping modes. */
   state.wrap_s = translate_address_mode(pSamplerDesc->AddressU);
   state.wrap_t = translate_address_mode(pSamplerDesc->AddressV);
   state.wrap_r = translate_address_mode(pSamplerDesc->AddressW);

   /* Filtering */
   state.min_img_filter = translate_min_filter(pSamplerDesc->Filter);
   state.mag_img_filter = translate_mag_filter(pSamplerDesc->Filter);
   state.min_mip_filter = translate_mip_filter(pSamplerDesc->Filter);

   if (D3D10_DDI_DECODE_IS_ANISOTROPIC_FILTER(pSamplerDesc->Filter)) {
      state.max_anisotropy = pSamplerDesc->MaxAnisotropy;
   }

   /* XXX: Handle the following bit.
    */
   LOG_UNSUPPORTED(D3D10_DDI_DECODE_IS_TEXT_1BIT_FILTER(pSamplerDesc->Filter));

   /* Comparison. */
   if (D3D10_DDI_DECODE_IS_COMPARISON_FILTER(pSamplerDesc->Filter)) {
      state.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
      state.compare_func = translate_comparison(pSamplerDesc->ComparisonFunc);
   }

   /* Level of detail. */
   state.lod_bias = pSamplerDesc->MipLODBias;
   state.min_lod = pSamplerDesc->MinLOD;
   state.max_lod = pSamplerDesc->MaxLOD;

   /* Border color. */
   state.border_color.f[0] = pSamplerDesc->BorderColor[0];
   state.border_color.f[1] = pSamplerDesc->BorderColor[1];
   state.border_color.f[2] = pSamplerDesc->BorderColor[2];
   state.border_color.f[3] = pSamplerDesc->BorderColor[3];

   pSamplerState->handle = pipe->create_sampler_state(pipe, &state);
}


/*
 * ----------------------------------------------------------------------
 *
 * DestroySampler --
 *
 *    The DestroySampler function destroys the specified sampler object.
 *    The sampler object can be destoyed only if it is not currently
 *    bound to a display device.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
DestroySampler(D3D10DDI_HDEVICE hDevice,     // IN
               D3D10DDI_HSAMPLER hSampler)   // IN
{
   LOG_ENTRYPOINT();

   struct pipe_context *pipe = CastPipeContext(hDevice);
   SamplerState *pSamplerState = CastSamplerState(hSampler);

   pipe->delete_sampler_state(pipe, pSamplerState->handle);
}


/*
 * ----------------------------------------------------------------------
 *
 * CreateVertexShader --
 *
 *    The CreateVertexShader function creates a vertex shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
CreateVertexShader(D3D10DDI_HDEVICE hDevice,                                  // IN
                   __in_ecount (pShaderCode[1]) const UINT *pCode,            // IN
                   D3D10DDI_HSHADER hShader,                                  // IN
                   D3D10DDI_HRTSHADER hRTShader,                              // IN
                   __in const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures)   // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   Shader *pShader = CastShader(hShader);

   pShader->type = MESA_SHADER_VERTEX;
   pShader->output_resolved = true;

   memset(&pShader->state, 0, sizeof pShader->state);
#if HAVE_VKD3D_SHADER
   if (ShaderShouldUseNIR(pCode)) {
      if (!ShaderCompileNIR(pDevice, pShader, MESA_SHADER_VERTEX, pCode, pSignatures, NULL)) {
         SetError(hDevice, E_FAIL);
         return;
      }
      pShader->handle = ShaderCreatePipeStateFromNIR(pDevice, pShader, NULL, 0, 0);
      if (!pShader->handle)
         SetError(hDevice, E_FAIL);
      return;
   }
#endif
   pShader->state.tokens = Shader_tgsi_translate(
      pCode, pShader->output_mapping, &pShader->resources,
      UseLegacyTextureOpcodes(pDevice, MESA_SHADER_VERTEX));

   pShader->handle = pipe->create_vs_state(pipe, &pShader->state);

}


/*
 * ----------------------------------------------------------------------
 *
 * VsSetShader --
 *
 *    The VsSetShader function sets the vertex shader code so that all
 *    of the subsequent drawing operations use that code.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
VsSetShader(D3D10DDI_HDEVICE hDevice,  // IN
            D3D10DDI_HSHADER hShader)  // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   Shader *pShader = CastShader(hShader);
   void *state = CastPipeShader(hShader);

   if (pDevice->bound_vs != pShader &&
       ((pDevice->bound_vs && pDevice->bound_vs->is_nir) || (pShader && pShader->is_nir))) {
      pDevice->velems_changed = true;
   }
   pDevice->bound_vs = pShader;
   pDevice->sampler_views_dirty[MESA_SHADER_VERTEX] = true;
   if (!state) {
      state = pDevice->empty_vs;
   }

   pipe->bind_vs_state(pipe, state);
}


/*
 * ----------------------------------------------------------------------
 *
 * VsSetShaderResources --
 *
 *    The VsSetShaderResources function sets resources for a
 *    vertex shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
VsSetShaderResources(D3D10DDI_HDEVICE hDevice,                                   // IN
                     UINT Offset,                                                // IN
                     UINT NumViews,                                              // IN
                     __in_ecount (NumViews)
                     const D3D10DDI_HSHADERRESOURCEVIEW *phShaderResourceViews)  // IN
{
   LOG_ENTRYPOINT();

   SetShaderResources(MESA_SHADER_VERTEX, hDevice, Offset, NumViews, phShaderResourceViews);

}


/*
 * ----------------------------------------------------------------------
 *
 * VsSetConstantBuffers --
 *
 *    The VsSetConstantBuffers function sets constant buffers
 *    for a vertex shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
VsSetConstantBuffers(D3D10DDI_HDEVICE hDevice,                                      // IN
                     UINT StartBuffer,                                              // IN
                     UINT NumBuffers,                                               // IN
                     __in_ecount (NumBuffers) const D3D10DDI_HRESOURCE *phBuffers)  // IN
{
   LOG_ENTRYPOINT();

   SetConstantBuffers(MESA_SHADER_VERTEX,
                      hDevice, StartBuffer, NumBuffers, phBuffers);
}


/*
 * ----------------------------------------------------------------------
 *
 * VsSetSamplers --
 *
 *    The VsSetSamplers function sets samplers for a vertex shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
VsSetSamplers(D3D10DDI_HDEVICE hDevice,                                       // IN
              UINT Offset,                                                    // IN
              UINT NumSamplers,                                               // IN
              __in_ecount (NumSamplers) const D3D10DDI_HSAMPLER *phSamplers)  // IN
{
   LOG_ENTRYPOINT();

   SetSamplers(MESA_SHADER_VERTEX, hDevice, Offset, NumSamplers, phSamplers);

}


/*
 * ----------------------------------------------------------------------
 *
 * CreateGeometryShader --
 *
 *    The CreateGeometryShader function creates a geometry shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
CreateGeometryShader(D3D10DDI_HDEVICE hDevice,                                // IN
                     __in_ecount (pShaderCode[1]) const UINT *pShaderCode,    // IN
                     D3D10DDI_HSHADER hShader,                                // IN
                     D3D10DDI_HRTSHADER hRTShader,                            // IN
                     __in const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures) // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   Shader *pShader = CastShader(hShader);

   pShader->type = MESA_SHADER_GEOMETRY;
   pShader->output_resolved = true;

   memset(&pShader->state, 0, sizeof pShader->state);
#if HAVE_VKD3D_SHADER
   if (ShaderShouldUseNIR(pShaderCode)) {
      if (!ShaderCompileNIR(pDevice, pShader, MESA_SHADER_GEOMETRY, pShaderCode, pSignatures, NULL)) {
         SetError(hDevice, E_FAIL);
         return;
      }
      pShader->handle = ShaderCreatePipeStateFromNIR(pDevice, pShader, NULL, 0, 0);
      if (!pShader->handle)
         SetError(hDevice, E_FAIL);
      return;
   }
#endif
   pShader->state.tokens = Shader_tgsi_translate(
      pShaderCode, pShader->output_mapping, &pShader->resources,
      UseLegacyTextureOpcodes(pDevice, MESA_SHADER_GEOMETRY));

   pShader->handle = pipe->create_gs_state(pipe, &pShader->state);
}


/*
 * ----------------------------------------------------------------------
 *
 * GsSetShader --
 *
 *    The GsSetShader function sets the geometry shader code so that
 *    all of the subsequent drawing operations use that code.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
GsSetShader(D3D10DDI_HDEVICE hDevice,  // IN
            D3D10DDI_HSHADER hShader)  // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = CastPipeContext(hDevice);
   void *state = CastPipeShader(hShader);
   Shader *pShader = CastShader(hShader);

   assert(pipe->bind_gs_state);

   const bool has_code = pShader && (pShader->state.tokens != NULL || pShader->is_nir);
   pDevice->gs_bound = has_code;
   pDevice->bound_gs = pDevice->gs_bound ? pShader : NULL;
   pDevice->sampler_views_dirty[MESA_SHADER_GEOMETRY] = true;
   if (pShader && !has_code) {
      pDevice->bound_empty_gs = pShader;
      pipe->bind_gs_state(pipe, NULL);
   } else {
      if (pDevice->bound_empty_gs) {
         pipe->bind_vs_state(pipe, pDevice->bound_vs && pDevice->bound_vs->handle ?
                                   pDevice->bound_vs->handle : pDevice->empty_vs);
      }
      pDevice->bound_empty_gs = NULL;
      pipe->bind_gs_state(pipe, state);
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * GsSetShaderResources --
 *
 *    The GsSetShaderResources function sets resources for a
 *    geometry shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
GsSetShaderResources(D3D10DDI_HDEVICE hDevice,                                   // IN
                     UINT Offset,                                                // IN
                     UINT NumViews,                                              // IN
                     __in_ecount (NumViews)
                     const D3D10DDI_HSHADERRESOURCEVIEW *phShaderResourceViews)  // IN
{
   LOG_ENTRYPOINT();

   SetShaderResources(MESA_SHADER_GEOMETRY, hDevice, Offset, NumViews, phShaderResourceViews);
}


/*
 * ----------------------------------------------------------------------
 *
 * GsSetConstantBuffers --
 *
 *    The GsSetConstantBuffers function sets constant buffers for
 *    a geometry shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
GsSetConstantBuffers(D3D10DDI_HDEVICE hDevice,                                      // IN
                     UINT StartBuffer,                                              // IN
                     UINT NumBuffers,                                               // IN
                     __in_ecount (NumBuffers) const D3D10DDI_HRESOURCE *phBuffers)  // IN
{
   LOG_ENTRYPOINT();

   SetConstantBuffers(MESA_SHADER_GEOMETRY,
                      hDevice, StartBuffer, NumBuffers, phBuffers);
}


/*
 * ----------------------------------------------------------------------
 *
 * GsSetSamplers --
 *
 *    The GsSetSamplers function sets samplers for a geometry shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
GsSetSamplers(D3D10DDI_HDEVICE hDevice,                                       // IN
              UINT Offset,                                                    // IN
              UINT NumSamplers,                                               // IN
              __in_ecount (NumSamplers) const D3D10DDI_HSAMPLER *phSamplers)  // IN
{
   LOG_ENTRYPOINT();

   SetSamplers(MESA_SHADER_GEOMETRY, hDevice, Offset, NumSamplers, phSamplers);
}


/*
 * ----------------------------------------------------------------------
 *
 * CalcPrivateGeometryShaderWithStreamOutput --
 *
 *    The CalcPrivateGeometryShaderWithStreamOutput function determines
 *    the size of the user-mode display driver's private region of memory
 *    (that is, the size of internal driver structures, not the size of
 *    the resource video memory) for a geometry shader with stream output.
 *
 * ----------------------------------------------------------------------
 */

SIZE_T APIENTRY
CalcPrivateGeometryShaderWithStreamOutput(
   D3D10DDI_HDEVICE hDevice,                                                                             // IN
   __in const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pCreateGeometryShaderWithStreamOutput,   // IN
   __in const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures)                                              // IN
{
   LOG_ENTRYPOINT();
   return sizeof(Shader);
}


/*
 * ----------------------------------------------------------------------
 *
 * CreateGeometryShaderWithStreamOutput --
 *
 *    The CreateGeometryShaderWithStreamOutput function creates a
 *    geometry shader with stream output.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
CreateGeometryShaderWithStreamOutput(
   D3D10DDI_HDEVICE hDevice,                                                                             // IN
   __in const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pData,   // IN
   D3D10DDI_HSHADER hShader,                                                                             // IN
   D3D10DDI_HRTSHADER hRTShader,                                                                         // IN
   __in const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures)                                              // IN
{
   CreateGeometryShaderWithStreamOutputStrides(hDevice, pData, NULL, 0,
                                               hShader, hRTShader, pSignatures);
}


void
CreateGeometryShaderWithStreamOutputStrides(
   D3D10DDI_HDEVICE hDevice,
   const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *pData,
   const UINT *pStrides,
   UINT NumStrides,
   D3D10DDI_HSHADER hShader,
   D3D10DDI_HRTSHADER hRTShader,
   const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures)
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   Shader *pShader = CastShader(hShader);
   int total_components[PIPE_MAX_SO_BUFFERS] = {0};
   unsigned num_holes = 0;
   bool all_slot_zero = true;

   pShader->type = MESA_SHADER_GEOMETRY;

   memset(&pShader->state, 0, sizeof pShader->state);
   if (pData->pShaderCode) {
#if HAVE_VKD3D_SHADER
      if (ShaderShouldUseNIR(pData->pShaderCode)) {
         if (!ShaderCompileNIR(pDevice, pShader, MESA_SHADER_GEOMETRY,
                               pData->pShaderCode, pSignatures, NULL)) {
            SetError(hDevice, E_FAIL);
            return;
         }
      } else
#endif
      {
         pShader->state.tokens = Shader_tgsi_translate(pData->pShaderCode,
                                                       pShader->output_mapping,
                                                       &pShader->resources,
                                                       UseLegacyTextureOpcodes(
                                                          pDevice,
                                                          MESA_SHADER_GEOMETRY));
      }
   }
   pShader->output_resolved = (pShader->state.tokens != NULL || pShader->is_nir);

   for (unsigned i = 0; i < pData->NumEntries; ++i) {
      CONST D3D10DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY* pOutputStreamDecl =
            &pData->pOutputStreamDecl[i];
      BYTE RegisterMask = pOutputStreamDecl->RegisterMask;
      unsigned start_component = 0;
      unsigned num_components = 0;
      if (RegisterMask) {
         while ((RegisterMask & 1) == 0) {
            ++start_component;
            RegisterMask >>= 1;
         }
         while (RegisterMask) {
            ++num_components;
            RegisterMask >>= 1;
         }
         assert(start_component < 4);
         assert(1 <= num_components && num_components <= 4);
         LOG_UNSUPPORTED(((1 << num_components) - 1) << start_component !=
                         pOutputStreamDecl->RegisterMask);
      }

      if (pOutputStreamDecl->RegisterIndex == 0xffffffff) {
         ++num_holes;
      } else {
         unsigned idx = i - num_holes;
         pShader->state.stream_output.output[idx].start_component =
            start_component;
         pShader->state.stream_output.output[idx].num_components =
            num_components;
         pShader->state.stream_output.output[idx].output_buffer =
            pOutputStreamDecl->OutputSlot;
         pShader->state.stream_output.output[idx].register_index =
            ShaderFindOutputMapping(pShader, pOutputStreamDecl->RegisterIndex);
         pShader->state.stream_output.output[idx].dst_offset =
            total_components[pOutputStreamDecl->OutputSlot];
         if (pOutputStreamDecl->OutputSlot != 0)
            all_slot_zero = false;
      }
      total_components[pOutputStreamDecl->OutputSlot] += num_components;
   }
   pShader->state.stream_output.num_outputs = pData->NumEntries - num_holes;
   for (unsigned i = 0; i < PIPE_MAX_SO_BUFFERS; ++i) {
      /* stream_output.stride[i] is in dwords */
      if (i < NumStrides && pStrides[i]) {
         pShader->state.stream_output.stride[i] = pStrides[i] / sizeof(float);
      } else if (all_slot_zero) {
         pShader->state.stream_output.stride[i] =
            pData->StreamOutputStrideInBytes / sizeof(float);
      } else {
         pShader->state.stream_output.stride[i] = total_components[i];
      }
   }

   if (pShader->is_nir) {
#if HAVE_VKD3D_SHADER
      pShader->handle = ShaderCreatePipeStateFromNIR(
         pDevice, pShader, &pShader->state.stream_output, 0, 0);
#endif
   } else if (pShader->state.tokens)
      pShader->handle = pipe->create_gs_state(pipe, &pShader->state);
   else
      pShader->handle = NULL;
}


/*
 * ----------------------------------------------------------------------
 *
 * SoSetTargets --
 *
 *    The SoSetTargets function sets stream output target resources.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
SoSetTargets(D3D10DDI_HDEVICE hDevice,                                     // IN
             UINT SOTargets,                                               // IN
             UINT ClearTargets,                                            // IN
             __in_ecount (SOTargets) const D3D10DDI_HRESOURCE *phResource, // IN
             __in_ecount (SOTargets) const UINT *pOffsets)                 // IN
{
   unsigned i;

   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;

   assert(SOTargets + ClearTargets <= PIPE_MAX_SO_BUFFERS);

   for (i = 0; i < SOTargets; ++i) {
      Resource *resource = CastResource(phResource[i]);
      struct pipe_resource *buffer = CastPipeResource(phResource[i]);
      struct pipe_stream_output_target *so_target =
         resource ? resource->so_target : NULL;

      if (buffer) {
         unsigned buffer_size = buffer->width0;

         if (!so_target ||
             so_target->buffer != buffer ||
             so_target->buffer_size != buffer_size) {
            if (so_target) {
               pipe_so_target_reference(&so_target, NULL);
            }
            so_target = pipe->create_stream_output_target(pipe, buffer,
                                                          0,/*buffer offset*/
                                                          buffer_size);
            resource->so_target = so_target;
         }
      }
      pDevice->so_targets[i] = so_target;
   }

   for (i = 0; i < ClearTargets; ++i) {
      pDevice->so_targets[SOTargets + i] = NULL;
   }

   if (!pipe->set_stream_output_targets) {
      LOG_UNSUPPORTED(pipe->set_stream_output_targets);
      return;
   }

   pipe->set_stream_output_targets(pipe, SOTargets, pDevice->so_targets,
                                   pOffsets, MESA_PRIM_UNKNOWN);
}


/*
 * ----------------------------------------------------------------------
 *
 * CreatePixelShader --
 *
 *    The CreatePixelShader function converts pixel shader code into a
 *    hardware-specific format and associates this code with a
 *    shader handle.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
CreatePixelShader(D3D10DDI_HDEVICE hDevice,                                // IN
                  __in_ecount (pShaderCode[1]) const UINT *pShaderCode,    // IN
                  D3D10DDI_HSHADER hShader,                                // IN
                  D3D10DDI_HRTSHADER hRTShader,                            // IN
                  __in const D3D10DDIARG_STAGE_IO_SIGNATURES *pSignatures) // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   Shader *pShader = CastShader(hShader);

   pShader->type = MESA_SHADER_FRAGMENT;
   pShader->output_resolved = true;

   memset(&pShader->state, 0, sizeof pShader->state);
#if HAVE_VKD3D_SHADER
   if (ShaderShouldUseNIR(pShaderCode)) {
      if (!ShaderCompileNIR(pDevice, pShader, MESA_SHADER_FRAGMENT, pShaderCode, pSignatures, NULL)) {
         SetError(hDevice, E_FAIL);
         return;
      }
      pShader->handle = ShaderCreatePipeStateFromNIR(pDevice, pShader, NULL, 0, 0);
      if (!pShader->handle)
         SetError(hDevice, E_FAIL);
      return;
   }
#endif
   pShader->state.tokens = Shader_tgsi_translate(pShaderCode,
                                                 pShader->output_mapping,
                                                 &pShader->resources,
                                                 UseLegacyTextureOpcodes(
                                                    pDevice,
                                                    MESA_SHADER_FRAGMENT));

   pShader->handle = pipe->create_fs_state(pipe, &pShader->state);

}


/*
 * ----------------------------------------------------------------------
 *
 * PsSetShader --
 *
 *    The PsSetShader function sets a pixel shader to be used
 *    in all drawing operations.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
PsSetShader(D3D10DDI_HDEVICE hDevice,  // IN
            D3D10DDI_HSHADER hShader)  // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   void *state = CastPipeShader(hShader);

   pDevice->ps_bound = state != NULL;
   pDevice->bound_ps = state ? CastShader(hShader) : NULL;
   pDevice->sampler_views_dirty[MESA_SHADER_FRAGMENT] = true;
   if (!state) {
      state = pDevice->empty_fs;
   }

   pipe->bind_fs_state(pipe, state);
}


/*
 * ----------------------------------------------------------------------
 *
 * PsSetShaderResources --
 *
 *    The PsSetShaderResources function sets resources for a pixel shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
PsSetShaderResources(D3D10DDI_HDEVICE hDevice,                                   // IN
                     UINT Offset,                                                // IN
                     UINT NumViews,                                              // IN
                     __in_ecount (NumViews)
                     const D3D10DDI_HSHADERRESOURCEVIEW *phShaderResourceViews)  // IN
{
   LOG_ENTRYPOINT();

   SetShaderResources(MESA_SHADER_FRAGMENT, hDevice, Offset, NumViews, phShaderResourceViews);
}


/*
 * ----------------------------------------------------------------------
 *
 * PsSetConstantBuffers --
 *
 *    The PsSetConstantBuffers function sets constant buffers for
 *    a pixel shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
PsSetConstantBuffers(D3D10DDI_HDEVICE hDevice,                                      // IN
                     UINT StartBuffer,                                              // IN
                     UINT NumBuffers,                                               // IN
                     __in_ecount (NumBuffers) const D3D10DDI_HRESOURCE *phBuffers)  // IN
{
   LOG_ENTRYPOINT();

   SetConstantBuffers(MESA_SHADER_FRAGMENT,
                      hDevice, StartBuffer, NumBuffers, phBuffers);
}

/*
 * ----------------------------------------------------------------------
 *
 * PsSetSamplers --
 *
 *    The PsSetSamplers function sets samplers for a pixel shader.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
PsSetSamplers(D3D10DDI_HDEVICE hDevice,                                       // IN
              UINT Offset,                                                    // IN
              UINT NumSamplers,                                               // IN
              __in_ecount (NumSamplers) const D3D10DDI_HSAMPLER *phSamplers)  // IN
{
   LOG_ENTRYPOINT();

   SetSamplers(MESA_SHADER_FRAGMENT, hDevice, Offset, NumSamplers, phSamplers);
}


/*
 * ----------------------------------------------------------------------
 *
 * ShaderResourceViewReadAfterWriteHazard --
 *
 *    The ShaderResourceViewReadAfterWriteHazard function informs
 *    the usermode display driver that the specified resource was
 *    used as an output from the graphics processing unit (GPU)
 *    and that the resource will be used as an input to the GPU.
 *    A shader resource view is also provided to indicate which
 *    view caused the hazard.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
ShaderResourceViewReadAfterWriteHazard(D3D10DDI_HDEVICE hDevice,                          // IN
                                       D3D10DDI_HSHADERRESOURCEVIEW hShaderResourceView,  // IN
                                       D3D10DDI_HRESOURCE hResource)                      // IN
{
   LOG_ENTRYPOINT();

   /* Not actually necessary */
}


/*
 * ----------------------------------------------------------------------
 *
 * CalcPrivateShaderResourceViewSize --
 *
 *    The CalcPrivateShaderResourceViewSize function determines the size
 *    of the usermode display driver's private region of memory
 *    (that is, the size of internal driver structures, not the size of
 *    the resource video memory) for a shader resource view.
 *
 * ----------------------------------------------------------------------
 */

SIZE_T APIENTRY
CalcPrivateShaderResourceViewSize(
   D3D10DDI_HDEVICE hDevice,                                                     // IN
   __in const D3D10DDIARG_CREATESHADERRESOURCEVIEW *pCreateSRView)   // IN
{
   return sizeof(ShaderResourceView);
}


/*
 * ----------------------------------------------------------------------
 *
 * CalcPrivateShaderResourceViewSize1 --
 *
 *    The CalcPrivateShaderResourceViewSize1 function determines the size
 *    of the usermode display driver's private region of memory
 *    (that is, the size of internal driver structures, not the size of
 *    the resource video memory) for a shader resource view.
 *
 * ----------------------------------------------------------------------
 */

SIZE_T APIENTRY
CalcPrivateShaderResourceViewSize1(
   D3D10DDI_HDEVICE hDevice,                                                     // IN
   __in const D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *pCreateSRView)   // IN
{
   return sizeof(ShaderResourceView);
}


/*
 * ----------------------------------------------------------------------
 *
 * CreateShaderResourceView --
 *
 *    The CreateShaderResourceView function creates a shader
 *    resource view.
 *
 * ----------------------------------------------------------------------
 */

static enum pipe_format
DepthStencilSamplerViewFormat(struct pipe_screen *screen,
                              struct pipe_resource *resource,
                              DXGI_FORMAT view_format,
                              enum pipe_format format)
{
   bool stencil;
   enum pipe_format view;

   if (!util_format_is_depth_or_stencil(resource->format))
      return format;

   stencil = view_format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
             view_format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
   view = stencil ? util_format_stencil_only(resource->format) :
                    util_format_get_depth_only(resource->format);
   if (view != PIPE_FORMAT_NONE &&
       screen->is_format_supported(screen, view, resource->target,
                                   resource->nr_samples, resource->nr_samples,
                                   PIPE_BIND_SAMPLER_VIEW))
      return view;
   return format;
}


void APIENTRY
CreateShaderResourceView(
   D3D10DDI_HDEVICE hDevice,                                                     // IN
   __in const D3D10DDIARG_CREATESHADERRESOURCEVIEW *pCreateSRView,   // IN
   D3D10DDI_HSHADERRESOURCEVIEW hShaderResourceView,                             // IN
   D3D10DDI_HRTSHADERRESOURCEVIEW hRTShaderResourceView)                         // IN
{
   LOG_ENTRYPOINT();

   struct pipe_context *pipe = CastPipeContext(hDevice);
   ShaderResourceView *pSRView = CastShaderResourceView(hShaderResourceView);
   Resource *pRes = CastResource(pCreateSRView->hDrvResource);
   struct pipe_resource *resource;
   enum pipe_format format;

   memset(pSRView, 0, sizeof *pSRView);

   struct pipe_sampler_view desc;
   memset(&desc, 0, sizeof desc);
   resource = pRes ? pRes->resource : NULL;
   format = FormatTranslateSupported(pipe->screen, pCreateSRView->Format,
                                     false, resource->target,
                                     resource->nr_samples,
                                     PIPE_BIND_SAMPLER_VIEW);
   if (format == PIPE_FORMAT_NONE) {
      SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
      return;
   }

   format = DepthStencilSamplerViewFormat(pipe->screen, resource,
                                          pCreateSRView->Format, format);

   u_sampler_view_default_template(&desc,
                                   resource,
                                   format);

   switch (pCreateSRView->ResourceDimension) {
   case D3D10DDIRESOURCE_BUFFER: {
         const struct util_format_description *fdesc = util_format_description(format);
         desc.u.buf.offset = pCreateSRView->Buffer.FirstElement *
                             (fdesc->block.bits / 8) * fdesc->block.width;
         desc.u.buf.size = pCreateSRView->Buffer.NumElements *
                             (fdesc->block.bits / 8) * fdesc->block.width;
      }
      break;
   case D3D10DDIRESOURCE_TEXTURE1D:
      desc.u.tex.first_level = pCreateSRView->Tex1D.MostDetailedMip;
      desc.u.tex.last_level = pCreateSRView->Tex1D.MipLevels - 1 + desc.u.tex.first_level;
      desc.u.tex.first_layer = pCreateSRView->Tex1D.FirstArraySlice;
      desc.u.tex.last_layer = pCreateSRView->Tex1D.ArraySize - 1 + desc.u.tex.first_layer;
      assert(pCreateSRView->Tex1D.MipLevels != 0 && pCreateSRView->Tex1D.MipLevels != (UINT)-1);
      assert(pCreateSRView->Tex1D.ArraySize != 0 && pCreateSRView->Tex1D.ArraySize != (UINT)-1);
      break;
   case D3D10DDIRESOURCE_TEXTURE2D:
      desc.u.tex.first_level = pCreateSRView->Tex2D.MostDetailedMip;
      desc.u.tex.last_level = pCreateSRView->Tex2D.MipLevels - 1 + desc.u.tex.first_level;
      desc.u.tex.first_layer = pCreateSRView->Tex2D.FirstArraySlice;
      desc.u.tex.last_layer = pCreateSRView->Tex2D.ArraySize - 1 + desc.u.tex.first_layer;
      assert(pCreateSRView->Tex2D.MipLevels != 0 && pCreateSRView->Tex2D.MipLevels != (UINT)-1);
      assert(pCreateSRView->Tex2D.ArraySize != 0 && pCreateSRView->Tex2D.ArraySize != (UINT)-1);
      break;
   case D3D10DDIRESOURCE_TEXTURE3D:
      desc.u.tex.first_level = pCreateSRView->Tex3D.MostDetailedMip;
      desc.u.tex.last_level = pCreateSRView->Tex3D.MipLevels - 1 + desc.u.tex.first_level;
      /* layer info filled in by default_template */
      assert(pCreateSRView->Tex3D.MipLevels != 0 && pCreateSRView->Tex3D.MipLevels != (UINT)-1);
      break;
   case D3D10DDIRESOURCE_TEXTURECUBE:
      desc.u.tex.first_level = pCreateSRView->TexCube.MostDetailedMip;
      desc.u.tex.last_level = pCreateSRView->TexCube.MipLevels - 1 + desc.u.tex.first_level;
      /* layer info filled in by default_template */
      assert(pCreateSRView->TexCube.MipLevels != 0 && pCreateSRView->TexCube.MipLevels != (UINT)-1);
      break;
   default:
      assert(0);
      return;
   }

   if (pRes && !pRes->buffer) {
      desc.u.tex.min_lod_clamp = pRes->min_lod;
   }

   pSRView->handle = pipe->create_sampler_view(pipe, resource, &desc);
   if (pSRView->handle && pRes && !pRes->buffer) {
      pSRView->applied_min_lod = pRes->min_lod;
      AttachSrvToResource(pSRView, pRes);
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * CreateShaderResourceView1 --
 *
 *    The CreateShaderResourceView1 function creates a shader
 *    resource view.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
CreateShaderResourceView1(
   D3D10DDI_HDEVICE hDevice,                                                     // IN
   __in const D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *pCreateSRView,   // IN
   D3D10DDI_HSHADERRESOURCEVIEW hShaderResourceView,                             // IN
   D3D10DDI_HRTSHADERRESOURCEVIEW hRTShaderResourceView)                         // IN
{
   LOG_ENTRYPOINT();

   struct pipe_context *pipe = CastPipeContext(hDevice);
   ShaderResourceView *pSRView = CastShaderResourceView(hShaderResourceView);
   Resource *pRes = CastResource(pCreateSRView->hDrvResource);
   struct pipe_resource *resource;
   enum pipe_format format;

   memset(pSRView, 0, sizeof *pSRView);

   struct pipe_sampler_view desc;
   memset(&desc, 0, sizeof desc);
   resource = pRes ? pRes->resource : NULL;
   format = FormatTranslateSupported(pipe->screen, pCreateSRView->Format,
                                     false, resource->target,
                                     resource->nr_samples,
                                     PIPE_BIND_SAMPLER_VIEW);
   if (format == PIPE_FORMAT_NONE) {
      SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
      return;
   }

   format = DepthStencilSamplerViewFormat(pipe->screen, resource,
                                          pCreateSRView->Format, format);

   u_sampler_view_default_template(&desc,
                                   resource,
                                   format);

   switch (pCreateSRView->ResourceDimension) {
   case D3D10DDIRESOURCE_BUFFER: {
         const struct util_format_description *fdesc = util_format_description(format);
         desc.u.buf.offset = pCreateSRView->Buffer.FirstElement *
                             (fdesc->block.bits / 8) * fdesc->block.width;
         desc.u.buf.size = pCreateSRView->Buffer.NumElements *
                             (fdesc->block.bits / 8) * fdesc->block.width;
      }
      break;
   case D3D10DDIRESOURCE_TEXTURE1D:
      desc.u.tex.first_level = pCreateSRView->Tex1D.MostDetailedMip;
      desc.u.tex.last_level = pCreateSRView->Tex1D.MipLevels - 1 + desc.u.tex.first_level;
      desc.u.tex.first_layer = pCreateSRView->Tex1D.FirstArraySlice;
      desc.u.tex.last_layer = pCreateSRView->Tex1D.ArraySize - 1 + desc.u.tex.first_layer;
      assert(pCreateSRView->Tex1D.MipLevels != 0 && pCreateSRView->Tex1D.MipLevels != (UINT)-1);
      assert(pCreateSRView->Tex1D.ArraySize != 0 && pCreateSRView->Tex1D.ArraySize != (UINT)-1);
      break;
   case D3D10DDIRESOURCE_TEXTURE2D:
      desc.u.tex.first_level = pCreateSRView->Tex2D.MostDetailedMip;
      desc.u.tex.last_level = pCreateSRView->Tex2D.MipLevels - 1 + desc.u.tex.first_level;
      desc.u.tex.first_layer = pCreateSRView->Tex2D.FirstArraySlice;
      desc.u.tex.last_layer = pCreateSRView->Tex2D.ArraySize - 1 + desc.u.tex.first_layer;
      assert(pCreateSRView->Tex2D.MipLevels != 0 && pCreateSRView->Tex2D.MipLevels != (UINT)-1);
      assert(pCreateSRView->Tex2D.ArraySize != 0 && pCreateSRView->Tex2D.ArraySize != (UINT)-1);
      break;
   case D3D10DDIRESOURCE_TEXTURE3D:
      desc.u.tex.first_level = pCreateSRView->Tex3D.MostDetailedMip;
      desc.u.tex.last_level = pCreateSRView->Tex3D.MipLevels - 1 + desc.u.tex.first_level;
      /* layer info filled in by default_template */
      assert(pCreateSRView->Tex3D.MipLevels != 0 && pCreateSRView->Tex3D.MipLevels != (UINT)-1);
      break;
   case D3D10DDIRESOURCE_TEXTURECUBE:
      desc.u.tex.first_level = pCreateSRView->TexCube.MostDetailedMip;
      desc.u.tex.last_level = pCreateSRView->TexCube.MipLevels - 1 + desc.u.tex.first_level;
      desc.u.tex.first_layer = pCreateSRView->TexCube.First2DArrayFace;
      desc.u.tex.last_layer = 6*pCreateSRView->TexCube.NumCubes - 1 +
                              pCreateSRView->TexCube.First2DArrayFace;
      assert(pCreateSRView->TexCube.MipLevels != 0 && pCreateSRView->TexCube.MipLevels != (UINT)-1);
      break;
   default:
      assert(0);
      return;
   }

   if (pRes && !pRes->buffer) {
      desc.u.tex.min_lod_clamp = pRes->min_lod;
   }

   pSRView->handle = pipe->create_sampler_view(pipe, resource, &desc);
   if (pSRView->handle && pRes && !pRes->buffer) {
      pSRView->applied_min_lod = pRes->min_lod;
      AttachSrvToResource(pSRView, pRes);
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * DestroyShaderResourceView --
 *
 *    The DestroyShaderResourceView function destroys the specified
 *    shader resource view object. The shader resource view object
 *    can be destoyed only if it is not currently bound to a
 *    display device.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
DestroyShaderResourceView(D3D10DDI_HDEVICE hDevice,                           // IN
                          D3D10DDI_HSHADERRESOURCEVIEW hShaderResourceView)   // IN
{
   LOG_ENTRYPOINT();

   ShaderResourceView *pSRView = CastShaderResourceView(hShaderResourceView);

   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;

   for (unsigned stage = 0; stage < MESA_SHADER_STAGES; ++stage) {
      for (unsigned i = 0; i < D3D10_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
         if (pDevice->srvs[stage][i] == pSRView) {
            pDevice->srvs[stage][i] = NULL;
            pDevice->sampler_views_dirty[stage] = true;
         }
      }
   }

   DetachSrvFromResource(pSRView);
   pipe->sampler_view_release(pipe, pSRView->handle);
   pSRView->handle = NULL;
}


/*
 * ----------------------------------------------------------------------
 *
 * GenMips --
 *
 *    The GenMips function generates the lower MIP-map levels
 *    on the specified shader-resource view.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
GenMips(D3D10DDI_HDEVICE hDevice,                           // IN
        D3D10DDI_HSHADERRESOURCEVIEW hShaderResourceView)   // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   if (!CheckPredicate(pDevice)) {
      return;
   }

   struct pipe_context *pipe = pDevice->pipe;
   struct pipe_sampler_view *sampler_view = CastPipeShaderResourceView(hShaderResourceView);

   util_gen_mipmap(pipe,
                   sampler_view->texture,
                   sampler_view->format,
                   sampler_view->u.tex.first_level,
                   sampler_view->u.tex.last_level,
                   sampler_view->u.tex.first_layer,
                   sampler_view->u.tex.last_layer,
                   PIPE_TEX_FILTER_LINEAR);
}


unsigned
ShaderFindOutputMapping(Shader *shader, unsigned registerIndex)
{
   if (!shader || (!shader->state.tokens && !shader->is_nir))
      return registerIndex;

   for (unsigned i = 0; i < PIPE_MAX_SHADER_OUTPUTS; ++i) {
      if (shader->output_mapping[i] == registerIndex)
         return i;
   }
   return registerIndex;
}


SIZE_T APIENTRY
CalcPrivateTessellationShaderSize(
   D3D10DDI_HDEVICE hDevice,
   const UINT *pShaderCode,
   const D3D11DDIARG_TESSELLATION_IO_SIGNATURES *pSignatures)
{
   (void)hDevice;
   (void)pShaderCode;
   (void)pSignatures;
   return sizeof(Shader);
}


void APIENTRY
CreateHullShader(
   D3D10DDI_HDEVICE hDevice,
   const UINT *pShaderCode,
   D3D10DDI_HSHADER hShader,
   D3D10DDI_HRTSHADER hRTShader,
   const D3D11DDIARG_TESSELLATION_IO_SIGNATURES *pSignatures)
{
   (void)hRTShader;
   Device *pDevice = CastDevice(hDevice);
   Shader *pShader = CastShader(hShader);

   pShader->type = MESA_SHADER_TESS_CTRL;
#if HAVE_VKD3D_SHADER
   if (ShaderCompileNIR(pDevice, pShader, MESA_SHADER_TESS_CTRL, pShaderCode, NULL, pSignatures)) {
      pShader->handle = ShaderCreatePipeStateFromNIR(pDevice, pShader, NULL, 0, 0);
      if (pShader->handle)
         return;
   }
#else
   (void)pDevice;
   (void)pShaderCode;
   (void)pSignatures;
#endif
   SetError(hDevice, E_FAIL);
}


void APIENTRY
CreateDomainShader(
   D3D10DDI_HDEVICE hDevice,
   const UINT *pShaderCode,
   D3D10DDI_HSHADER hShader,
   D3D10DDI_HRTSHADER hRTShader,
   const D3D11DDIARG_TESSELLATION_IO_SIGNATURES *pSignatures)
{
   (void)hRTShader;
   Device *pDevice = CastDevice(hDevice);
   Shader *pShader = CastShader(hShader);

   pShader->type = MESA_SHADER_TESS_EVAL;
#if HAVE_VKD3D_SHADER
   if (ShaderCompileNIR(pDevice, pShader, MESA_SHADER_TESS_EVAL, pShaderCode, NULL, pSignatures)) {
      pShader->handle = ShaderCreatePipeStateFromNIR(pDevice, pShader, NULL, 3u, 1u);
      if (pShader->handle) {
         pShader->ds_variants[2][0] = pShader->handle;
         return;
      }
   }
#else
   (void)pDevice;
   (void)pShaderCode;
   (void)pSignatures;
#endif
   SetError(hDevice, E_FAIL);
}


void
ResolveDomainShaderVariant(Device *pDevice)
{
   if (!pDevice || !pDevice->pipe || !pDevice->pipe->bind_tes_state)
      return;

   Shader *ds = pDevice->bound_ds;
   if (!ds || !ds->is_nir)
      return;

   Shader *hs = pDevice->bound_hs;
   unsigned out_prim = (hs && hs->tess_output_prim >= 1 && hs->tess_output_prim <= 4)
      ? hs->tess_output_prim : 3u;
   unsigned part = (hs && hs->tess_partitioning >= 1 && hs->tess_partitioning <= 4)
      ? hs->tess_partitioning : 1u;

   void *variant = ds->ds_variants[out_prim - 1][part - 1];
#if HAVE_VKD3D_SHADER
   if (!variant) {
      variant = ShaderCreatePipeStateFromNIR(pDevice, ds, NULL, out_prim, part);
      ds->ds_variants[out_prim - 1][part - 1] = variant;
   }
#endif
   if (!variant)
      variant = ds->handle;

   if (variant != pDevice->bound_ds_handle) {
      pDevice->pipe->bind_tes_state(pDevice->pipe, variant);
      pDevice->bound_ds_handle = variant;
   }
}


void APIENTRY
HsSetShader(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader)
{
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   Shader *pShader = CastShader(hShader);
   void *state = CastPipeShader(hShader);

   pDevice->bound_hs = state ? pShader : NULL;
   pDevice->sampler_views_dirty[MESA_SHADER_TESS_CTRL] = true;
   if (pipe->bind_tcs_state)
      pipe->bind_tcs_state(pipe, state);
}


void APIENTRY
HsSetShaderResources(D3D10DDI_HDEVICE hDevice, UINT Offset, UINT NumViews,
                     const D3D10DDI_HSHADERRESOURCEVIEW *phShaderResourceViews)
{
   SetShaderResources(MESA_SHADER_TESS_CTRL, hDevice, Offset, NumViews, phShaderResourceViews);
}


void APIENTRY
HsSetSamplers(D3D10DDI_HDEVICE hDevice, UINT Offset, UINT NumSamplers,
              const D3D10DDI_HSAMPLER *phSamplers)
{
   SetSamplers(MESA_SHADER_TESS_CTRL, hDevice, Offset, NumSamplers, phSamplers);
}


void APIENTRY
HsSetConstantBuffers(D3D10DDI_HDEVICE hDevice, UINT StartBuffer, UINT NumBuffers,
                     const D3D10DDI_HRESOURCE *phBuffers)
{
   SetConstantBuffers(MESA_SHADER_TESS_CTRL, hDevice, StartBuffer, NumBuffers, phBuffers);
}


void APIENTRY
DsSetShader(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader)
{
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   Shader *pShader = CastShader(hShader);
   void *state = CastPipeShader(hShader);

   pDevice->bound_ds = state ? pShader : NULL;
   pDevice->bound_ds_handle = state;
   pDevice->sampler_views_dirty[MESA_SHADER_TESS_EVAL] = true;
   if (pipe->bind_tes_state)
      pipe->bind_tes_state(pipe, state);
}


void APIENTRY
DsSetShaderResources(D3D10DDI_HDEVICE hDevice, UINT Offset, UINT NumViews,
                     const D3D10DDI_HSHADERRESOURCEVIEW *phShaderResourceViews)
{
   SetShaderResources(MESA_SHADER_TESS_EVAL, hDevice, Offset, NumViews, phShaderResourceViews);
}


void APIENTRY
DsSetSamplers(D3D10DDI_HDEVICE hDevice, UINT Offset, UINT NumSamplers,
              const D3D10DDI_HSAMPLER *phSamplers)
{
   SetSamplers(MESA_SHADER_TESS_EVAL, hDevice, Offset, NumSamplers, phSamplers);
}


void APIENTRY
DsSetConstantBuffers(D3D10DDI_HDEVICE hDevice, UINT StartBuffer, UINT NumBuffers,
                     const D3D10DDI_HRESOURCE *phBuffers)
{
   SetConstantBuffers(MESA_SHADER_TESS_EVAL, hDevice, StartBuffer, NumBuffers, phBuffers);
}


void APIENTRY
CreateComputeShader(
   D3D10DDI_HDEVICE hDevice,
   const UINT *pShaderCode,
   D3D10DDI_HSHADER hShader,
   D3D10DDI_HRTSHADER hRTShader)
{
   (void)hRTShader;
   Device *pDevice = CastDevice(hDevice);
   Shader *pShader = CastShader(hShader);

   pShader->type = MESA_SHADER_COMPUTE;
#if HAVE_VKD3D_SHADER
   if (ShaderCompileNIR(pDevice, pShader, MESA_SHADER_COMPUTE, pShaderCode, NULL, NULL)) {
      pShader->handle = ShaderCreatePipeStateFromNIR(pDevice, pShader, NULL, 0, 0);
      if (pShader->handle)
         return;
   }
#else
   (void)pDevice;
   (void)pShaderCode;
#endif
   SetError(hDevice, E_FAIL);
}


void APIENTRY
CsSetShader(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader)
{
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   Shader *pShader = CastShader(hShader);
   void *state = CastPipeShader(hShader);

   pDevice->bound_cs = state ? pShader : NULL;
   pDevice->sampler_views_dirty[MESA_SHADER_COMPUTE] = true;
   if (pipe->bind_compute_state)
      pipe->bind_compute_state(pipe, state);
}


void APIENTRY
CsSetShaderResources(D3D10DDI_HDEVICE hDevice, UINT Offset, UINT NumViews,
                     const D3D10DDI_HSHADERRESOURCEVIEW *phShaderResourceViews)
{
   SetShaderResources(MESA_SHADER_COMPUTE, hDevice, Offset, NumViews, phShaderResourceViews);
}


void APIENTRY
CsSetSamplers(D3D10DDI_HDEVICE hDevice, UINT Offset, UINT NumSamplers,
              const D3D10DDI_HSAMPLER *phSamplers)
{
   SetSamplers(MESA_SHADER_COMPUTE, hDevice, Offset, NumSamplers, phSamplers);
}


void APIENTRY
CsSetConstantBuffers(D3D10DDI_HDEVICE hDevice, UINT StartBuffer, UINT NumBuffers,
                     const D3D10DDI_HRESOURCE *phBuffers)
{
   SetConstantBuffers(MESA_SHADER_COMPUTE, hDevice, StartBuffer, NumBuffers, phBuffers);
}


void APIENTRY
PsSetShaderWithIfaces(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader,
                      UINT NumClassInstances, const UINT *pIfaces,
                      const D3D11DDIARG_POINTERDATA *pPointerData)
{
   (void)NumClassInstances;
   (void)pIfaces;
   (void)pPointerData;
   PsSetShader(hDevice, hShader);
}


void APIENTRY
VsSetShaderWithIfaces(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader,
                      UINT NumClassInstances, const UINT *pIfaces,
                      const D3D11DDIARG_POINTERDATA *pPointerData)
{
   (void)NumClassInstances;
   (void)pIfaces;
   (void)pPointerData;
   VsSetShader(hDevice, hShader);
}


void APIENTRY
GsSetShaderWithIfaces(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader,
                      UINT NumClassInstances, const UINT *pIfaces,
                      const D3D11DDIARG_POINTERDATA *pPointerData)
{
   (void)NumClassInstances;
   (void)pIfaces;
   (void)pPointerData;
   GsSetShader(hDevice, hShader);
}


void APIENTRY
HsSetShaderWithIfaces(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader,
                      UINT NumClassInstances, const UINT *pIfaces,
                      const D3D11DDIARG_POINTERDATA *pPointerData)
{
   (void)NumClassInstances;
   (void)pIfaces;
   (void)pPointerData;
   HsSetShader(hDevice, hShader);
}


void APIENTRY
DsSetShaderWithIfaces(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader,
                      UINT NumClassInstances, const UINT *pIfaces,
                      const D3D11DDIARG_POINTERDATA *pPointerData)
{
   (void)NumClassInstances;
   (void)pIfaces;
   (void)pPointerData;
   DsSetShader(hDevice, hShader);
}


void APIENTRY
CsSetShaderWithIfaces(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader,
                      UINT NumClassInstances, const UINT *pIfaces,
                      const D3D11DDIARG_POINTERDATA *pPointerData)
{
   (void)NumClassInstances;
   (void)pIfaces;
   (void)pPointerData;
   CsSetShader(hDevice, hShader);
}


SIZE_T APIENTRY
CalcPrivateUnorderedAccessViewSize(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *pCreateUnorderedAccessView)
{
   (void)hDevice;
   (void)pCreateUnorderedAccessView;
   return sizeof(UnorderedAccessView);
}


void APIENTRY
CreateUnorderedAccessView(
   D3D10DDI_HDEVICE hDevice,
   const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *pCreateUAV,
   D3D11DDI_HUNORDEREDACCESSVIEW hUnorderedAccessView,
   D3D11DDI_HRTUNORDEREDACCESSVIEW hRTUnorderedAccessView)
{
   (void)hRTUnorderedAccessView;
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   UnorderedAccessView *pUAV = CastUnorderedAccessView(hUnorderedAccessView);
   Resource *pRes = CastResource(pCreateUAV->hDrvResource);
   struct pipe_resource *resource = pRes ? pRes->resource : NULL;

   memset(pUAV, 0, sizeof(*pUAV));
   if (!resource) {
      SetError(hDevice, E_INVALIDARG);
      return;
   }

   pUAV->Format = pCreateUAV->Format;
   pUAV->ResourceDimension = pCreateUAV->ResourceDimension;

   struct pipe_image_view img = {};
   pipe_resource_reference(&img.resource, resource);
   img.access = PIPE_IMAGE_ACCESS_READ_WRITE;
   img.shader_access = PIPE_IMAGE_ACCESS_READ_WRITE;

   if (pCreateUAV->ResourceDimension == D3D10DDIRESOURCE_BUFFER ||
       pCreateUAV->ResourceDimension == D3D11DDIRESOURCE_BUFFEREX) {
      const UINT flags = pCreateUAV->Buffer.Flags;
      pUAV->FirstElement = pCreateUAV->Buffer.FirstElement;
      pUAV->NumElements = pCreateUAV->Buffer.NumElements;
      pUAV->Flags = flags;

      if (pRes->MiscFlags & D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED) {
         img.format = PIPE_FORMAT_R32_UINT;
         img.u.buf.offset = pCreateUAV->Buffer.FirstElement * pRes->ByteStride;
         img.u.buf.size = pCreateUAV->Buffer.NumElements * pRes->ByteStride;
      } else if (flags & D3D11_BUFFER_UAV_FLAG_RAW) {
         img.format = PIPE_FORMAT_R32_UINT;
         img.u.buf.offset = pCreateUAV->Buffer.FirstElement * sizeof(uint32_t);
         img.u.buf.size = pCreateUAV->Buffer.NumElements * sizeof(uint32_t);
      } else {
         img.format = FormatTranslateSupported(pipe->screen, pCreateUAV->Format,
                                               false, PIPE_BUFFER, 0,
                                               PIPE_BIND_SHADER_IMAGE);
         if (img.format == PIPE_FORMAT_NONE)
            img.format = FormatTranslate(pCreateUAV->Format, false);
         if (img.format == PIPE_FORMAT_NONE) {
            pipe_resource_reference(&img.resource, NULL);
            SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
            return;
         }
         const unsigned elem_bytes = util_format_get_blocksize(img.format);
         img.u.buf.offset = pCreateUAV->Buffer.FirstElement * elem_bytes;
         img.u.buf.size = pCreateUAV->Buffer.NumElements * elem_bytes;
      }

      if (flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER)) {
         static const uint32_t zero_count = 0;
         pUAV->counter_buffer = pipe_buffer_create_with_data(
            pipe,
            PIPE_BIND_SHADER_IMAGE | PIPE_BIND_SHADER_BUFFER,
            PIPE_USAGE_DEFAULT,
            sizeof(uint32_t),
            &zero_count);
         if (!pUAV->counter_buffer) {
            pipe_resource_reference(&img.resource, NULL);
            SetError(hDevice, E_OUTOFMEMORY);
            return;
         }
         pipe_resource_reference(&pUAV->counter_image.resource, pUAV->counter_buffer);
         pUAV->counter_image.format = PIPE_FORMAT_R32_UINT;
         pUAV->counter_image.access = PIPE_IMAGE_ACCESS_READ_WRITE;
         pUAV->counter_image.shader_access = PIPE_IMAGE_ACCESS_READ_WRITE;
         pUAV->counter_image.u.buf.offset = 0;
         pUAV->counter_image.u.buf.size = sizeof(uint32_t);
      }
   } else {
      img.format = FormatTranslateSupported(pipe->screen, pCreateUAV->Format,
                                            false, resource->target,
                                            resource->nr_samples,
                                            PIPE_BIND_SHADER_IMAGE);
      if (img.format == PIPE_FORMAT_NONE)
         img.format = FormatTranslate(pCreateUAV->Format, false);
      if (img.format == PIPE_FORMAT_NONE) {
         pipe_resource_reference(&img.resource, NULL);
         SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
         return;
      }

      switch (pCreateUAV->ResourceDimension) {
      case D3D10DDIRESOURCE_TEXTURE1D:
         img.u.tex.level = pCreateUAV->Tex1D.MipSlice;
         img.u.tex.first_layer = pCreateUAV->Tex1D.FirstArraySlice;
         img.u.tex.last_layer = pCreateUAV->Tex1D.FirstArraySlice + pCreateUAV->Tex1D.ArraySize - 1;
         break;
      case D3D10DDIRESOURCE_TEXTURE2D:
         img.u.tex.level = pCreateUAV->Tex2D.MipSlice;
         img.u.tex.first_layer = pCreateUAV->Tex2D.FirstArraySlice;
         img.u.tex.last_layer = pCreateUAV->Tex2D.FirstArraySlice + pCreateUAV->Tex2D.ArraySize - 1;
         break;
      case D3D10DDIRESOURCE_TEXTURE3D:
         img.u.tex.level = pCreateUAV->Tex3D.MipSlice;
         img.u.tex.first_layer = pCreateUAV->Tex3D.FirstW;
         img.u.tex.last_layer = pCreateUAV->Tex3D.FirstW + pCreateUAV->Tex3D.WSize - 1;
         break;
      default:
         pipe_resource_reference(&img.resource, NULL);
         SetError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
         return;
      }
   }

   pUAV->image = img;
}


void APIENTRY
DestroyUnorderedAccessView(
   D3D10DDI_HDEVICE hDevice,
   D3D11DDI_HUNORDEREDACCESSVIEW hUnorderedAccessView)
{
   Device *pDevice = CastDevice(hDevice);
   UnorderedAccessView *pUAV = CastUnorderedAccessView(hUnorderedAccessView);
   if (!pUAV)
      return;

   for (unsigned i = 0; i < 8; ++i) {
      if (pDevice->ps_uavs[i] == pUAV) {
         pDevice->ps_uavs[i] = NULL;
         pDevice->ps_uavs_dirty = true;
      }
      if (pDevice->cs_uavs[i] == pUAV) {
         pDevice->cs_uavs[i] = NULL;
         pDevice->cs_uavs_dirty = true;
      }
   }

   pipe_resource_reference(&pUAV->image.resource, NULL);
   pipe_resource_reference(&pUAV->counter_image.resource, NULL);
   pipe_resource_reference(&pUAV->counter_buffer, NULL);
}


static void
pack_uav_uint_bits(enum pipe_format format, const UINT Values[4], uint32_t out[4])
{
   memset(out, 0, sizeof(uint32_t) * 4);
   switch (format) {
   case PIPE_FORMAT_B8G8R8A8_UNORM:
   case PIPE_FORMAT_B8G8R8A8_SRGB:
   case PIPE_FORMAT_B8G8R8X8_UNORM:
      out[0] = ((Values[2] & 0xffu) << 0) |
               ((Values[1] & 0xffu) << 8) |
               ((Values[0] & 0xffu) << 16) |
               ((Values[3] & 0xffu) << 24);
      return;
   case PIPE_FORMAT_R10G10B10A2_UNORM:
   case PIPE_FORMAT_R10G10B10A2_UINT:
      out[0] = ((Values[0] & 0x3ffu) << 0) |
               ((Values[1] & 0x3ffu) << 10) |
               ((Values[2] & 0x3ffu) << 20) |
               ((Values[3] & 0x3u) << 30);
      return;
   case PIPE_FORMAT_R11G11B10_FLOAT:
      out[0] = ((Values[0] & 0x7ffu) << 0) |
               ((Values[1] & 0x7ffu) << 11) |
               ((Values[2] & 0x3ffu) << 22);
      return;
   default:
      break;
   }

   const struct util_format_description *desc = util_format_description(format);
   const unsigned nr_ch = desc ? desc->nr_channels : 1u;
   const unsigned ch_bits = (desc && desc->channel[0].size) ? desc->channel[0].size : 32u;
   if (ch_bits == 8u) {
      uint8_t *dst = reinterpret_cast<uint8_t *>(out);
      for (unsigned c = 0; c < nr_ch && c < 4u; ++c)
         dst[c] = (uint8_t)(Values[c] & 0xffu);
   } else if (ch_bits == 16u) {
      uint16_t *dst = reinterpret_cast<uint16_t *>(out);
      for (unsigned c = 0; c < nr_ch && c < 4u; ++c)
         dst[c] = (uint16_t)(Values[c] & 0xffffu);
   } else {
      for (unsigned c = 0; c < nr_ch && c < 4u; ++c)
         out[c] = Values[c];
   }
}


static void
clear_uav_packed(Device *pDevice, UnorderedAccessView *pUAV, const void *packed, unsigned elem_size)
{
   struct pipe_context *pipe = pDevice->pipe;
   struct pipe_resource *res = pUAV->image.resource;
   if (!res)
      return;

   if (res->target == PIPE_BUFFER) {
      if (pipe->clear_buffer) {
         pipe->clear_buffer(pipe, res,
                            pUAV->image.u.buf.offset,
                            pUAV->image.u.buf.size,
                            packed, elem_size);
      }
   } else if (pipe->clear_texture) {
      const unsigned level = pUAV->image.u.tex.level;
      struct pipe_box box = {};
      box.x = 0;
      box.y = 0;
      box.z = pUAV->image.u.tex.first_layer;
      box.width = u_minify(res->width0, level);
      box.height = u_minify(res->height0, level);
      box.depth = pUAV->image.u.tex.last_layer - pUAV->image.u.tex.first_layer + 1;
      pipe->clear_texture(pipe, res, level, &box, packed);
   }
}


void APIENTRY
ClearUnorderedAccessViewUint(
   D3D10DDI_HDEVICE hDevice,
   D3D11DDI_HUNORDEREDACCESSVIEW hUnorderedAccessView,
   const UINT Values[4])
{
   Device *pDevice = CastDevice(hDevice);
   UnorderedAccessView *pUAV = CastUnorderedAccessView(hUnorderedAccessView);
   if (!pUAV || !pUAV->image.resource || !Values)
      return;

   uint32_t packed[4];
   pack_uav_uint_bits(pUAV->image.format, Values, packed);
   const unsigned elem_size = MAX2(util_format_get_blocksize(pUAV->image.format), 1u);
   clear_uav_packed(pDevice, pUAV, packed, elem_size);
}


void APIENTRY
ClearUnorderedAccessViewFloat(
   D3D10DDI_HDEVICE hDevice,
   D3D11DDI_HUNORDEREDACCESSVIEW hUnorderedAccessView,
   const FLOAT Values[4])
{
   Device *pDevice = CastDevice(hDevice);
   UnorderedAccessView *pUAV = CastUnorderedAccessView(hUnorderedAccessView);
   if (!pUAV || !pUAV->image.resource || !Values)
      return;

   union pipe_color_union color = {};
   color.f[0] = Values[0];
   color.f[1] = Values[1];
   color.f[2] = Values[2];
   color.f[3] = Values[3];

   union util_color packed = {};
   util_pack_color_union(pUAV->image.format, &packed, &color);
   const unsigned elem_size = MAX2(util_format_get_blocksize(pUAV->image.format), 1u);
   clear_uav_packed(pDevice, pUAV, &packed, elem_size);
}


static void
update_uav_slots(Device *pDevice,
                 UnorderedAccessView *slots[8],
                 bool *dirty_flag,
                 UINT StartSlot,
                 UINT NumViews,
                 const D3D11DDI_HUNORDEREDACCESSVIEW *phUnorderedAccessView,
                 const UINT *pUAVInitialCounts)
{
   struct pipe_context *pipe = pDevice->pipe;
   for (UINT i = 0; i < NumViews && (StartSlot + i) < 8u; ++i) {
      UnorderedAccessView *uav = phUnorderedAccessView
         ? CastUnorderedAccessView(phUnorderedAccessView[i]) : NULL;
      slots[StartSlot + i] = uav;
      if (uav && uav->counter_buffer && pUAVInitialCounts && pUAVInitialCounts[i] != ~0u) {
         const uint32_t init_val = pUAVInitialCounts[i];
         pipe_buffer_write(pipe, uav->counter_buffer, 0, sizeof(init_val), &init_val);
      }
   }
   *dirty_flag = true;
}


void
SetPsUnorderedAccessViews(
   Device *pDevice,
   UINT StartSlot,
   UINT NumViews,
   const D3D11DDI_HUNORDEREDACCESSVIEW *phUnorderedAccessView,
   const UINT *pUAVInitialCounts)
{
   update_uav_slots(pDevice, pDevice->ps_uavs, &pDevice->ps_uavs_dirty,
                    StartSlot, NumViews, phUnorderedAccessView, pUAVInitialCounts);
}


void APIENTRY
CsSetUnorderedAccessViews(
   D3D10DDI_HDEVICE hDevice,
   UINT StartSlot,
   UINT NumViews,
   const D3D11DDI_HUNORDEREDACCESSVIEW *phUnorderedAccessView,
   const UINT *pUAVInitialCounts)
{
   Device *pDevice = CastDevice(hDevice);
   update_uav_slots(pDevice, pDevice->cs_uavs, &pDevice->cs_uavs_dirty,
                    StartSlot, NumViews, phUnorderedAccessView, pUAVInitialCounts);
}


void
ResolveStageUnorderedAccessViews(Device *pDevice, mesa_shader_stage stage)
{
   struct pipe_context *pipe = pDevice->pipe;
   if (!pipe->set_shader_images)
      return;

   bool *dirty = (stage == MESA_SHADER_COMPUTE) ? &pDevice->cs_uavs_dirty : &pDevice->ps_uavs_dirty;
   if (!*dirty)
      return;

   UnorderedAccessView **slots = (stage == MESA_SHADER_COMPUTE) ? pDevice->cs_uavs : pDevice->ps_uavs;
   struct pipe_image_view images[16];
   memset(images, 0, sizeof(images));

   for (unsigned i = 0; i < 8u; ++i) {
      if (slots[i] && slots[i]->image.resource) {
         images[i] = slots[i]->image;
         if (slots[i]->counter_buffer)
            images[8u + i] = slots[i]->counter_image;
      }
   }

   const unsigned max_imgs = MIN2(pipe->screen->shader_caps[stage].max_shader_images, 16u);
   if (max_imgs)
      pipe->set_shader_images(pipe, stage, 0, max_imgs, 0, images);
   *dirty = false;
}


void APIENTRY
CopyStructureCount(
   D3D10DDI_HDEVICE hDevice,
   D3D10DDI_HRESOURCE hDstBuffer,
   UINT DstAlignedByteOffset,
   D3D11DDI_HUNORDEREDACCESSVIEW hSrcView)
{
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   struct pipe_resource *dst = CastPipeResource(hDstBuffer);
   UnorderedAccessView *uav = CastUnorderedAccessView(hSrcView);
   if (!dst || !uav || !uav->counter_buffer)
      return;

   struct pipe_box box = {};
   box.x = 0;
   box.y = 0;
   box.z = 0;
   box.width = sizeof(uint32_t);
   box.height = 1;
   box.depth = 1;
   pipe->resource_copy_region(pipe, dst, 0, DstAlignedByteOffset, 0, 0,
                              uav->counter_buffer, 0, &box);
}
