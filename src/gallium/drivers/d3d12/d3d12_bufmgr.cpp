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

#include "d3d12_bufmgr.h"
#include "d3d12_context.h"
#include "d3d12_fence.h"
#include "d3d12_format.h"
#include "d3d12_screen.h"

#include "pipebuffer/pb_buffer.h"
#include "pipebuffer/pb_bufmgr.h"

#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/set.h"
#include "util/u_memory.h"

#include <dxguids/dxguids.h>

struct d3d12_bufmgr {
   struct pb_manager base;

   struct d3d12_screen *screen;
};

extern const struct pb_vtbl d3d12_buffer_vtbl;

static inline struct d3d12_bufmgr *
d3d12_bufmgr(struct pb_manager *mgr)
{
   assert(mgr);

   return (struct d3d12_bufmgr *)mgr;
}

static void
describe_direct_bo(char *buf, struct d3d12_bo *ptr)
{
   sprintf(buf, "d3d12_bo<direct,%p,0x%x>", ptr->res, (unsigned)ptr->estimated_size);
}

static void
describe_suballoc_bo(char *buf, struct d3d12_bo *ptr)
{
   char res[128];
   uint64_t offset;
   d3d12_bo *base = d3d12_bo_get_base(ptr, &offset);
   describe_direct_bo(res, base);
   sprintf(buf, "d3d12_bo<suballoc<%s>,0x%x,0x%x>", res,
           (unsigned)ptr->buffer->base.size, (unsigned)offset);
}

void
d3d12_debug_describe_bo(char *buf, struct d3d12_bo *ptr)
{
   if (ptr->buffer)
      describe_suballoc_bo(buf, ptr);
   else
      describe_direct_bo(buf, ptr);
}

struct d3d12_bo *
d3d12_bo_wrap_res(struct d3d12_screen *screen, ID3D12Resource *res, enum d3d12_residency_status residency)
{
   struct d3d12_bo *bo;

   bo = MALLOC_STRUCT(d3d12_bo);
   if (!bo)
      return NULL;
   memset(bo, 0, offsetof(d3d12_bo, local_context_states));
   bo->dmabuf_fd = -1;

   D3D12_RESOURCE_DESC desc = GetDesc(res);
   unsigned array_size = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
   unsigned total_subresources = desc.MipLevels * array_size * d3d12_non_opaque_plane_count(desc.Format);
   bool supports_simultaneous_access = d3d12_resource_supports_simultaneous_access(&desc);

   pipe_reference_init(&bo->reference, 1);
   bo->screen = screen;
   bo->res = res;
   bo->unique_id = p_atomic_inc_return(&screen->resource_id_generator);
   if (!supports_simultaneous_access)
      d3d12_resource_state_init(&bo->global_state, total_subresources, false);

   bo->residency_status = residency;
   bo->last_used_timestamp = 0;
   desc.Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
   bo->estimated_size = GetResourceAllocationInfo(screen->dev, 0, 1, &desc).SizeInBytes;
   if (residency == d3d12_resident) {
      mtx_lock(&screen->submit_mutex);
      list_add(&bo->residency_list_entry, &screen->residency_list);
      mtx_unlock(&screen->submit_mutex);
   }

   return bo;
}

