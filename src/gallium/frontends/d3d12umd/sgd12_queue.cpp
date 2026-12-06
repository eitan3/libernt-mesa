/*
 * PROJECT:     LiberNT Direct3D 12 software user-mode driver
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Command queues, worker execution thread and KMT fence ordering
 * COPYRIGHT:   Copyright 2026 Earzu Chan <contact@earzuchan.me>
 */

#include "sgd12.h"

#include "cso_cache/cso_context.h"
#include "util/u_memory.h"
#include "util/u_upload_mgr.h"

static bool
sgd12_create_monitored_fence(struct sgd12_device *device, D3DKMT_HANDLE *out)
{
   D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 args = {};
   args.Info.Type = D3DDDI_MONITORED_FENCE;
   args.Info.MonitoredFence.InitialFenceValue = 0;
   args.Info.MonitoredFence.EngineAffinity = 1;
   if (!device->kt.pfnCreateSynchronizationObject2Cb ||
       FAILED(device->kt.pfnCreateSynchronizationObject2Cb(device->rt.handle, &args)) ||
       !args.hSyncObject) {
      return false;
   }
   *out = args.hSyncObject;
   return true;
}

static void
sgd12_destroy_monitored_fence(struct sgd12_device *device, D3DKMT_HANDLE *fence)
{
   if (!*fence)
      return;
   if (device->kt.pfnDestroySynchronizationObjectCb) {
      D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT args = {};
      args.hSyncObject = *fence;
      device->kt.pfnDestroySynchronizationObjectCb(device->rt.handle, &args);
   }
   *fence = 0;
}

static bool
sgd12_wait_admit(struct sgd12_queue *queue, uint64_t seq)
{
   struct sgd12_device *device = queue->device;
   if (!queue->admit || !device->kt.pfnWaitForSynchronizationObjectFromCpuCb)
      return true;

   ResetEvent(queue->admit_event);
   D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
   wait.ObjectCount = 1;
   wait.ObjectHandleArray = &queue->admit;
   wait.FenceValueArray = &seq;
   wait.hAsyncEvent = queue->admit_event;
   if (FAILED(device->kt.pfnWaitForSynchronizationObjectFromCpuCb(device->rt.handle, &wait)))
      return true;

   HANDLE handles[2] = { queue->admit_event, queue->stop_event };
   return WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0;
}

static void
sgd12_signal_done(struct sgd12_queue *queue, uint64_t seq)
{
   struct sgd12_device *device = queue->device;
   if (!queue->done || !device->kt.pfnSignalSynchronizationObjectFromCpuCb)
      return;

   D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU sig = {};
   sig.ObjectCount = 1;
   sig.ObjectHandleArray = &queue->done;
   sig.FenceValueArray = &seq;
   device->kt.pfnSignalSynchronizationObjectFromCpuCb(device->rt.handle, &sig);
}

static DWORD WINAPI
sgd12_queue_worker(LPVOID param)
{
   struct sgd12_queue *queue = static_cast<struct sgd12_queue *>(param);

   for (;;) {
      struct sgd12_submission *sub = NULL;

      AcquireSRWLockExclusive(&queue->lock);
      while (queue->pending.empty() && !queue->stopping)
         SleepConditionVariableSRW(&queue->wake, &queue->lock, INFINITE, 0);
      if (!queue->pending.empty()) {
         sub = queue->pending.front();
         queue->pending.erase(queue->pending.begin());
      } else if (queue->stopping) {
         ReleaseSRWLockExclusive(&queue->lock);
         break;
      }
      ReleaseSRWLockExclusive(&queue->lock);

      sgd12_queue_flush_retired_shaders(queue);

      if (!sub->wait_admit || sgd12_wait_admit(queue, sub->sequence)) {
         for (const std::vector<uint8_t> &buf : sub->buffers) {
            if (!buf.empty())
               sgd12_execute_buffer(queue, buf.data(), buf.size());
         }
         u_upload_unmap(queue->upload);
         struct pipe_fence_handle *fence = NULL;
         queue->pipe->flush(queue->pipe, &fence, 0);
         if (fence) {
            queue->device->screen->fence_finish(queue->device->screen, NULL, fence, OS_TIMEOUT_INFINITE);
            queue->device->screen->fence_reference(queue->device->screen, &fence, NULL);
         }
      }
      sgd12_signal_done(queue, sub->sequence);
      AcquireSRWLockExclusive(&queue->lock);
      queue->completed_sequence = sub->sequence;
      ReleaseSRWLockExclusive(&queue->lock);
      WakeAllConditionVariable(&queue->progress);
      delete sub;
   }

   sgd12_queue_flush_retired_shaders(queue);
   return 0;
}

