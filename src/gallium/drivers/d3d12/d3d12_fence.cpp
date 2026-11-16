/*
 * Copyright © Microsoft Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "d3d12_fence.h"

#ifndef _WIN32
#include <xf86drm.h>
#include "drm-uapi/dxgdrm_drm.h"
#endif

#include "d3d12_bufmgr.h"
#include "d3d12_context.h"
#include "d3d12_screen.h"

#include "util/log.h"
#include "util/u_atomic.h"
#include "util/os_file.h"
#include "util/u_memory.h"

#include <dxguids/dxguids.h>

static void
destroy_fence(struct d3d12_fence *fence)
{
   if (fence->type == PIPE_FD_TYPE_NATIVE_SYNC)
      d3d12_fence_close_event(fence->event, fence->event_fd);
#ifndef _WIN32
   else if (fence->type == PIPE_FD_TYPE_SYNCOBJ)
      drmSyncobjDestroy(fence->drm_fd, fence->syncobj);
#endif
   else
      fence->cmdqueue_fence->Release();
   util_dynarray_foreach(&fence->exported_writes, struct d3d12_bo *, bo)
      d3d12_bo_unreference(*bo);
   util_dynarray_fini(&fence->exported_writes);
   FREE(fence);
}

static bool
d3d12_fence_ensure_event_registered(struct d3d12_fence *fence)
{
   // When neither lin/win events exist, create and register with SEOC
   if (!fence->event && (fence->event_fd == -1)) {
      fence->event = d3d12_fence_create_event(&fence->event_fd);
      if (!fence->event || // We don't want a failure returning NULL event to block
         // on SEOC as an unconditional wait on fence->value
         FAILED(fence->cmdqueue_fence->SetEventOnCompletion(fence->value, fence->event))) {
         d3d12_fence_close_event(fence->event, fence->event_fd);
         fence->event = NULL;
         fence->event_fd = -1;
         return false;
      }
   }
   return true;
}

struct d3d12_fence *
d3d12_create_fence(struct d3d12_screen *screen, bool signal_new)
{
   struct d3d12_fence *ret =
      d3d12_create_fence_raw(screen->fence, screen->fence_value + (signal_new ? 1 : 0));
   if (!ret) {
      debug_printf("CALLOC_STRUCT failed\n");
      return NULL;
   }

   if (signal_new) {
      ++screen->fence_value;
      if (FAILED(screen->cmdqueue->Signal(screen->fence, ret->value)))
         goto fail;
   }
   return ret;

fail:
   destroy_fence(ret);
   return NULL;
}

/*
 * Hand out a file descriptor that becomes readable once this fence signals.
 *
 * There is no sync_file to be had here -- the GPU is reached through /dev/dxg,
 * not DRM -- but d3d12_fence_create_event() already backs every fence with an
 * eventfd that SetEventOnCompletion() signals, and d3d12_fence_wait_event()
 * already waits on it with sync_wait(). That is exactly the contract
 * EGL_ANDROID_native_fence_sync needs: a descriptor a poll() reports ready when
 * the GPU is done. So we register the event if it is not registered yet and
 * dup the fd out.
 *
 * The consumer only polls, never reads, so the eventfd stays readable for every
 * waiter once signalled.
 */
struct d3d12_fence *
d3d12_import_fence_fd(struct d3d12_screen *screen, int fd)
{
   struct d3d12_fence *ret = CALLOC_STRUCT(d3d12_fence);
   if (!ret)
      return NULL;

   ret->event_fd = os_dupfd_cloexec(fd);
   if (ret->event_fd < 0) {
      FREE(ret);
      return NULL;
   }

   ret->type = PIPE_FD_TYPE_NATIVE_SYNC;
   ret->event = (HANDLE)(size_t)ret->event_fd;
   ret->foreign_fd = true;
   ret->cmdqueue_fence = NULL;
   ret->value = 0;
   ret->signaled = false;

   pipe_reference_init(&ret->reference, 1);
   return ret;
}

#ifndef _WIN32
/* An opaque fd from a Vulkan semaphore. dzn exports those as DRM syncobjs on
 * the dxgdrm node, so keep the syncobj and move sync_files in and out of it.
 */