struct d3d12_bo *
d3d12_bo_new(struct d3d12_screen *screen, uint64_t size, const pb_desc *pb_desc)
{
   ID3D12Device *dev = screen->dev;
   ID3D12Resource *res;

   D3D12_RESOURCE_DESC res_desc;
   res_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   res_desc.Format = DXGI_FORMAT_UNKNOWN;
   res_desc.Alignment = 0;
   res_desc.Width = size;
   res_desc.Height = 1;
   res_desc.DepthOrArraySize = 1;
   res_desc.MipLevels = 1;
   res_desc.SampleDesc.Count = 1;
   res_desc.SampleDesc.Quality = 0;
   res_desc.Flags = (screen->max_feature_level >= D3D_FEATURE_LEVEL_11_0) ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
   res_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

   D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT;
   if (pb_desc->usage & PB_USAGE_CPU_READ)
      heap_type = D3D12_HEAP_TYPE_READBACK;
   else if (pb_desc->usage & PB_USAGE_CPU_WRITE)
      heap_type = D3D12_HEAP_TYPE_UPLOAD;

   D3D12_HEAP_FLAGS heap_flags = screen->support_create_not_resident ?
      D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT : D3D12_HEAP_FLAG_NONE;
   enum d3d12_residency_status init_residency = screen->support_create_not_resident ?
      d3d12_evicted : d3d12_resident;

   D3D12_HEAP_PROPERTIES heap_pris = GetCustomHeapProperties(dev, heap_type);
#ifndef _WIN32
   /* WSL maps write-combined memory so that CPU writes run at ~12 MB/s, which
    * makes every texture upload through an upload heap crawl. Write-back is
    * valid for L0 on UMA (readback heaps use it) and writes at memcpy speed.
    * Upstream only uses it with CacheCoherentUMA; a UMA GPU that does not
    * snoop CPU caches could read stale uploads. Intel iGPUs snoop.
    * TODO: find out why the Arc B390 reports UMA but not CacheCoherentUMA. */
   if (heap_type == D3D12_HEAP_TYPE_UPLOAD && screen->architecture.UMA)
      heap_pris.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
#endif
   HRESULT hres = dev->CreateCommittedResource(&heap_pris,
                                              heap_flags,
                                              &res_desc,
                                              D3D12_RESOURCE_STATE_COMMON,
                                              NULL,
                                              IID_PPV_ARGS(&res));

   if (FAILED(hres))
      return NULL;

   return d3d12_bo_wrap_res(screen, res, init_residency);
}

struct d3d12_bo *
d3d12_bo_wrap_buffer(struct d3d12_screen *screen, struct pb_buffer *buf)
{
   struct d3d12_bo *bo;

   bo = MALLOC_STRUCT(d3d12_bo);
   if (!bo)
      return NULL;
   memset(bo, 0, offsetof(d3d12_bo, local_context_states));
   bo->dmabuf_fd = -1;

   pipe_reference_init(&bo->reference, 1);
   bo->screen = screen;
   bo->buffer = buf;
   bo->unique_id = p_atomic_inc_return(&screen->resource_id_generator);
   bo->residency_status = d3d12_evicted;

   return bo;
}

/* Creating a committed resource costs a round trip to the host on WSL, and
 * GTK's GL renderer creates and frees a few dozen small offscreen textures
 * per frame (one per icon shadow in Nautilus). So idle textures are kept for
 * a while and handed out again for an identical description, the way other
 * drivers keep a bo cache. Their contents are undefined like those of a new
 * texture. */
#define TEXTURE_CACHE_MAX_SIZE (32ull << 20)
#define TEXTURE_CACHE_MAX_AGE_NS 1000000000ll

struct d3d12_texture_cache_entry {
   struct list_head link;
   ID3D12Resource *res;
   D3D12_RESOURCE_DESC desc;
   enum pipe_format format;
   struct d3d12_resource_state state;
   enum d3d12_residency_status residency;
   uint64_t size;
   int64_t time;
};

static void
texture_cache_release_locked(struct d3d12_screen *screen, struct d3d12_texture_cache_entry *entry)
{
   list_del(&entry->link);
   screen->texture_cache_size -= entry->size;
   d3d12_resource_state_cleanup(&entry->state);
   entry->res->Release();
   FREE(entry);
}

static void
texture_cache_prune_locked(struct d3d12_screen *screen, int64_t now)
{
   list_for_each_entry_safe(struct d3d12_texture_cache_entry, entry, &screen->texture_cache, link) {
      if (screen->texture_cache_size <= TEXTURE_CACHE_MAX_SIZE &&
          now - entry->time < TEXTURE_CACHE_MAX_AGE_NS)
         break;
      texture_cache_release_locked(screen, entry);
   }
}

/* Takes over the resource and its state from a dying bo. The bo's last
 * reference is gone, so no batch uses the resource any more. */
