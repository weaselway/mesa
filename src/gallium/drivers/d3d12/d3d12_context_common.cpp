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

#include "d3d12_blit.h"
#include "d3d12_cmd_signature.h"
#include "d3d12_context.h"
#ifdef HAVE_GALLIUM_D3D12_GRAPHICS
#include "d3d12_compiler.h"
#include "d3d12_compute_transforms.h"
#include "nir_to_dxil.h"
#ifdef _WIN32
#include "dxil_validator.h"
#endif
#endif // HAVE_GALLIUM_D3D12_GRAPHICS
#include "d3d12_debug.h"
#include "d3dkmt_priority.h"
#include "intel_dxva_mutex.h"
#include "intel_dxva_unlock.h"
#include "d3d12_fence.h"
#include "d3d12_format.h"
#include "d3d12_query.h"
#include "d3d12_resource.h"
#include "d3d12_root_signature.h"
#include "d3d12_screen.h"
#include "d3d12_surface.h"
#ifdef HAVE_GALLIUM_D3D12_VIDEO
#include "d3d12_video_dec.h"
#include "d3d12_video_enc.h"
#include "d3d12_video_proc.h"
#include "d3d12_video_buffer.h"
#endif
#include "indices/u_primconvert.h"
#include "util/u_atomic.h"
#include "util/u_blitter.h"
#include "util/set.h"
#include "util/u_dual_blend.h"
#include "util/u_framebuffer.h"
#include "util/u_helpers.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/u_upload_mgr.h"
#include "util/u_sample_positions.h"
#include "util/u_dl.h"
#include <dxguids/dxguids.h>
#include <string.h>
#include <utility>
#include "d3d12_interop_public.h"

#ifndef _GAMING_XBOX
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;
#endif

static void
d3d12_context_destroy(struct pipe_context *pctx)
{
   struct d3d12_context *ctx = d3d12_context(pctx);

   if (ctx->priority_manager)
   {
      struct d3d12_screen *screen = d3d12_screen(pctx->screen);
      if (ctx->priority_manager->unregister_work_queue(ctx->priority_manager, screen->cmdqueue) != 0)
      {
         debug_printf("D3D12: Failed to unregister command queue with frontend priority manager\n");
         assert(false);
      }

      mtx_destroy(&ctx->priority_manager_lock);
   }

   struct d3d12_screen *screen = d3d12_screen(pctx->screen);

#ifdef HAVE_GALLIUM_D3D12_GRAPHICS
   if ((screen->max_feature_level >= D3D_FEATURE_LEVEL_11_0) && !(ctx->flags & PIPE_CONTEXT_MEDIA_ONLY)) {
      util_blitter_destroy(ctx->blitter); // Must be called before d3d12_destroy_batch
      d3d12_unbind_context_resources(ctx);
   }
#endif // HAVE_GALLIUM_D3D12_GRAPHICS

   // Batch must be destroyed before the rest of the state objects below
   d3d12_end_batch(ctx, d3d12_current_batch(ctx));
   for (unsigned i = 0; i < ARRAY_SIZE(ctx->batches); ++i)
      d3d12_destroy_batch(ctx, &ctx->batches[i]);
   util_dynarray_foreach(&ctx->unfenced_exported_writes, struct d3d12_bo *, bo)
      d3d12_bo_unreference(*bo);
   util_dynarray_fini(&ctx->unfenced_exported_writes);
   ctx->cmdlist->Release();
   if (ctx->cmdlist2)
      ctx->cmdlist2->Release();
   if (ctx->cmdlist8)
      ctx->cmdlist8->Release();

   mtx_lock(&screen->submit_mutex);
   list_del(&ctx->context_list_entry);
   if (ctx->id != D3D12_CONTEXT_NO_ID) {
      uint16_t context_bit = (uint16_t)(1u << ctx->id);
      set_foreach(ctx->local_state_bos, entry) {
         struct d3d12_bo *bo = (struct d3d12_bo *)entry->key;
         if (bo->local_context_state_mask & context_bit) {
            d3d12_destroy_context_state_table_entry(&bo->local_context_states[ctx->id]);
            d3d12_atomic_bitmask_clear(&bo->local_context_state_mask, context_bit);
            if (bo->local_needs_resolve_state & context_bit)
               d3d12_atomic_bitmask_clear(&bo->local_needs_resolve_state, context_bit);
         }
      }
      _mesa_set_clear(ctx->local_state_bos, nullptr);
      screen->context_id_list[screen->context_id_count++] = ctx->id;
   }
   mtx_unlock(&screen->submit_mutex);

#ifdef HAVE_GALLIUM_D3D12_GRAPHICS
   if ((screen->max_feature_level >= D3D_FEATURE_LEVEL_11_0) && !(ctx->flags & PIPE_CONTEXT_MEDIA_ONLY)) {
#ifdef _WIN32
      dxil_destroy_validator(ctx->dxil_validator);
#endif // _WIN32

#ifndef _GAMING_XBOX
      if (ctx->dev_config)
         ctx->dev_config->Release();
#endif // _GAMING_XBOX

      if (ctx->timestamp_query)
         pctx->destroy_query(pctx, ctx->timestamp_query);

      util_unreference_framebuffer_state(&ctx->fb);
      d3d12_compute_pipeline_state_cache_destroy(ctx);
      d3d12_root_signature_cache_destroy(ctx);
      d3d12_cmd_signature_cache_destroy(ctx);
      d3d12_compute_transform_cache_destroy(ctx);
      d3d12_descriptor_pool_free(ctx->sampler_pool);
      d3d12_gs_variant_cache_destroy(ctx);
      d3d12_tcs_variant_cache_destroy(ctx);
      d3d12_gfx_pipeline_state_cache_destroy(ctx);
      util_primconvert_destroy(ctx->primconvert);
      util_dynarray_fini(&ctx->recently_destroyed_bos);
      if (pctx->stream_uploader)
         u_upload_destroy(pctx->stream_uploader);
      if (pctx->const_uploader)
         u_upload_destroy(pctx->const_uploader);
      if (!ctx->queries_disabled) {
         u_suballocator_destroy(&ctx->query_allocator);
      }  
   }
#endif // HAVE_GALLIUM_D3D12_GRAPHICS

   slab_destroy_child(&ctx->transfer_pool);
   slab_destroy_child(&ctx->transfer_pool_unsync);
   d3d12_context_state_table_destroy(ctx);
   mtx_destroy(&ctx->sampler_pool_mutex);

   FREE(ctx);
}

