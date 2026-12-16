# 0014. Wayland swaps wait for the frame callback for at most a second, and not at interval 0

Status: Accepted (replaces 0010)

## Context

A surface that is not presented gets no frame callback at all, for example a
subsurface whose parent is not mapped yet. Firefox's GTK main thread waits on
its renderer inside a draw handler, while the renderer waits in
`eglSwapBuffers` for a callback that only the main thread can bring about by
mapping the parent. Firefox never mapped its windows.

0010 also made interval 0 behave as 1, so that an unthrottled client would
not make the compositor composite, and weaselway read back and send, at the
client's render rate. Mutter now composites at most once per vblank of
dxgdrm's virtual output (dxgdrm 0019), whatever rate a client renders at.
Benchmarks that set interval 0, such as glmark2, were still capped at 60 fps.

## Decision

- The wait for a frame callback ends after one second. The callback is then
  dropped and the swap continues.
- `eglSwapBuffers` requests a frame callback only when the swap interval is
  above 0, as upstream does.

## Consequences

- Firefox maps its windows. A surface that is never presented renders at one
  frame per second.
- glmark2 on the Intel HD 630 went from 60 to about 540 fps, and the viewer
  stayed at 60 fps.
- An unthrottled client loads the GPU it shares with the compositor. Light
  clients did not slow the viewer, and neither did vkmark at 4K through dzn
  (0013). A heavy client can still slow other clients' frames, depending on
  the GPU's preemption (weaselway 0033).
- The timeout applies to every driver, not only d3d12. Apart from it, the
  Wayland EGL swap code is upstream's.