static bool
texture_cache_put(struct d3d12_bo *bo)
{
   struct d3d12_screen *screen = bo->screen;

   if (bo->cache_format == PIPE_FORMAT_NONE || bo->exported || bo->scanout || bo->imported ||
       bo->estimated_size > TEXTURE_CACHE_MAX_SIZE / 4)
      return false;

   struct d3d12_texture_cache_entry *entry = CALLOC_STRUCT(d3d12_texture_cache_entry);
   if (!entry)
      return false;

   entry->res = bo->res;
   entry->desc = GetDesc(bo->res);
   entry->format = bo->cache_format;
   entry->state = bo->global_state;
   memset(&bo->global_state, 0, sizeof(bo->global_state));
   entry->residency = bo->residency_status;
   entry->size = bo->estimated_size;
   entry->time = os_time_get_nano();

   mtx_lock(&screen->texture_cache_lock);
   list_addtail(&entry->link, &screen->texture_cache);
   screen->texture_cache_size += entry->size;
   texture_cache_prune_locked(screen, entry->time);
   mtx_unlock(&screen->texture_cache_lock);
   return true;
}

static bool
texture_desc_equal(const D3D12_RESOURCE_DESC *a, const D3D12_RESOURCE_DESC *b)
{
   /* Alignment is left out: GetDesc() may report the one actually used. */
   return a->Dimension == b->Dimension && a->Width == b->Width && a->Height == b->Height &&
          a->DepthOrArraySize == b->DepthOrArraySize && a->MipLevels == b->MipLevels &&
          a->Format == b->Format && a->SampleDesc.Count == b->SampleDesc.Count &&
          a->SampleDesc.Quality == b->SampleDesc.Quality && a->Layout == b->Layout &&
          a->Flags == b->Flags;
}

struct d3d12_bo *
d3d12_texture_cache_get(struct d3d12_screen *screen, const D3D12_RESOURCE_DESC *desc,
                        enum pipe_format format)
{
   struct d3d12_texture_cache_entry *found = NULL;

   mtx_lock(&screen->texture_cache_lock);
   texture_cache_prune_locked(screen, os_time_get_nano());
   list_for_each_entry_rev(struct d3d12_texture_cache_entry, entry, &screen->texture_cache, link) {
      if (entry->format == format && texture_desc_equal(&entry->desc, desc)) {
         found = entry;
         list_del(&entry->link);
         screen->texture_cache_size -= entry->size;
         break;
      }
   }
   mtx_unlock(&screen->texture_cache_lock);

   if (!found)
      return NULL;

   struct d3d12_bo *bo = d3d12_bo_wrap_res(screen, found->res, found->residency);
   if (!bo) {
      d3d12_resource_state_cleanup(&found->state);
      found->res->Release();
      FREE(found);
      return NULL;
   }

   /* The state the resource was left in, not the COMMON of a new one. */
   d3d12_resource_state_cleanup(&bo->global_state);
   bo->global_state = found->state;
   bo->cache_format = format;
   FREE(found);
   return bo;
}

bool
d3d12_texture_cache_clear(struct d3d12_screen *screen)
{
   mtx_lock(&screen->texture_cache_lock);
   bool had_entries = !list_is_empty(&screen->texture_cache);
   list_for_each_entry_safe(struct d3d12_texture_cache_entry, entry, &screen->texture_cache, link)
      texture_cache_release_locked(screen, entry);
   mtx_unlock(&screen->texture_cache_lock);
   return had_entries;
}

void
d3d12_bo_unreference(struct d3d12_bo *bo)
{
   if (bo == NULL)
      return;

   assert(pipe_is_referenced(&bo->reference));

   if (pipe_reference_described(&bo->reference, NULL,
                                (debug_reference_descriptor)
                                d3d12_debug_describe_bo)) {
      if (bo->buffer)
         pb_reference(&bo->buffer, NULL);
#ifndef _WIN32
      if (bo->dmabuf_fd >= 0)
         close(bo->dmabuf_fd);
#endif

      mtx_lock(&bo->screen->submit_mutex);

      if (bo->residency_status == d3d12_resident)
         list_del(&bo->residency_list_entry);

      /* MSVC's offsetof fails when the name is ambiguous between struct and function */
      typedef struct d3d12_context d3d12_context_type;
      list_for_each_entry(d3d12_context_type, ctx, &bo->screen->context_list, context_list_entry) {
         if (ctx->id == D3D12_CONTEXT_NO_ID) {
            util_dynarray_append_typed(&ctx->recently_destroyed_bos, uint64_t, bo->unique_id);
         } else if (bo->local_context_state_mask & (1u << ctx->id)) {
            _mesa_set_remove_key(ctx->local_state_bos, bo);
         }
      }

      mtx_unlock(&bo->screen->submit_mutex);

      if (!bo->res || !texture_cache_put(bo)) {
         d3d12_resource_state_cleanup(&bo->global_state);
         if (bo->res)
            bo->res->Release();
      }

      uint64_t mask = bo->local_context_state_mask;
      while (mask) {
         int ctxid = u_bit_scan64(&mask);
         d3d12_destroy_context_state_table_entry(&bo->local_context_states[ctxid]);
      }

      FREE(bo);
   }
}