bool
d3d12_flush_cmdlist(struct d3d12_context *ctx)
{
   if (!ctx->has_commands)
      return false;

   struct d3d12_batch *batch = d3d12_current_batch(ctx);

   d3d12_end_batch(ctx, batch);

   /* A dma-buf normally carries implicit fences, so a producer may hand a buffer
    * to a compositor as soon as the frame is submitted -- the importer's own
    * rendering waits on them. Our dma-buf wraps a D3D12 shared handle, and we
    * attach no fence to it (d3d12_resource_get_handle). The compositor runs on
    * a separate device and queue, so nothing downstream can know when this
    * submission lands.
    *
    * Blocking here is what holds the frame back for a client that cannot say
    * "wait for this" any other way -- which is most of them, since the usual
    * channel is the dma-buf's own implicit fence, and we attach none.
    *
    * A client that asks for a fence does not need it. With the dxgdrm node
    * present, d3d12 fences export as real sync_files. Chromium hands its
    * acquire fence over linux-drm-syncobj-v1 where the compositor offers it
    * (mutter), and otherwise puts it into the dma-buf with
    * DMA_BUF_IOCTL_IMPORT_SYNC_FILE (niri), which works because the export is
    * a real dma-buf. Either way the compositor waits on the fence itself and
    * stalling here buys nothing but latency. The signal is learned per bo: the exported
    * bos a context writes are collected until it hands out a fence (see
    * d3d12_flush()), and exporting that fence as a sync_file marks them
    * explicit_sync. Later writes to them skip the stall. So the first frame
    * on each buffer still stalls, and buffers whose fences are never exported
    * keep stalling.
    *
    * shortcut: a bo written by the same context between the same two fences
    * as an explicitly synced one is learned as explicit too. Knowing which
    * buffer the fence went with needs the Wayland protocol traffic, which Mesa
    * does not see; revisit if such a mix shows up.
    *
    * This has to sit here rather than in d3d12_flush(): pipe_context::flush is
    * only one of the ways a command list reaches the queue, and measurement
    * showed Chromium's rendering almost never taking it (1 call against 6
    * exported buffers over a 45s session). Every submission path funnels
    * through here.
    *
    * Batches that only read exported resources -- a compositor sampling its
    * clients -- do not pay for this.
    */
   bool stall = false;
   util_dynarray_foreach(&batch->exported_writes, struct d3d12_bo *, pbo) {
      struct d3d12_bo *bo = *pbo;
      if (p_atomic_read(&bo->explicit_sync))
         continue;
      stall = true;
      bool listed = false;
      util_dynarray_foreach(&ctx->unfenced_exported_writes, struct d3d12_bo *, other)
         listed |= *other == bo;
      if (!listed) {
         d3d12_bo_reference(bo);
         util_dynarray_append(&ctx->unfenced_exported_writes, bo);
      }
   }
   /* A framebuffer on the dxgdrm KMS node is different: a compositor that
    * swaps and page-flips hands the kernel no fence, whatever it does with
    * fence fds elsewhere, so explicit_sync says nothing about it. */
   if ((stall || batch->wrote_scanout) && batch->fence)
      d3d12_fence_finish(batch->fence, OS_TIMEOUT_INFINITE);

   ctx->current_batch_idx++;
   if (ctx->current_batch_idx == ARRAY_SIZE(ctx->batches))
      ctx->current_batch_idx = 0;

   d3d12_start_batch(ctx, d3d12_current_batch(ctx));
   ctx->has_commands = false;
   return true;
}

void
d3d12_flush_cmdlist_and_wait(struct d3d12_context *ctx)
{
   struct d3d12_batch *batch = d3d12_current_batch(ctx);

   d3d12_foreach_submitted_batch(ctx, old_batch)
      d3d12_reset_batch(ctx, old_batch, OS_TIMEOUT_INFINITE);
   if (d3d12_flush_cmdlist(ctx))
      d3d12_reset_batch(ctx, batch, OS_TIMEOUT_INFINITE);
}

