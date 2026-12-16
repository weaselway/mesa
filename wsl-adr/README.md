# Decision records (ADR)

Each file records one decision of the weaselway Mesa fork: the context, the
decision and its consequences, including known risks. They were written after
the fact, from the commit messages, the comments in the changed code and
WEASELWAY.md. Fixes that involve no decision, such as the buffer reclaim
deadlock or the `drmGetDevices2()` count, are only in the commit history.

New decisions get the next number. A changed decision gets a new record, and
the old one gets the status "Superseded by NNNN". Records of the distribution
and of weaselwayd are in weaselway's `docs/adr`, and those of the kernel
module in dxgdrm's `docs/adr`. They are referred to as "weaselway NNNN" and
"dxgdrm NNNN". Commits are named by subject, because the stack is rebased
(see 0001).

| No. | Decision | Status |
|---|---|---|
| [0001](0001-patch-stack-on-release-branches-and-main.md) | The changes are one commit stack, on a release branch and on `main` | Accepted |
| [0002](0002-d3d12-as-swrast-target-with-dma-bufs.md) | Without a DRM node, d3d12 loads as a swrast target and still passes dma-bufs | Accepted |
| [0003](0003-shared-handles-as-dma-bufs.md) | A dma-buf from d3d12 is a D3D12 shared handle | Accepted |
| [0004](0004-exported-writes-waited-out-on-the-cpu.md) | Writes to a shared buffer are waited out on the CPU, unless the client syncs explicitly | Accepted |
| [0005](0005-fence-fds-are-sync-files-from-dxgdrm.md) | Native fence fds are sync_files made by dxgdrm, or eventfds without it | Accepted |
| [0006](0006-pipe-loader-claims-the-dxgdrm-node.md) | The pipe loader claims the dxgdrm node for d3d12 | Accepted |
| [0007](0007-software-device-reports-the-dxgdrm-node.md) | EGL's software device reports the dxgdrm render node for d3d12 | Accepted |
| [0008](0008-scanout-buffers-get-gem-handles.md) | Scanout buffers on the dxgdrm KMS node get GEM handles | Accepted |
| [0009](0009-async-readback-by-texture-to-buffer-copy.md) | `glReadPixels` into a PBO copies texture to buffer, asynchronously | Accepted |
| [0010](0010-wayland-swaps-throttle-on-frame-callbacks.md) | Wayland swaps always wait for the frame callback, for at most a second | Interval 0 superseded by 0014 |
| [0011](0011-opaque-10-bit-format.md) | The opaque 10-bit format borrows the A2 DXGI format | Accepted |
| [0012](0012-context-priorities-through-a-got-hook.md) | GPU priorities are set on dxgkrnl contexts, through a GOT hook | Accepted |
| [0013](0013-dzn-presents-through-dma-bufs.md) | dzn presents through dma-bufs from dxgdrm, synced through DRM syncobjs | Accepted |
| [0014](0014-wayland-swap-interval-0-is-unthrottled.md) | Wayland swaps at interval 0 do not wait for the frame callback | Accepted |
| [0015](0015-pipeline-state-blobs-in-a-disk-cache.md) | d3d12 keeps pipeline state blobs in a disk cache, except on NVIDIA | Accepted |
| [0016](0016-flatpak-sandbox-reaches-wsl-through-the-gl-extension.md) | In a Flatpak sandbox, Mesa reaches WSL through its GL extension | Accepted |
| [0017](0017-one-va-lock-per-process.md) | All VADisplays of a process share one lock | Accepted |
| [0018](0018-vendor-driver-libraries-stay-loaded.md) | dzn keeps the vendor driver's libraries loaded | Accepted |
| [0019](0019-provoking-vertex-through-attribute-at-vertex.md) | dzn reads flat inputs at the last vertex through attributeAtVertex | Accepted |
| [0020](0020-logic-ops-through-integer-views.md) | dzn applies logic ops through integer render target views | Accepted |
| [0021](0021-unlocks-stay-in-the-process-for-intel-video.md) | Unlocks stay in the process when Intel's video driver runs | Accepted |

## Known risks

Found while writing these records, details in the linked files:

- Clients that rely on implicit sync wait for the GPU on the CPU for every
  frame they hand to the compositor, and so does the compositor for every
  frame it flips ([0004](0004-exported-writes-waited-out-on-the-cpu.md),
  [0008](0008-scanout-buffers-get-gem-handles.md)).
- A buffer written between the same two fences as one the client syncs
  explicitly is assumed to be synced explicitly too, and can tear if it is not
  ([0004](0004-exported-writes-waited-out-on-the-cpu.md)).
- In a process that decodes video on Intel, every locked allocation stays
  mapped until it is destroyed. A process that locks many large allocations
  once could fill the window these mappings come from
  ([0021](0021-unlocks-stay-in-the-process-for-intel-video.md)).
- A d3d12 buffer handed to anything other than d3d12 cannot be used, because
  it is a shared handle, not a dma-buf
  ([0003](0003-shared-handles-as-dma-bufs.md)).
- Some changes affect every driver: the relaxed `sync_valid_fd()`
  ([0005](0005-fence-fds-are-sync-files-from-dxgdrm.md)) and the Wayland swap
  timeout ([0010](0010-wayland-swaps-throttle-on-frame-callbacks.md)), and
  the process-wide VA lock ([0017](0017-one-va-lock-per-process.md)). They
  cannot go upstream as they are.
- The software device reports the render node once any display in the
  process got a d3d12 screen, not per display
  ([0007](0007-software-device-reports-the-dxgdrm-node.md)).
- On the compositor's adapter, dzn's `OPAQUE_FD` semaphores are DRM
  syncobjs, not D3D12 shared handles, and Vulkan clients on other adapters
  still present through shm
  ([0013](0013-dzn-presents-through-dma-bufs.md)).
- GPU priorities rely on patching the GOT of `libd3d12core.so`, and stop
  working (at the default priority) if a WSL update links it differently
  ([0012](0012-context-priorities-through-a-got-hook.md)).
- The pipeline state cache key is hashed by hand from the PSO description.
  A field left out of it can load a blob made for other state, and D3D12
  does not promise to reject that
  ([0015](0015-pipeline-state-blobs-in-a-disk-cache.md)).
- In a Flatpak sandbox, `libd3d12core.so` loads WSL's libraries through a
  `dlopen` hook in its GOT, the same way as 0012
  ([0016](0016-flatpak-sandbox-reaches-wsl-through-the-gl-extension.md)).
- dzn's last-vertex mode reads the wrong vertex with a dynamic topology
  that differs from the static one, after a primitive restart in a strip, and
  for strips from a geometry shader
  ([0019](0019-provoking-vertex-through-attribute-at-vertex.md)).
- Some logic op pipelines draw without the logic op, and a logic op draw to
  an imported B8G8R8A8 or packed 16-bit image removes the device
  ([0020](0020-logic-ops-through-integer-views.md)).
- Each release branch is a separate rebase, and its commits can differ from
  those on `main` ([0001](0001-patch-stack-on-release-branches-and-main.md)).