bool
d3d12_screen_reclaim_completed(struct d3d12_screen *screen)
{
   uint64_t completed = screen->fence->GetCompletedValue();
   struct list_head retired;
   list_inithead(&retired);

   mtx_lock(&screen->pending_free_lock);
   list_for_each_entry_safe(struct d3d12_pending_free_entry, entry,
                            &screen->pending_free_list, link) {
      if (entry->fence_value > completed)
         break;
      list_del(&entry->link);
      list_addtail(&entry->link, &retired);
   }
   mtx_unlock(&screen->pending_free_lock);

   bool dropped = !list_is_empty(&retired);
   list_for_each_entry_safe(struct d3d12_pending_free_entry, entry, &retired, link) {
      d3d12_bo_unreference(entry->bo);
      FREE(entry);
   }
   return dropped;
}

bool
d3d12_screen_reclaim_one(struct d3d12_screen *screen)
{
   uint64_t target = 0;
   bool have_target = false;

   mtx_lock(&screen->pending_free_lock);
   if (!list_is_empty(&screen->pending_free_list)) {
      struct d3d12_pending_free_entry *head =
         list_first_entry(&screen->pending_free_list,
                          struct d3d12_pending_free_entry, link);
      target = head->fence_value;
      have_target = true;
   }
   mtx_unlock(&screen->pending_free_lock);

   if (!have_target)
      return false;

   if (screen->fence->GetCompletedValue() < target &&
       FAILED(screen->fence->SetEventOnCompletion(target, nullptr))) {
      debug_printf("D3D12: failed to wait for pending resource reclamation\n");
      return false;
   }

   d3d12_screen_reclaim_completed(screen);
   return true;
}

void *
d3d12_bo_map(struct d3d12_bo *bo, D3D12_RANGE *range)
{
   struct d3d12_bo *base_bo;
   D3D12_RANGE offset_range = {0, 0};
   uint64_t offset;
   void *ptr;

   base_bo = d3d12_bo_get_base(bo, &offset);

   if (!range || range->Begin >= range->End) {
      offset_range.Begin = static_cast<size_t>(offset);
      offset_range.End = static_cast<size_t>(offset + d3d12_bo_get_size(bo));
      range = &offset_range;
   } else {
      offset_range.Begin = static_cast<size_t>(range->Begin + offset);
      offset_range.End = static_cast<size_t>(range->End + offset);
      range = &offset_range;
   }

   if (FAILED(base_bo->res->Map(0, range, &ptr)))
      return NULL;

   return (uint8_t *)ptr + (range ? range->Begin : 0);
}

void
d3d12_bo_unmap(struct d3d12_bo *bo, D3D12_RANGE *range)
{
   struct d3d12_bo *base_bo;
   D3D12_RANGE offset_range = {0, 0};
   uint64_t offset;

   base_bo = d3d12_bo_get_base(bo, &offset);

   if (!range || range->Begin >= range->End) {
      offset_range.Begin = static_cast<size_t>(offset);
      offset_range.End = static_cast<size_t>(offset + d3d12_bo_get_size(bo));
      range = &offset_range;
   } else {
      offset_range.Begin = static_cast<size_t>(range->Begin + offset);
      offset_range.End = static_cast<size_t>(range->End + offset);
      range = &offset_range;
   }

   base_bo->res->Unmap(0, range);
}

static void
d3d12_buffer_destroy(void *winsys, struct pb_buffer *pbuf)
{
   struct d3d12_buffer *buf = d3d12_buffer(pbuf);

   if (buf->map)
      d3d12_bo_unmap(buf->bo, &buf->range);
   d3d12_bo_unreference(buf->bo);
   FREE(buf);
}