static void
d3d12_flush(struct pipe_context *pipe,
            struct pipe_fence_handle **fence,
            unsigned flags)
{
   struct d3d12_context *ctx = d3d12_context(pipe);
   struct d3d12_batch *batch = d3d12_current_batch(ctx);

   bool flushed = d3d12_flush_cmdlist(ctx);

   if (fence) {
      if (flushed)
         d3d12_fence_reference((struct d3d12_fence **)fence, batch->fence);
      else
         *fence = (pipe_fence_handle *)d3d12_create_fence(d3d12_screen(ctx->base.screen), false);

      /* The fence covers all writes so far; hand it the references. */
      struct d3d12_fence *f = d3d12_fence(*fence);
      if (f) {
         util_dynarray_foreach(&ctx->unfenced_exported_writes, struct d3d12_bo *, bo)
            util_dynarray_append(&f->exported_writes, *bo);
         util_dynarray_clear(&ctx->unfenced_exported_writes);
      }
   }
}

#ifdef HAVE_GALLIUM_D3D12_GRAPHICS
/* D3D12 shares only resources created in a shared heap, and GL textures are
 * not, so eglExportDMABUFImageMESA() on one failed (GtkGLArea does that every
 * frame). The frontend calls flush_resource() before a texture is shared, so
 * the texture moves to a new shared resource here, like
 * si_reallocate_texture_inplace() does on radeonsi. */
static void
d3d12_make_texture_shareable(struct d3d12_context *ctx, struct d3d12_resource *res)
{
   struct pipe_resource *pres = &res->base.b;

   const unsigned skip_binds = PIPE_BIND_SHARED | PIPE_BIND_CUSTOM | PIPE_BIND_VIDEO_DECODE_DPB |
                               PIPE_BIND_VIDEO_ENCODE_DPB;
   /* Planes of one texture share the bo, moving one of them would split it. */
   if (pres->target == PIPE_BUFFER || (pres->bind & skip_binds) || pres->nr_samples > 1 ||
       !res->bo || res->bo->imported || res->dt || res->sub_rect_src ||
       res->first_plane != pres || pres->next)
      return;

   struct pipe_resource templ = *pres;
   templ.bind |= PIPE_BIND_SHARED;
   templ.next = NULL;
   struct pipe_resource *shared = pres->screen->resource_create(pres->screen, &templ);
   if (!shared)
      return;

   for (unsigned level = 0; level <= pres->last_level; level++) {
      struct pipe_box box;
      u_box_3d(0, 0, 0, u_minify(pres->width0, level), u_minify(pres->height0, level),
               util_num_layers(pres, level), &box);
      ctx->base.resource_copy_region(&ctx->base, shared, level, 0, 0, 0, pres, level, &box);
   }

   /* The old bo stays alive for as long as the batches that use it. */
   std::swap(res->bo, d3d12_resource(shared)->bo);
   pres->bind |= PIPE_BIND_SHARED;
   p_atomic_inc(&res->generation_id);
   pipe_resource_reference(&shared, NULL);

   /* Sampler views catch up by themselves through generation_id, a bound
    * framebuffer needs to be set again.
    * shortcut: only this context's framebuffer is refreshed, others pick
    * up the new resource on their next framebuffer change. */
   bool bound = ctx->fb.zsbuf.texture == pres;
   for (unsigned i = 0; i < ctx->fb.nr_cbufs; i++)
      bound |= ctx->fb.cbufs[i].texture == pres;
   if (bound) {
      struct pipe_framebuffer_state fb = {};
      util_copy_framebuffer_state(&fb, &ctx->fb);
      ctx->base.set_framebuffer_state(&ctx->base, &fb);
      util_unreference_framebuffer_state(&fb);
   }
}
#endif // HAVE_GALLIUM_D3D12_GRAPHICS

static void
d3d12_flush_resource(struct pipe_context *pctx,
                     struct pipe_resource *pres)
{
   struct d3d12_context *ctx = d3d12_context(pctx);
   struct d3d12_resource *res = d3d12_resource(pres);

#ifdef HAVE_GALLIUM_D3D12_GRAPHICS
   d3d12_make_texture_shareable(ctx, res);
#endif

   d3d12_transition_resource_state(ctx, res,
                                   D3D12_RESOURCE_STATE_COMMON,
                                   D3D12_TRANSITION_FLAG_INVALIDATE_BINDINGS);
   d3d12_apply_resource_states(ctx, false);
   d3d12_batch_reference_resource(d3d12_current_batch(ctx), res, true);
   ctx->has_commands = true;
}

#ifndef _WIN32
static void
d3d12_create_fence_fd(struct pipe_context *pctx,
                      struct pipe_fence_handle **pfence,
                      int fd,
                      enum pipe_fd_type type)
{
   struct d3d12_screen *screen = d3d12_screen(pctx->screen);
   struct d3d12_fence *fence = NULL;

