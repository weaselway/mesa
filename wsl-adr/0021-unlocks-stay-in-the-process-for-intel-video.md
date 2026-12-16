# 0021. Unlocks stay in the process when Intel's video driver runs

Status: Accepted

## Context

Intel's video driver for WSL (`libigd12dxva64.so`, seen on Arc 140V and Arc
B390) unlocks its command buffer after each submission, locks it again, and
keeps writing through the old pointer. dxgkrnl (the WSL GPU kernel driver)
counts the locks of each allocation. When the count drops to 0, it unmaps the
allocation, and the next lock maps it again wherever `mmap` finds room. If
another thread maps memory in between, the command buffer moves and the
decoder thread crashes with SIGSEGV at `libigd12dxva64.so+0x1dca34` (Arc
140V). mpv with VA-API crashed in about 3 of 70 starts. A test thread that
maps and unmaps a page every 20 µs raised that to 25 of 30.

A lock around Mesa's D3D12 calls does not help, because any `mmap` in the
process can take the freed range.

## Decision

- `intel_dxva_unlock_fix()` in `src/microsoft/common/intel_dxva_unlock.c`
  runs once per process when a d3d12 video codec is created and
  `libigd12dxva64.so` is loaded. It replaces the `D3DKMTUnlock2` slot in
  `libd3d12core.so`'s global offset table (GOT, the table of addresses a
  library calls other libraries through) with a function that returns 0.
  All unlocks in the process go through that slot, from the Intel video
  driver, the Intel GL driver, and Mesa.
- dxgkrnl then keeps each locked allocation mapped at one address until the
  allocation is destroyed. A later Lock2 returns that address without a call
  to the Windows host. Destroying an allocation unmaps it whatever its lock
  count is (`dxgallocation_stop` in the 6.18 kernel), so nothing leaks.
- Commits: "d3d12: keep allocations mapped while Intel's WSL video driver
  runs".

## Consequences

- With the test thread, mpv crashed in 0 of 30 starts. The 300 frames ffmpeg
  decoded had the same MD5 as before, and HEVC decode went from 509 to
  1120 fps, because each unlock and relock pair cost two host round trips
  plus an unmap and a map.
- An allocation that is locked once stays mapped until it is destroyed. mpv
  maps about 68 MiB of GPU memory instead of 33 MiB with
  `--vo=dmabuf-wayland`, and the same 402 MiB with `--vo=gpu`; neither grew
  over a minute. [Unverified] The window these mappings come from is the
  8 GB GPU memory range in the WSL VM's `/proc/iomem` on the test machine,
  shared by all processes. A process that locks many large allocations
  once and keeps them could fill it, and its locks would then fail.
- The Windows host sees these allocations as locked until they are
  destroyed. [Unverified] Windows may not evict or trim a locked allocation
  under memory pressure.
- The hook covers the whole process. If a process also uses a second GPU,
  its unlocks stay in the process too. That GPU's driver has not been tested
  with it.
- The kernel's lock count grows by one per relock and is 32 bits wide. It
  wraps after about 160 days of continuous decoding, which does no harm:
  only the skipped unlock path reads it.
- The real fixes belong to Intel (keep the pointer from the last lock) or
  Microsoft (keep the address stable across unlock and lock).
