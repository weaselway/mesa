# 0004. Writes to a shared buffer carry a fence in its dma-buf, unless the client syncs explicitly

Status: Accepted

## Context

A client may hand a buffer to the compositor as soon as the frame is
submitted, so the compositor needs a fence that tells it when the frame is
done. The compositor runs on its own device and queue. Without a fence it
samples frames that are still being drawn. A static page commits once, so
the torn frame stays up until something else repaints.

Exports are dma-bufs from dxgdrm that wrap the shared handle (dxgdrm ADR
0021). Their reservation object (the kernel's list of fences attached to a
dma-buf) takes fences with `DMA_BUF_IOCTL_IMPORT_SYNC_FILE`. KWin 6, mutter
44 and later, and Hyprland 0.49 and later wait for those fences before they
apply a commit. wlroots (sway) and Xwayland's glamor leave the wait to the
GL driver.

Earlier exports were plain shared handles, which carry no fences. Every
batch that wrote one was waited out on the CPU, so every `eglSwapBuffers`
on Wayland stalled until the GPU was done. glmark2 on an Arc 140V ran at
860 fps in the build scene with that wait and at 2030 fps without it.

Chromium does create a native fence. With no explicit-sync protocol it
pushes the fence into the buffer with `DMA_BUF_IOCTL_IMPORT_SYNC_FILE` and
commits. Chromium rarely submits through `pipe_context::flush`: one call
against six exported buffers over 45 seconds.

## Decision

- A buffer is marked `exported` once its handle crosses a process boundary,
  in either direction. A batch lists the exported buffers it writes in
  `exported_writes`.
- A bo keeps the dma-buf it was imported from, or the one its first export
  made. Later exports hand out a dup of it, so every consumer sees the same
  reservation object.
- `d3d12_flush_cmdlist()`, through which every submission passes, puts the
  batch's fence into the dma-buf of each such buffer as a write. The fence
  is a sync_file from dxgdrm (see 0005). If the buffer has no dma-buf, or
  the ioctl fails, it waits for the fence on the CPU instead.
- `d3d12_end_batch()` polls the dma-buf of every imported buffer the batch
  uses before it submits, and so waits for the writer's fence. This covers
  compositors that leave the wait to the driver. A compositor that waits
  itself finds the fence signalled.
- Both are skipped for buffers learned to be synced explicitly. A context
  collects the exported buffers it writes until it hands out a fence from
  `pipe_context::flush`, and the fence takes the list. If that fence is
  exported as a sync_file, its buffers are marked `explicit_sync` for good.
  This is a client that hands its acquire fence to the compositor over
  linux-drm-syncobj-v1.

## Consequences

- A client with a new Mesa on a compositor with an older Mesa can show
  unfinished frames if the compositor leaves the wait to the driver (sway,
  Xwayland's copy path). KWin, mutter and Hyprland wait for the fence
  themselves.
- The poll in `d3d12_end_batch()` blocks the CPU, since a sync_file has no
  `ID3D12Fence` behind it. A batch that reads an imported buffer it wrote
  itself waits for its own earlier batch.
- A buffer written by the same context between the same two fences as an
  explicitly synced one is marked too, and can tear if its consumer does not
  wait. Which buffer a fence goes with is only visible in the Wayland
  protocol traffic, which Mesa does not see.
- A buffer whose client stops passing fences stays marked.
- Scanout buffers on the KMS node are always waited out on the CPU (see
  0008).