static SIZE_T APIENTRY
sgd12_calc_queue_size(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *args)
{
   (void)handle;
   (void)args;
   return sizeof(struct sgd12_queue);
}

static HRESULT APIENTRY
sgd12_create_queue(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *args,
                   D3D12DDI_HCOMMANDQUEUE out, D3D12DDI_HRTCOMMANDQUEUE rt)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   if (!args || !out.pDrvPrivate)
      return E_INVALIDARG;

   struct sgd12_queue *queue = new (out.pDrvPrivate) sgd12_queue();
   queue->device = device;
   queue->rt = rt;
   InitializeSRWLock(&queue->submit_lock);
   InitializeSRWLock(&queue->lock);
   InitializeConditionVariable(&queue->wake);
   InitializeConditionVariable(&queue->progress);

   if (device->core.pfnCreateContextVirtualCb) {
      D3DDDICB_CREATECONTEXTVIRTUAL ctx = {};
      ctx.NodeOrdinal = 0;
      ctx.EngineAffinity = 1;
      if (SUCCEEDED(device->core.pfnCreateContextVirtualCb(rt, &ctx)))
         queue->context = ctx.hContext;
   }
   if (!queue->context && device->core.pfnCreateContextCb) {
      D3DDDICB_CREATECONTEXT ctx = {};
      ctx.NodeOrdinal = 0;
      ctx.EngineAffinity = 1;
      if (SUCCEEDED(device->core.pfnCreateContextCb(rt, &ctx)))
         queue->context = ctx.hContext;
   }
   if (!queue->context)
      goto fail;

   if (!sgd12_create_monitored_fence(device, &queue->admit) ||
       !sgd12_create_monitored_fence(device, &queue->done))
      goto fail;

   queue->admit_event = CreateEventW(NULL, TRUE, FALSE, NULL);
   queue->stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
   if (!queue->admit_event || !queue->stop_event)
      goto fail;

   queue->pipe = device->screen->context_create(device->screen, NULL, 0);
   if (!queue->pipe)
      goto fail;
   queue->cso = cso_create_context(queue->pipe, 0);
   queue->upload = u_upload_create_default(queue->pipe);
   if (!queue->cso || !queue->upload)
      goto fail;

   AcquireSRWLockExclusive(&device->queue_lock);
   device->queues.push_back(queue);
   ReleaseSRWLockExclusive(&device->queue_lock);

   queue->thread = CreateThread(NULL, 0, sgd12_queue_worker, queue, 0, NULL);
   if (!queue->thread) {
      AcquireSRWLockExclusive(&device->queue_lock);
      for (auto it = device->queues.begin(); it != device->queues.end(); ++it) {
         if (*it == queue) {
            device->queues.erase(it);
            break;
         }
      }
      ReleaseSRWLockExclusive(&device->queue_lock);
      goto fail;
   }
   return S_OK;

fail:
   if (queue->upload) u_upload_destroy(queue->upload);
   if (queue->cso) cso_destroy_context(queue->cso);
   if (queue->pipe) queue->pipe->destroy(queue->pipe);
   if (queue->admit_event) CloseHandle(queue->admit_event);
   if (queue->stop_event) CloseHandle(queue->stop_event);
   sgd12_destroy_monitored_fence(device, &queue->done);
   sgd12_destroy_monitored_fence(device, &queue->admit);
   if (queue->context && device->core.pfnDestroyContextCb) {
      D3DDDICB_DESTROYCONTEXT d = {};
      d.hContext = queue->context;
      device->core.pfnDestroyContextCb(rt, &d);
   }
   queue->~sgd12_queue();
   return E_OUTOFMEMORY;
}