struct d3d12_fence *
d3d12_import_syncobj_fd(struct d3d12_screen *screen, int fd)
{
   if (screen->dxgdrm_fd < 0)
      return NULL;

   struct d3d12_fence *ret = CALLOC_STRUCT(d3d12_fence);
   if (!ret)
      return NULL;

   if (drmSyncobjFDToHandle(screen->dxgdrm_fd, fd, &ret->syncobj)) {
      mesa_loge("d3d12: importing a semaphore fd failed: %s", strerror(errno));
      FREE(ret);
      return NULL;
   }

   ret->type = PIPE_FD_TYPE_SYNCOBJ;
   ret->drm_fd = screen->dxgdrm_fd;
   ret->event_fd = -1;
   pipe_reference_init(&ret->reference, 1);
   return ret;
}
#endif

struct d3d12_fence *
d3d12_create_fence_raw(ID3D12Fence *fence, uint64_t value)
{
   struct d3d12_fence *ret = CALLOC_STRUCT(d3d12_fence);
   if (!ret) {
      debug_printf("CALLOC_STRUCT failed\n");
      return NULL;
   }

   ret->type = PIPE_FD_TYPE_NATIVE_SYNC;
   ret->cmdqueue_fence = fence;
   ret->value = value;
   ret->event = NULL;
   ret->event_fd = -1;
   ret->signaled = false;

   pipe_reference_init(&ret->reference, 1);
   return ret;
}

struct d3d12_fence *
d3d12_open_fence(struct d3d12_screen *screen, HANDLE handle, const void *name, pipe_fd_type type)
{
   struct d3d12_fence *ret = CALLOC_STRUCT(d3d12_fence);
   if (!ret) {
      debug_printf("CALLOC_STRUCT failed\n");
      return NULL;
   }

   assert(!!handle ^ !!name);
#ifdef _WIN32
   HANDLE handle_to_close = nullptr;
   if (name) {
      if (FAILED(screen->dev->OpenSharedHandleByName((LPCWSTR)name, GENERIC_ALL,
                                                     &handle_to_close))) {
         FREE(ret);
         return NULL;
      }
      handle = handle_to_close;
   }
#else
   if (name) {
      FREE(ret);
      return NULL;
   }
#endif

   HRESULT hr = screen->dev->OpenSharedHandle(handle, IID_PPV_ARGS(&ret->cmdqueue_fence));
#ifdef _WIN32
   if (handle_to_close)
      CloseHandle(handle_to_close);
#endif
   if (FAILED(hr) || !ret->cmdqueue_fence) {
      FREE(ret);
      return NULL;
   }

   ret->type = type;
   pipe_reference_init(&ret->reference, 1);
   return ret;
}

void
d3d12_fence_reference(struct d3d12_fence **ptr, struct d3d12_fence *fence)
{
   if (pipe_reference(&(*ptr)->reference, &fence->reference))
      destroy_fence((struct d3d12_fence *)*ptr);

   *ptr = fence;
}

void
d3d12_video_destroy_fence(struct pipe_video_codec *codec, struct pipe_fence_handle *fence)
{
   d3d12_fence_reference((struct d3d12_fence **)&fence, nullptr);
}

static void
fence_reference(struct pipe_screen *pscreen,
                struct pipe_fence_handle **pptr,
                struct pipe_fence_handle *pfence)
{
   d3d12_fence_reference((struct d3d12_fence **)pptr, d3d12_fence(pfence));
}

bool
d3d12_fence_finish(struct d3d12_fence *fence, uint64_t timeout_ns)
{
   assert(fence->type == PIPE_FD_TYPE_NATIVE_SYNC);
   if (fence->signaled)
      return true;

   if (fence->foreign_fd) {
      /* Nothing to query -- the fd is the whole fence. */
      fence->signaled = d3d12_fence_wait_event(fence->event, fence->event_fd,
                                               timeout_ns);
      return fence->signaled;
   }

   bool complete = fence->cmdqueue_fence->GetCompletedValue() >= fence->value;
   if (!complete && timeout_ns) {
      if (timeout_ns == OS_TIMEOUT_INFINITE || timeout_ns > MaxTimeoutInNs) {
         complete = SUCCEEDED(fence->cmdqueue_fence->SetEventOnCompletion(fence->value, NULL));
      } else {
         if (!d3d12_fence_ensure_event_registered(fence))
            return false;
         complete = d3d12_fence_wait_event(fence->event, fence->event_fd, timeout_ns);
      }
   }

   fence->signaled = complete;
   return complete;
}

static bool
fence_finish(struct pipe_screen *pscreen, struct pipe_context *pctx,
             struct pipe_fence_handle *pfence, uint64_t timeout_ns)
{
   if (!pfence)
      return true;