static void *
d3d12_buffer_map(struct pb_buffer *pbuf,
                 enum pb_usage_flags flags,
                 void *flush_ctx)
{
   return d3d12_buffer(pbuf)->map;
}

static void
d3d12_buffer_unmap(struct pb_buffer *pbuf)
{
}

static void
d3d12_buffer_get_base_buffer(struct pb_buffer *buf,
                             struct pb_buffer **base_buf,
                             pb_size *offset)
{
   *base_buf = buf;
   *offset = 0;
}

static enum pipe_error
d3d12_buffer_validate(struct pb_buffer *pbuf,
                      struct pb_validate *vl,
                      enum pb_usage_flags flags )
{
   /* Always pinned */
   return PIPE_OK;
}

static void
d3d12_buffer_fence(struct pb_buffer *pbuf,
                   struct pipe_fence_handle *fence)
{
   if (!fence)
      return;
   struct d3d12_buffer *buf = d3d12_buffer(pbuf);
   struct d3d12_fence *f = d3d12_fence(fence);
   uint64_t offset;
   struct d3d12_bo *base = d3d12_bo_get_base(buf->bo, &offset);
   if (f->cmdqueue_fence != base->screen->fence)
      return;
   if (f->value > base->last_used_fence)
      base->last_used_fence = f->value;
}

const struct pb_vtbl d3d12_buffer_vtbl = {
   d3d12_buffer_destroy,
   d3d12_buffer_map,
   d3d12_buffer_unmap,
   d3d12_buffer_validate,
   d3d12_buffer_fence,
   d3d12_buffer_get_base_buffer
};

static struct pb_buffer *
d3d12_bufmgr_create_buffer(struct pb_manager *pmgr,
                           pb_size size,
                           const struct pb_desc *pb_desc)
{
   struct d3d12_bufmgr *mgr = d3d12_bufmgr(pmgr);
   struct d3d12_buffer *buf;

   buf = CALLOC_STRUCT(d3d12_buffer);
   if (!buf)
      return NULL;

   pipe_reference_init(&buf->base.base.reference, 1);
   buf->base.base.alignment_log2 = static_cast<uint8_t>(util_logbase2(pb_desc->alignment));
   buf->base.base.usage = static_cast<uint16_t>(pb_desc->usage);
   buf->base.vtbl = &d3d12_buffer_vtbl;
   buf->base.base.size = size;
   buf->range.Begin = 0;
   buf->range.End = static_cast<size_t>(size);

   buf->bo = d3d12_bo_new(mgr->screen, size, pb_desc);
   if (!buf->bo) {
      FREE(buf);
      return NULL;
   }

   if (pb_desc->usage & PB_USAGE_CPU_READ_WRITE) {
      buf->map = d3d12_bo_map(buf->bo, &buf->range);
      if (!buf->map) {
         d3d12_bo_unreference(buf->bo);
         FREE(buf);
         return NULL;
      }
   }

   return &buf->base;
}

static void
d3d12_bufmgr_flush(struct pb_manager *mgr)
{
   /* No-op */
}

static void
d3d12_bufmgr_destroy(struct pb_manager *_mgr)
{
   struct d3d12_bufmgr *mgr = d3d12_bufmgr(_mgr);
   FREE(mgr);
}

static bool
d3d12_bufmgr_is_buffer_busy(struct pb_manager *_mgr, struct pb_buffer *_buf)
{
   struct d3d12_bufmgr *mgr = d3d12_bufmgr(_mgr);
   struct d3d12_buffer *buf = d3d12_buffer(_buf);
   uint64_t offset;
   struct d3d12_bo *base = d3d12_bo_get_base(buf->bo, &offset);
   return base->last_used_fence > mgr->screen->fence->GetCompletedValue();
}

struct pb_manager *
d3d12_bufmgr_create(struct d3d12_screen *screen)
{
   struct d3d12_bufmgr *mgr;

   mgr = CALLOC_STRUCT(d3d12_bufmgr);
   if (!mgr)
      return NULL;

   mgr->base.destroy = d3d12_bufmgr_destroy;
   mgr->base.create_buffer = d3d12_bufmgr_create_buffer;
   mgr->base.flush = d3d12_bufmgr_flush;
   mgr->base.is_buffer_busy = d3d12_bufmgr_is_buffer_busy;

   mgr->screen = screen;

   return &mgr->base;
}