   if (type == PIPE_FD_TYPE_NATIVE_SYNC)
      fence = d3d12_import_fence_fd(screen, fd);
   else if (type == PIPE_FD_TYPE_SYNCOBJ)
      fence = d3d12_import_syncobj_fd(screen, fd);

   d3d12_fence_reference((struct d3d12_fence **)pfence, NULL);
   *pfence = (struct pipe_fence_handle *)fence;
}
#endif

static void
d3d12_signal(struct pipe_context *pipe,
             struct pipe_fence_handle *pfence,
             uint64_t value)
{
   struct d3d12_screen *screen = d3d12_screen(pipe->screen);
   struct d3d12_fence *fence = d3d12_fence(pfence);
   /* A failed import leaves no fence. */
   if (!fence)
      return;
#ifndef _WIN32
   if (fence->type == PIPE_FD_TYPE_SYNCOBJ) {
      struct pipe_fence_handle *done = NULL;
      d3d12_flush(pipe, &done, 0);
      d3d12_fence_signal_syncobj(screen, fence, d3d12_fence(done));
      d3d12_fence_reference((struct d3d12_fence **)&done, NULL);
      return;
   }
#endif
   d3d12_flush_cmdlist(d3d12_context(pipe));
   d3d12_fence_signal_impl(fence, screen->cmdqueue, value);
}

static void
d3d12_wait(struct pipe_context *pipe, struct pipe_fence_handle *pfence, uint64_t value)
{
   struct d3d12_screen *screen = d3d12_screen(pipe->screen);
   struct d3d12_fence *fence = d3d12_fence(pfence);
   if (!fence)
      return;
   d3d12_flush_cmdlist(d3d12_context(pipe));
   d3d12_fence_wait_impl(fence, screen->cmdqueue, value);
}

static void
d3d12_replace_buffer_storage(struct pipe_context *pctx,
   struct pipe_resource *pdst,
   struct pipe_resource *psrc,
   unsigned minimum_num_rebinds,
   uint64_t rebind_mask,
   uint32_t delete_buffer_id)
{
   struct d3d12_resource *dst = d3d12_resource(pdst);
   struct d3d12_resource *src = d3d12_resource(psrc);

   if (d3d12_buffer_maps_directly(pdst)) {
      /* TC maps src concurrently on the app thread (including after this runs),
       * so copying its range races/misses writes; full range is free under TC. */
      util_range_add(pdst, &dst->valid_buffer_range, 0, pdst->width0);
   }

   struct d3d12_bo *old_bo = dst->bo;
   d3d12_bo_reference(src->bo);
   dst->bo = src->bo;
   p_atomic_inc(&dst->generation_id);
#ifdef HAVE_GALLIUM_D3D12_GRAPHICS
   struct d3d12_context *ctx = d3d12_context(pctx);
   struct d3d12_screen *screen = d3d12_screen(pctx->screen);
   unsigned new_counter = (unsigned)p_atomic_inc_return(&screen->dirty_buf_counter);
   if ((screen->max_feature_level >= D3D_FEATURE_LEVEL_11_0) &&
       !(ctx->flags & PIPE_CONTEXT_MEDIA_ONLY)) {
      d3d12_rebind_buffer(ctx, dst);
      if (new_counter == ctx->last_dirty_buf_counter + 1)
         ctx->last_dirty_buf_counter = new_counter;
   }
#endif // HAVE_GALLIUM_D3D12_GRAPHICS
   d3d12_bo_unreference(old_bo);
}

