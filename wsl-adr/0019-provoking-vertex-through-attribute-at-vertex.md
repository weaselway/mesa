# 0019. dzn reads flat inputs at the last vertex through attributeAtVertex

Status: Accepted

## Context

Blender's Vulkan backend requires `VK_EXT_provoking_vertex`. In
last-vertex mode, flat fragment inputs come from the last vertex of each
primitive. D3D12 always takes flat inputs from the first vertex and has no
switch for it. With barycentrics support
(`D3D12_OPTIONS3.BarycentricsSupported`), a pixel shader can read an input
of any vertex of its primitive with `attributeAtVertex`.

## Decision

- A NIR pass in the DXIL compiler turns flat input loads into
  `load_input_vertex`, which the emitter writes as `attributeAtVertex`. It
  handles float and integer inputs; the integer overload is the one DXC
  emits for `GetAttributeAtVertex` on a `uint` input.
- The vertex index is 2 for triangles and 1 for lines. In triangle strips,
  D3D12 lists odd triangles as (1, 3, 2), so the pass picks vertex 1 or 2
  by the parity of `SV_PrimitiveID`. dzn draws triangle fans as lists of
  (i + 1, i + 2, 0), so fans read vertex 1.
- The extension is exposed only with barycentrics support.
- Commits: "microsoft/compiler: read flat inputs at the provoking vertex in
  a NIR pass", "dzn: support VK_EXT_provoking_vertex".

## Consequences

- With a dynamic primitive topology, the vertex follows the pipeline's
  static topology, so it is wrong when the dynamic topology differs.
- Triangle strips with primitive restart take the parity from the primitive
  ID, which counts on across restarts. Strips that restart after an odd
  number of triangles read the wrong vertex.
- A geometry shader that emits strips gets vertex 2 for every triangle.
- d3d12 (OpenGL) changes too: its flat integer inputs used the first vertex
  under GL's last-vertex convention, and now use the last one.
- All 36 `dEQP-VK.rasterization.provoking_vertex.draw` tests pass on an
  Intel Arc 140V. CTS covers none of the gaps above.