static VOID APIENTRY
sgd12_destroy_queue(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDQUEUE q_handle)
{
   struct sgd12_device *device = sgd12_device_from(handle);
   if (!q_handle.pDrvPrivate)
      return;
   struct sgd12_queue *queue = static_cast<struct sgd12_queue *>(q_handle.pDrvPrivate);

   AcquireSRWLockExclusive(&device->queue_lock);
   for (auto it = device->queues.begin(); it != device->queues.end(); ++it) {
      if (*it == queue) {
         device->queues.erase(it);
         break;
      }
   }
   ReleaseSRWLockExclusive(&device->queue_lock);

   AcquireSRWLockExclusive(&queue->lock);
   queue->stopping = true;
   ReleaseSRWLockExclusive(&queue->lock);
   if (queue->stop_event)
      SetEvent(queue->stop_event);
   WakeAllConditionVariable(&queue->wake);
   WakeAllConditionVariable(&queue->progress);

   if (queue->thread) {
      WaitForSingleObject(queue->thread, INFINITE);
      CloseHandle(queue->thread);
   }

   for (auto &kv : queue->shader_cache)
      queue->retired_shaders.push_back(kv.second);
   queue->shader_cache.clear();
   sgd12_queue_flush_retired_shaders(queue);

   if (queue->upload) u_upload_destroy(queue->upload);
   if (queue->cso) cso_destroy_context(queue->cso);
   if (queue->pipe) queue->pipe->destroy(queue->pipe);
   if (queue->admit_event) CloseHandle(queue->admit_event);
   if (queue->stop_event) CloseHandle(queue->stop_event);
   sgd12_destroy_monitored_fence(device, &queue->done);
   sgd12_destroy_monitored_fence(device, &queue->admit);
   if (queue->context && device->core.pfnDestroyContextCb) {
      D3DDDICB_DESTROYCONTEXT d = {};
      d.hContext = queue->context;
      device->core.pfnDestroyContextCb(queue->rt, &d);
   }
   queue->~sgd12_queue();
}

static bool
sgd12_is_busy_hr(HRESULT hr)
{
   return hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == E_PENDING;
}

static bool
sgd12_wait_stream_progress(struct sgd12_queue *queue, uint64_t seq, uint64_t prev_done,
                           unsigned *backoff_ms)
{
   AcquireSRWLockExclusive(&queue->lock);
   if (queue->stopping) {
      ReleaseSRWLockExclusive(&queue->lock);
      return false;
   }
   if (queue->completed_sequence > prev_done) {
      ReleaseSRWLockExclusive(&queue->lock);
      return true;
   }
   if (queue->completed_sequence + 1 < seq) {
      SleepConditionVariableSRW(&queue->progress, &queue->lock, 50, 0);
      bool ok = !queue->stopping;
      ReleaseSRWLockExclusive(&queue->lock);
      return ok;
   }
   ReleaseSRWLockExclusive(&queue->lock);

   DWORD delay = *backoff_ms ? *backoff_ms : 1u;
   if (delay > 10u)
      delay = 10u;
   Sleep(delay);
   *backoff_ms = delay < 10u ? delay * 2u : 10u;
   return true;
}