static void
d3d12_memory_barrier(struct pipe_context *pctx, unsigned flags)
{
#ifdef HAVE_GALLIUM_D3D12_GRAPHICS
   struct d3d12_context *ctx = d3d12_context(pctx);
   if (flags & PIPE_BARRIER_VERTEX_BUFFER)
      ctx->state_dirty |= D3D12_DIRTY_VERTEX_BUFFERS;
   if (flags & PIPE_BARRIER_INDEX_BUFFER)
      ctx->state_dirty |= D3D12_DIRTY_INDEX_BUFFER;
   if (flags & PIPE_BARRIER_FRAMEBUFFER)
      ctx->state_dirty |= D3D12_DIRTY_FRAMEBUFFER;
   if (flags & PIPE_BARRIER_STREAMOUT_BUFFER)
      ctx->state_dirty |= D3D12_DIRTY_STREAM_OUTPUT;

   for (unsigned i = 0; i < MESA_SHADER_STAGES; ++i) {
      if (flags & PIPE_BARRIER_CONSTANT_BUFFER)
         ctx->shader_dirty[i] |= D3D12_SHADER_DIRTY_CONSTBUF;
      if (flags & PIPE_BARRIER_TEXTURE)
         ctx->shader_dirty[i] |= D3D12_SHADER_DIRTY_SAMPLER_VIEWS;
      if (flags & PIPE_BARRIER_SHADER_BUFFER)
         ctx->shader_dirty[i] |= D3D12_SHADER_DIRTY_SSBO;
      if (flags & PIPE_BARRIER_IMAGE)
         ctx->shader_dirty[i] |= D3D12_SHADER_DIRTY_IMAGE;
   }
   
   /* Indicate that UAVs shouldn't override transitions. Ignore barriers that are only
    * for UAVs or other fixed-function state that doesn't need a draw to resolve.
    */
   const unsigned ignored_barrier_flags =
      PIPE_BARRIER_IMAGE |
      PIPE_BARRIER_SHADER_BUFFER |
      PIPE_BARRIER_UPDATE |
      PIPE_BARRIER_MAPPED_BUFFER |
      PIPE_BARRIER_QUERY_BUFFER;
   d3d12_current_batch(ctx)->pending_memory_barrier = (flags & ~ignored_barrier_flags) != 0;

   struct d3d12_screen *screen = d3d12_screen(pctx->screen);
   bool use_enhanced_barriers = screen->opts12.EnhancedBarriersSupported && ctx->cmdlist8;

   /* The stateful nature of pending_memory_barrier means that we can end up unable to issue
    * appropriate resource-scope transitions to correctly order GPU work; the relevant resource
    * may end up in a read state when it was actually being written. When we can, use enhanced
    * barriers to insert the needed sync/access handling. This is best-effort.
    */
   if (use_enhanced_barriers) {
      D3D12_BARRIER_SYNC sync_after = D3D12_BARRIER_SYNC_NONE;
      D3D12_BARRIER_ACCESS access_after = (D3D12_BARRIER_ACCESS)0;

      if (flags & PIPE_BARRIER_VERTEX_BUFFER) {
         sync_after |= D3D12_BARRIER_SYNC_VERTEX_SHADING;
         access_after |= D3D12_BARRIER_ACCESS_VERTEX_BUFFER;
      }
      if (flags & PIPE_BARRIER_INDEX_BUFFER) {
         sync_after |= D3D12_BARRIER_SYNC_INDEX_INPUT;
         access_after |= D3D12_BARRIER_ACCESS_INDEX_BUFFER;
      }
      if (flags & PIPE_BARRIER_CONSTANT_BUFFER) {
         sync_after |= D3D12_BARRIER_SYNC_ALL_SHADING;
         access_after |= D3D12_BARRIER_ACCESS_CONSTANT_BUFFER;
      }
      if (flags & PIPE_BARRIER_TEXTURE) {
         sync_after |= D3D12_BARRIER_SYNC_ALL_SHADING;
         access_after |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
      }
      if (flags & (PIPE_BARRIER_IMAGE | PIPE_BARRIER_SHADER_BUFFER)) {
         sync_after |= D3D12_BARRIER_SYNC_ALL_SHADING;
         access_after |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
      }
      if (flags & PIPE_BARRIER_INDIRECT_BUFFER) {
         sync_after |= D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
         access_after |= D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
      }
      if (flags & PIPE_BARRIER_FRAMEBUFFER) {
         sync_after |= D3D12_BARRIER_SYNC_RENDER_TARGET;
         access_after |= D3D12_BARRIER_ACCESS_RENDER_TARGET;
      }
      if (flags & PIPE_BARRIER_STREAMOUT_BUFFER) {
         sync_after |= D3D12_BARRIER_SYNC_VERTEX_SHADING;
         access_after |= D3D12_BARRIER_ACCESS_STREAM_OUTPUT;
      }
      if (flags & (PIPE_BARRIER_UPDATE_BUFFER | PIPE_BARRIER_UPDATE_TEXTURE | PIPE_BARRIER_QUERY_BUFFER)) {
         sync_after |= D3D12_BARRIER_SYNC_COPY;
         access_after |= D3D12_BARRIER_ACCESS_COPY_DEST | D3D12_BARRIER_ACCESS_COPY_SOURCE;
      }

      if (sync_after != D3D12_BARRIER_SYNC_NONE) {
         D3D12_GLOBAL_BARRIER global = {};
         global.SyncBefore = D3D12_BARRIER_SYNC_ALL;
         global.SyncAfter = sync_after;
         global.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
         global.AccessAfter = access_after;

         D3D12_BARRIER_GROUP group = {};
         group.Type = D3D12_BARRIER_TYPE_GLOBAL;
         group.NumBarriers = 1;
         group.pGlobalBarriers = &global;
         ctx->cmdlist8->Barrier(1, &group);
         ctx->has_commands = true;
      }
   } else if (flags & (PIPE_BARRIER_IMAGE | PIPE_BARRIER_SHADER_BUFFER)) {
      D3D12_RESOURCE_BARRIER uavBarrier;
      uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
      uavBarrier.UAV.pResource = nullptr;
      ctx->cmdlist->ResourceBarrier(1, &uavBarrier);
      ctx->has_commands = true;
   }
#endif // HAVE_GALLIUM_D3D12_GRAPHICS
}

static void
d3d12_texture_barrier(struct pipe_context *pctx, unsigned flags)
{
   struct d3d12_context *ctx = d3d12_context(pctx);

   /* D3D doesn't really have an equivalent in the legacy barrier model. When using enhanced barriers,
    * this could be a more specific global barrier. But for now, just flush the world with an aliasing barrier. */
   D3D12_RESOURCE_BARRIER aliasingBarrier;
   aliasingBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
   aliasingBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
   aliasingBarrier.Aliasing.pResourceBefore = nullptr;
   aliasingBarrier.Aliasing.pResourceAfter = nullptr;
   ctx->cmdlist->ResourceBarrier(1, &aliasingBarrier);
   ctx->has_commands = true;
}

