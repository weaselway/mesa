# 0022. The dxgdrm module is required

Status: Accepted

## Context

0002, 0005 and 0007 kept a path for running without the dxgdrm module:
d3d12 loaded as a swrast target that still passed dma-bufs, EGL's software
device reported the dxgdrm node, and fence fds fell back to eventfds, which
needed a relaxed `sync_valid_fd()`. This code sat in EGL, DRI and util, where
it affected every driver and conflicted on each rebase. weaselway does not
start a session without the module, so nothing used the path.

## Decision

- Mesa supports WSL only with the dxgdrm module loaded. The pipe loader then
  gives d3d12 the dxgdrm node (0006), and EGL treats it as a hardware device.
- The `swrast_dmabuf` display of Wayland EGL, `dri_finish_drawable()`, the
  loader changes in `dri_create_drawable()` and `drisw_init_screen()`, and
  the empty-entry skip in `sw_screen_create_vk()` are gone (0002).
- EGL's software device reports no render node again, as upstream (0007).
- `fence_get_fd()` returns -1 when dxgdrm cannot make a sync_file, and
  `sync_valid_fd()` is upstream's again (0005).
- d3d12 advertises dma-buf import and export and native fence fds only when
  it has a dxgdrm node.

## Consequences

- Without the module, d3d12 behaves like upstream Mesa: no dma-bufs, no
  `EGL_ANDROID_native_fence_sync`, and Wayland clients present through shm.
- The fork no longer changes `egldevice.c`, the DRI frontend, `sw_helper.h`
  or `libsync.h`. In EGL only the Wayland swap timeout (0014), the
  `update_buffers_if_needed()` check and the dma-buf export error handling
  remain.