   bool ret = d3d12_fence_finish(d3d12_fence(pfence), timeout_ns);
   if (ret && pctx) {
      pctx = threaded_context_unwrap_sync(pctx);
      struct d3d12_context *ctx = d3d12_context(pctx);
      d3d12_foreach_submitted_batch(ctx, batch)
         d3d12_reset_batch(ctx, batch, 0);
   }
   return ret;
}

void
d3d12_fence_signal_impl(struct d3d12_fence *fence, ID3D12CommandQueue *queue, uint64_t value)
{
   if (fence->foreign_fd)
      return;

   if (fence->type == PIPE_FD_TYPE_NATIVE_SYNC)
      value = fence->value;
   queue->Signal(fence->cmdqueue_fence, value);
}

void
d3d12_fence_wait_impl(struct d3d12_fence *fence, ID3D12CommandQueue *queue, uint64_t value)
{
   if (fence->foreign_fd) {
      /* No ID3D12Fence to make the queue wait on, so block here instead. */
      d3d12_fence_wait_event(fence->event, fence->event_fd, OS_TIMEOUT_INFINITE);
      return;
   }

#ifndef _WIN32
   if (fence->type == PIPE_FD_TYPE_SYNCOBJ) {
      /* The signal is already submitted (binary semaphore), so the wait
       * can't deadlock.
       * shortcut: blocks the CPU like foreign_fd; use a bridge thread that
       * signals an ID3D12Fence (see dzn_queue_wait_drm_syncobj) if the stall
       * shows up in profiles. */
      int sync_file = -1;
      if (drmSyncobjExportSyncFile(fence->drm_fd, fence->syncobj, &sync_file)) {
         mesa_loge("d3d12: semaphore wait without a pending signal: %s", strerror(errno));
         return;
      }
      sync_wait(sync_file, -1);
      close(sync_file);
      return;
   }
#endif

   if (fence->type == PIPE_FD_TYPE_NATIVE_SYNC)
      value = fence->value;
   queue->Wait(fence->cmdqueue_fence, value);
}

#ifndef _WIN32
static int
fence_get_fd(struct pipe_screen *pscreen, struct pipe_fence_handle *pfence)
{
   struct d3d12_fence *fence = d3d12_fence(pfence);

   if (!fence->foreign_fd && !d3d12_fence_ensure_event_registered(fence))
      return -1;

   /* Hand out a real sync_file when the dxgdrm node is there to mint one. A
    * dup of the eventfd polls identically, but that is where the resemblance
    * stops: it fails SYNC_IOC_FILE_INFO, and drm_syncobj refuses to import it,
    * which is fatal rather than merely lossy -- Chromium's explicit-sync path
    * discards the frame when the import fails (wayland_surface.cc:444). */
   struct d3d12_screen *screen = d3d12_screen(pscreen);

   if (screen->dxgdrm_fd >= 0) {
      struct drm_dxgdrm_fence_from_eventfd args = {};
      args.eventfd = fence->event_fd;
      args.fd = -1;

      if (drmIoctl(screen->dxgdrm_fd, DRM_IOCTL_DXGDRM_FENCE_FROM_EVENTFD,
                   &args) == 0) {
         /* Only a real sync_file lets the compositor wait on the fence; an
          * eventfd dup can't be imported, so the frame-end stall in
          * d3d12_flush_cmdlist() must stay on for the fallback below. */
         util_dynarray_foreach(&fence->exported_writes, struct d3d12_bo *, bo)
            p_atomic_set(&(*bo)->explicit_sync, true);
         return args.fd;
      }
      /* Fall through: an eventfd is still better than no fence at all. */
   }

   return os_dupfd_cloexec(fence->event_fd);
}

/* Makes the syncobj signal once done, a fence that covers the work to signal
 * after. */
void
d3d12_fence_signal_syncobj(struct d3d12_screen *screen, struct d3d12_fence *fence,
                           struct d3d12_fence *done)
{
   int sync_file = done ? fence_get_fd(&screen->base, (struct pipe_fence_handle *)done) : -1;
   if (sync_file < 0 || drmSyncobjImportSyncFile(fence->drm_fd, fence->syncobj, sync_file))
      mesa_loge("d3d12: signalling a semaphore failed: %s", strerror(errno));
   if (sync_file >= 0)
      close(sync_file);
}
#endif

void
d3d12_screen_fence_init(struct pipe_screen *pscreen)
{
   pscreen->fence_reference = fence_reference;
   pscreen->fence_finish = fence_finish;
#ifndef _WIN32
   pscreen->fence_get_fd = fence_get_fd;
#endif
}