static enum pipe_reset_status
d3d12_get_reset_status(struct pipe_context *pctx)
{
   struct d3d12_screen *screen = d3d12_screen(pctx->screen);
   HRESULT hr = screen->dev->GetDeviceRemovedReason();
   switch (hr) {
   case DXGI_ERROR_DEVICE_HUNG:
   case DXGI_ERROR_INVALID_CALL:
      return PIPE_GUILTY_CONTEXT_RESET;
   case DXGI_ERROR_DEVICE_RESET:
      return PIPE_INNOCENT_CONTEXT_RESET;
   default:
      return SUCCEEDED(hr) ? PIPE_NO_RESET : PIPE_UNKNOWN_CONTEXT_RESET;
   }
}

#ifdef HAVE_GALLIUM_D3D12_VIDEO
struct pipe_video_codec*
d3d12_video_create_codec(struct pipe_context *context,
                         const struct pipe_video_codec *templat)
{
    intel_dxva_mutex_fix();
    intel_dxva_unlock_fix();

    if (templat->entrypoint == PIPE_VIDEO_ENTRYPOINT_ENCODE) {
        return d3d12_video_encoder_create_encoder(context, templat);
    } else if (templat->entrypoint == PIPE_VIDEO_ENTRYPOINT_BITSTREAM) {
        return d3d12_video_create_decoder(context, templat);
    } else if (templat->entrypoint == PIPE_VIDEO_ENTRYPOINT_PROCESSING) {
        return d3d12_video_processor_create(context, templat);
    } else {
        debug_printf("D3D12: Unsupported video codec entrypoint %d\n", templat->entrypoint);
        return nullptr;
    }
}
#endif

int
d3d12_context_set_queue_priority(struct d3d12_context_queue_priority_manager* manager,
                                     ID3D12CommandQueue *d3d12_queue,
                                     const uint32_t* global_priority,
                                     const uint32_t* local_priority)
{
   if (!global_priority || !local_priority)
      return -1;

   struct d3d12_context* ctx12 = d3d12_context(manager->context);
   mtx_lock(&ctx12->priority_manager_lock);
   {
      // Set the queue priority
      ComPtr<ID3D12CommandQueue1> prio_iface;
      if(FAILED(d3d12_queue->QueryInterface(IID_PPV_ARGS(&prio_iface))))
      {
         mtx_unlock(&ctx12->priority_manager_lock);
         return -1;
      }

      D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY global_priority_val = static_cast<D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY>(*global_priority);
      if(FAILED(prio_iface->SetGlobalPriority(global_priority_val)))
      {
         mtx_unlock(&ctx12->priority_manager_lock);
         return -1;
      }

      D3D12_COMMAND_QUEUE_PROCESS_PRIORITY local_priority_val = static_cast<D3D12_COMMAND_QUEUE_PROCESS_PRIORITY>(*local_priority);
      if(FAILED(prio_iface->SetProcessPriority(local_priority_val)))
      {
         mtx_unlock(&ctx12->priority_manager_lock);
         return -1;
      }
   }

   mtx_unlock(&ctx12->priority_manager_lock);
   return 0;
}

int
d3d12_context_get_queue_priority(struct d3d12_context_queue_priority_manager* manager,
                                     ID3D12CommandQueue *d3d12_queue,
                                     uint32_t *global_priority,
                                     uint32_t *local_priority)
{
   struct d3d12_context* ctx12 = d3d12_context(manager->context);

   mtx_lock(&ctx12->priority_manager_lock);
   {
      ComPtr<ID3D12CommandQueue1> prio_iface;
      if (FAILED(d3d12_queue->QueryInterface(IID_PPV_ARGS(&prio_iface))))
      {
         mtx_unlock(&ctx12->priority_manager_lock);
         return -1;
      }

      if (global_priority)
      {
         D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY global_priority_val = {};
         if (FAILED(prio_iface->GetGlobalPriority(&global_priority_val)))
         {
            mtx_unlock(&ctx12->priority_manager_lock);
            return -1;
         }
         *global_priority = static_cast<uint32_t>(global_priority_val);
      }

      if (local_priority)
      {
         D3D12_COMMAND_QUEUE_PROCESS_PRIORITY local_priority_val = {};
         if (FAILED(prio_iface->GetProcessPriority(&local_priority_val)))
         {
            mtx_unlock(&ctx12->priority_manager_lock);
            return -1;
         }
         *local_priority = static_cast<uint32_t>(local_priority_val);
      }
   }
   mtx_unlock(&ctx12->priority_manager_lock);
   return 0;
}

