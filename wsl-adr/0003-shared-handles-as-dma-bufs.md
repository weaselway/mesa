# 0003. A dma-buf from d3d12 is a D3D12 shared handle

Status: Accepted

## Context

`WINSYS_HANDLE_TYPE_FD` maps to D3D12 `CreateSharedHandle` and
`OpenSharedHandle`. Under WSL the handle is a real fd and survives `SCM_RIGHTS`,
so it can travel wherever a dma-buf fd travels. It is not a dma-buf:
`OpenSharedHandle` recovers the layout from the resource, and stride, offset
and modifier mean nothing to it. D3D12 allows `ROW_MAJOR` only for buffers and
cross-adapter textures, so `CreateCommittedResource` rejects a 2D texture that
asks for it. `GBM_BO_USE_SCANOUT` (Chromium's `gfx::BufferUsage::SCANOUT`)
became exactly that request.

## Decision

- Exported and imported buffers are shared handles. The modifier is reported
  as `~0`, and the importer ignores stride and offset.
- `PIPE_BIND_SCANOUT` does not select a row-major layout on Linux. There is no
  display engine to read the buffer, and the importer does not see the tiling.
- `PIPE_BIND_LINEAR` does not select a row-major layout on Linux either. No
  reader sees the raw bytes: importers open the shared handle,
  `gbm_bo_map()` copies through a staging buffer, and `mmap()` on the dma-buf
  fails with `ENODEV`. Callers ask for LINEAR because dxgdrm's planes list
  only that modifier (KWin's cursor, Firefox's HDR layer compositor), and
  refusing it only failed their allocation. Earlier this flag kept its
  meaning and failed for 2D textures.
- `PIPE_RESOURCE_PARAM_STRIDE` reports the natural row stride, not the
  256-byte aligned pitch of the staging layout. The padded value sheared every
  row at widths that are not a multiple of 64 pixels.

## Consequences

- Both ends of a hand-off have to be this driver. Any other importer gets an
  fd it cannot use.
- d3d12's exports and dzn's WSI images (0013) are real dma-bufs from dxgdrm
  that wrap a shared handle (dxgdrm ADR 0021). The d3d12 importer asks
  dxgdrm for the handle first, so it also takes a plain shared handle.
- Chromium's scanout buffers and Firefox's linear buffers allocate.
- If dxgdrm ever maps the pixel memory of these buffers directly, LINEAR has
  to mean row-major again.
- A texture created without `PIPE_BIND_SHARED` cannot be exported, because
  `CreateSharedHandle` fails for it. `eglExportDMABUFImageMESA` reports this
  as `EGL_BAD_ALLOC`. It used to return success without setting the fds, and
  GTK then closed whatever its uninitialized fd array held.
- `DMA_BUF_IOCTL_IMPORT_SYNC_FILE` and the other fence ioctls work on these
  dma-bufs, which is how implicit sync works (see 0004). `mmap()` does not.
- On the dxgdrm KMS node, scanout buffers follow 0008 instead.
