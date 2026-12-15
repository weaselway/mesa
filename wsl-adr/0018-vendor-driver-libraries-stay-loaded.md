# 0018. dzn keeps the vendor driver's libraries loaded

Status: Accepted

## Context

When a Vulkan instance goes away, dzn releases its D3D12 devices, and
`libd3d12core.so` unloads the vendor driver from the WSL driver store
(`/usr/lib/wsl/drivers/<driver>/`). Intel's driver loads its shader compiler
`libigc.so`, which needs Intel's own `libLLVM-14.so`. glibc never unloads
`libLLVM-14.so`, because it defines `GNU_UNIQUE` symbols. So
`libigc.so` unloads, and LLVM keeps the command-line options it registered.

A program that creates a second Vulkan instance loads `libigc.so` again. Its
constructors register the same options a second time, and LLVM aborts with
"Option 'force-reset-needs-stoc-rq' registered more than once". Blender's
Vulkan backend does this at startup: it probes Vulkan with one instance and
then creates the one it draws with.

## Decision

- After dzn creates a D3D12 device, `wsl_pin_vendor_drivers()` in
  `src/microsoft/common/wsl_got.c` marks every loaded library whose path
  contains `/wsl/drivers/` as `RTLD_NODELETE`. The path match covers all
  vendors and the driver store's copy in a Flatpak sandbox (0016).
- d3d12 (OpenGL, VA-API) does not call it. A process that creates and
  terminates an EGL display three times loads `libigc.so` only once.
- Commits: "dzn: keep the vendor driver's libraries loaded on WSL".

## Consequences

- The vendor driver stays mapped until the process exits, also after its
  last Vulkan instance is gone.
- Libraries the driver loads after device creation, such as the video
  libraries, are not pinned.
- This does not help with a second, shared LLVM in the process. nixpkgs
  Blender links `libLLVM.so.19.1` and `libclang-cpp.so.19.1`, and Intel's
  LLVM 14 binds to their symbols and crashes when it compiles shaders. Only
  the program can fix that, by linking LLVM statically with hidden symbols,
  like Blender's official builds.