int
d3d12_context_set_queue_priority_manager(struct pipe_context *ctx, struct d3d12_context_queue_priority_manager *priority_manager)
{
   if (ctx && priority_manager)
   {
      struct d3d12_context *d3d12_ctx = d3d12_context(ctx);
      d3d12_ctx->priority_manager = (struct d3d12_context_queue_priority_manager*) priority_manager;

      // Validate that the frontend has set all required function pointers
      assert ( d3d12_ctx->priority_manager->register_work_queue );
      assert ( d3d12_ctx->priority_manager->unregister_work_queue );

      // Initialize the priority manager lock
      if (thrd_success != mtx_init(&d3d12_ctx->priority_manager_lock, mtx_plain))
      {
         debug_printf("D3D12: Failed to initialize context priority manager lock\n");
         return 1;
      }

      //
      // Fill the function pointers for the context queue priority manager that the frontend expects
      //

      d3d12_ctx->priority_manager->context = ctx;
      d3d12_ctx->priority_manager->set_queue_priority = d3d12_context_set_queue_priority;
      d3d12_ctx->priority_manager->get_queue_priority = d3d12_context_get_queue_priority;

      // Register the context's command queue with the frontend's priority manager
      struct d3d12_screen *screen = d3d12_screen(ctx->screen);
      if (d3d12_ctx->priority_manager->register_work_queue(d3d12_ctx->priority_manager, screen->cmdqueue) != 0)
      {
         debug_printf("D3D12: Failed to register command queue with frontend priority manager\n");
         return 1;
      }
   }

   return 0;
}

#ifdef HAVE_GALLIUM_D3D12_VIDEO
int
d3d12_video_encoder_set_max_async_queue_depth(struct pipe_context *ctx, uint32_t max_async_depth)
{
   if (max_async_depth > 8) {
      debug_printf("d3d12_video_encoder_set_max_async_queue_depth: max_async_depth must be between 1 and 8\n");
      return -1;
   }

   struct d3d12_context *d3d12_ctx = d3d12_context(ctx);
   d3d12_ctx->max_video_encoding_async_depth = max_async_depth;
   return 0;
}
#endif // HAVE_GALLIUM_D3D12_VIDEO