static VOID APIENTRY
sgd12_execute_command_lists(D3D12DDI_HCOMMANDQUEUE q_handle, UINT count, const D3D12DDI_HCOMMANDLIST *lists)
{
   if (!q_handle.pDrvPrivate || !count || !lists)
      return;
   struct sgd12_queue *queue = static_cast<struct sgd12_queue *>(q_handle.pDrvPrivate);
   struct sgd12_device *device = queue->device;

   struct sgd12_submission *sub = new (std::nothrow) sgd12_submission();
   if (!sub) {
      sgd12_set_error(device, E_OUTOFMEMORY);
      return;
   }
   sub->buffers.reserve(count);
   for (UINT i = 0; i < count; ++i) {
      struct sgd12_command_list *list = static_cast<struct sgd12_command_list *>(lists[i].pDrvPrivate);
      if (list && !list->commands.empty())
         sub->buffers.push_back(list->commands);
   }

   AcquireSRWLockExclusive(&queue->submit_lock);
   AcquireSRWLockExclusive(&queue->lock);
   if (queue->stopping) {
      ReleaseSRWLockExclusive(&queue->lock);
      ReleaseSRWLockExclusive(&queue->submit_lock);
      delete sub;
      return;
   }
   const uint64_t seq = ++queue->sequence;
   ReleaseSRWLockExclusive(&queue->lock);
   sub->sequence = seq;

   if (queue->context && queue->admit && device->kt.pfnSignalSynchronizationObjectFromGpu2Cb) {
      D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 sig = {};
      sig.ObjectCount = 1;
      sig.ObjectHandleArray = &queue->admit;
      sig.BroadcastContextCount = 1;
      sig.BroadcastContextArray = &queue->context;
      sig.MonitoredFenceValueArray = &seq;
      unsigned backoff_ms = 0;
      for (;;) {
         AcquireSRWLockExclusive(&queue->lock);
         uint64_t prev_done = queue->completed_sequence;
         bool stopping = queue->stopping;
         ReleaseSRWLockExclusive(&queue->lock);
         if (stopping)
            break;
         HRESULT hr = device->kt.pfnSignalSynchronizationObjectFromGpu2Cb(device->rt.handle, &sig);
         if (SUCCEEDED(hr)) {
            sub->wait_admit = true;
            break;
         }
         if (!sgd12_is_busy_hr(hr)) {
            sgd12_set_error(device, hr);
            break;
         }
         if (!sgd12_wait_stream_progress(queue, seq, prev_done, &backoff_ms))
            break;
      }
   }
   if (sub->wait_admit && queue->context && queue->done &&
       device->kt.pfnWaitForSynchronizationObjectFromGpuCb) {
      D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {};
      wait.hContext = queue->context;
      wait.ObjectCount = 1;
      wait.ObjectHandleArray = &queue->done;
      wait.MonitoredFenceValueArray = &seq;
      unsigned backoff_ms = 0;
      for (;;) {
         AcquireSRWLockExclusive(&queue->lock);
         uint64_t prev_done = queue->completed_sequence;
         bool stopping = queue->stopping;
         ReleaseSRWLockExclusive(&queue->lock);
         if (stopping)
            break;
         HRESULT hr = device->kt.pfnWaitForSynchronizationObjectFromGpuCb(device->rt.handle, &wait);
         if (SUCCEEDED(hr))
            break;
         if (!sgd12_is_busy_hr(hr)) {
            sgd12_set_error(device, hr);
            break;
         }
         if (!sgd12_wait_stream_progress(queue, seq, prev_done, &backoff_ms))
            break;
      }
   }

   AcquireSRWLockExclusive(&queue->lock);
   if (queue->stopping) {
      ReleaseSRWLockExclusive(&queue->lock);
      ReleaseSRWLockExclusive(&queue->submit_lock);
      delete sub;
      return;
   }
   queue->pending.push_back(sub);
   ReleaseSRWLockExclusive(&queue->lock);
   ReleaseSRWLockExclusive(&queue->submit_lock);
   WakeConditionVariable(&queue->wake);
}

static VOID APIENTRY
sgd12_update_tile_mappings(D3D12DDI_HCOMMANDQUEUE, D3D12DDI_HRESOURCE, UINT,
                           const D3D12DDI_TILED_RESOURCE_COORDINATE *, const D3D12DDI_TILE_REGION_SIZE *,
                           D3D12DDI_HHEAP, UINT, const D3D12DDI_TILE_RANGE_FLAGS *, const UINT *, const UINT *,
                           D3D12DDI_TILE_MAPPING_FLAGS) {}

static VOID APIENTRY
sgd12_copy_tile_mappings(D3D12DDI_HCOMMANDQUEUE, D3D12DDI_HRESOURCE, const D3D12DDI_TILED_RESOURCE_COORDINATE *,
                         D3D12DDI_HRESOURCE, const D3D12DDI_TILED_RESOURCE_COORDINATE *,
                         const D3D12DDI_TILE_REGION_SIZE *, D3D12DDI_TILE_MAPPING_FLAGS) {}

static VOID APIENTRY sgd12_signal_fence(D3D12DDI_HCOMMANDQUEUE, D3D12DDIARG_FENCE_OPERATION *) {}
static VOID APIENTRY sgd12_wait_fence(D3D12DDI_HCOMMANDQUEUE, D3D12DDIARG_FENCE_OPERATION *) {}

void
sgd12_fill_queue_device_funcs(D3D12DDI_DEVICE_FUNCS_CORE_0109 *funcs)
{
   funcs->pfnCalcPrivateCommandQueueSize = sgd12_calc_queue_size;
   funcs->pfnCreateCommandQueue = sgd12_create_queue;
   funcs->pfnDestroyCommandQueue = sgd12_destroy_queue;
}

void
sgd12_fill_queue_funcs(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *funcs)
{
   funcs->pfnExecuteCommandLists = sgd12_execute_command_lists;
   funcs->pfnUpdateTileMappings = sgd12_update_tile_mappings;
   funcs->pfnCopyTileMappings = sgd12_copy_tile_mappings;
   funcs->pfnSignalFence = sgd12_signal_fence;
   funcs->pfnWaitForFence = sgd12_wait_fence;
}