struct pipe_context *
d3d12_context_create(struct pipe_screen *pscreen, void *priv, unsigned flags)
{
   struct d3d12_screen *screen = d3d12_screen(pscreen);
   if (FAILED(screen->dev->GetDeviceRemovedReason())) {
      /* Attempt recovery, but this may fail */
      screen->deinit(screen);
      if (!screen->init(screen)) {
         debug_printf("D3D12: failed to reset screen\n");
         return nullptr;
      }
   }

   if ((screen->max_feature_level < D3D_FEATURE_LEVEL_11_0) &&
      !(flags & PIPE_CONTEXT_MEDIA_ONLY))
   {
      debug_printf("D3D12: Underlying screen maximum supported feature level is lower than D3D_FEATURE_LEVEL_11_0. The caller to context_create must pass PIPE_CONTEXT_MEDIA_ONLY in flags.\n");
      return NULL;
   }

#ifndef HAVE_GALLIUM_D3D12_VIDEO
   if (flags & PIPE_CONTEXT_MEDIA_ONLY)
   {
      debug_printf("D3D12: context_create passed PIPE_CONTEXT_MEDIA_ONLY in flags but no media support found.\n");
      return NULL;
   }
#endif // ifndef HAVE_GALLIUM_D3D12_VIDEO

   struct d3d12_context *ctx = CALLOC_STRUCT(d3d12_context);
   if (!ctx)
      return NULL;

   ctx->max_video_encoding_async_depth = static_cast<uint32_t>(debug_get_num_option("D3D12_VIDEO_ENC_ASYNC_DEPTH", 8));
   ctx->base.screen = pscreen;
   ctx->base.priv = priv;
   mtx_init(&ctx->sampler_pool_mutex, mtx_plain);

   ctx->base.destroy = d3d12_context_destroy;
   ctx->base.flush = d3d12_flush;
#ifndef _WIN32
   ctx->base.create_fence_fd = d3d12_create_fence_fd;
#endif
   ctx->base.flush_resource = d3d12_flush_resource;
   ctx->base.fence_server_signal = d3d12_signal;
   ctx->base.fence_server_sync = d3d12_wait;
   ctx->base.memory_barrier = d3d12_memory_barrier;
   ctx->base.texture_barrier = d3d12_texture_barrier;

   ctx->base.get_device_reset_status = d3d12_get_reset_status;
   ctx->flags = flags;

   /* All contexts of a screen share one queue, so this sets the priority of
    * the whole process. */
   if (flags & PIPE_CONTEXT_HIGH_PRIORITY)
      d3dkmt_priority_request(D3DKMT_PRIORITY_HIGH);
   else if (flags & PIPE_CONTEXT_LOW_PRIORITY)
      d3dkmt_priority_request(D3DKMT_PRIORITY_LOW);
   else
      d3dkmt_priority_request(D3DKMT_PRIORITY_MEDIUM);

   d3d12_context_resource_init(&ctx->base);
   d3d12_context_copy_init(&ctx->base);

#ifdef HAVE_GALLIUM_D3D12_VIDEO
   ctx->base.create_video_codec = d3d12_video_create_codec;
   ctx->base.create_video_buffer = d3d12_video_buffer_create;
   ctx->base.video_buffer_from_handle = d3d12_video_buffer_from_handle;
#endif

   slab_create_child(&ctx->transfer_pool, &d3d12_screen(pscreen)->transfer_pool);
   slab_create_child(&ctx->transfer_pool_unsync, &d3d12_screen(pscreen)->transfer_pool);

   d3d12_context_state_table_init(ctx);

   ctx->queries_disabled = true; // Disabled by default, re-enable if supported FL below

#ifdef HAVE_GALLIUM_D3D12_GRAPHICS
   if ((screen->max_feature_level >= D3D_FEATURE_LEVEL_11_0) && !(flags & PIPE_CONTEXT_MEDIA_ONLY)) {
#ifndef _GAMING_XBOX
      (void)screen->dev->QueryInterface(&ctx->dev_config);
#endif

      d3d12_context_blit_init(&ctx->base);

      u_suballocator_init(&ctx->so_allocator, &ctx->base, 4096, 0,
                     PIPE_USAGE_DEFAULT,
                     0, false);

      ctx->missing_dual_src_outputs = false;
      ctx->manual_depth_range = false;
      ctx->initial_api_prim = MESA_PRIM_COUNT;
      ctx->last_dirty_buf_counter = p_atomic_read(&screen->dirty_buf_counter);
      
      d3d12_compute_pipeline_state_cache_init(ctx);
      d3d12_root_signature_cache_init(ctx);
      d3d12_cmd_signature_cache_init(ctx);
      d3d12_compute_transform_cache_init(ctx);

      ctx->D3D12SerializeVersionedRootSignature =
         (PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE)util_dl_get_proc_address(screen->d3d12_mod, "D3D12SerializeVersionedRootSignature");

      ctx->base.stream_uploader = u_upload_create_default(&ctx->base);
      ctx->base.const_uploader = u_upload_create_default(&ctx->base);

      ctx->base.get_sample_position = u_default_get_sample_position;
      ctx->base.get_sample_position = u_default_get_sample_position;

     d3d12_init_graphics_context_functions(ctx);

      ctx->gfx_pipeline_state.sample_mask = ~0;

      d3d12_context_query_init(&ctx->base);
      ctx->queries_disabled = false;

      struct primconvert_config cfg = {};
      /* Omit MESA_PRIM_TRIANGLE_STRIP so primconvert expands strips to
       * triangles, avoiding D3D12 strip-cut parity/GS-ordering mismatches.
       */
      cfg.primtypes_mask = 1 << MESA_PRIM_POINTS |
                           1 << MESA_PRIM_LINES |
                           1 << MESA_PRIM_LINE_STRIP |
                           1 << MESA_PRIM_TRIANGLES;
      cfg.restart_primtypes_mask = cfg.primtypes_mask;
      cfg.fixed_prim_restart = true;
      ctx->primconvert = util_primconvert_create_config(&ctx->base, &cfg);
      if (!ctx->primconvert) {
         debug_printf("D3D12: failed to create primconvert\n");
         return NULL;
      }

      d3d12_gfx_pipeline_state_cache_init(ctx);
      d3d12_gs_variant_cache_init(ctx);
      d3d12_tcs_variant_cache_init(ctx);

      ctx->sampler_pool = d3d12_descriptor_pool_new(screen,
                                                   D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                                                   64);
      if (!ctx->sampler_pool) {
         FREE(ctx);
         return NULL;
      }
      d3d12_init_null_sampler(ctx);

      ctx->blitter = util_blitter_create(&ctx->base);
      if (!ctx->blitter)
         return NULL;

#ifdef _WIN32
         if (!(d3d12_debug & D3D12_DEBUG_EXPERIMENTAL) ||
            (d3d12_debug & D3D12_DEBUG_DISASS))
            ctx->dxil_validator = dxil_create_validator(NULL);
#endif
   }
#endif // HAVE_GALLIUM_D3D12_GRAPHICS

   ctx->submit_id = (uint64_t)p_atomic_add_return(&screen->ctx_count, 1) << 32ull;

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->batches); ++i) {
      if (!d3d12_init_batch(ctx, &ctx->batches[i])) {
         FREE(ctx);
         return NULL;
      }
   }
   d3d12_start_batch(ctx, &ctx->batches[0]);

   mtx_lock(&screen->submit_mutex);
   list_addtail(&ctx->context_list_entry, &screen->context_list);
   if (screen->context_id_count > 0)
      ctx->id = screen->context_id_list[--screen->context_id_count];
   else
      ctx->id = D3D12_CONTEXT_NO_ID;
   mtx_unlock(&screen->submit_mutex);

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->batches); ++i) {
      ctx->batches[i].ctx_id = ctx->id;
      ctx->batches[i].ctx_index = i;
   }

   if (flags & PIPE_CONTEXT_PREFER_THREADED) {
      struct pipe_context *ret = threaded_context_create(&ctx->base,
         &screen->transfer_pool,
         d3d12_replace_buffer_storage,
         NULL,
         &ctx->threaded_context);
      if (ctx->threaded_context) {
         ctx->threaded_context->bytes_replaced_limit = 1024 * 1024 * 1024; /* 1GiB */
         threaded_context_init_bytes_mapped_limit(ctx->threaded_context, 4);
      }
      return ret;
   }

   return &ctx->base;
}
