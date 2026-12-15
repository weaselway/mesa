# 0020. dzn applies logic ops through integer render target views

Status: Accepted

## Context

Blender's Vulkan backend requires the `logicOp` feature. Vulkan applies a
logic op to integer and normalized color attachments, and none to float and
sRGB ones. D3D12 differs in three ways, measured on an Intel Arc 140V:

- It applies a logic op only when every render target view has an integer
  format.
- It has one logic op and one write mask for all render targets, taken from
  `RenderTarget[0]`.
- It accepts an integer view of a normalized resource of the same format
  family with fully typed format casting
  (`D3D12_OPTIONS3.CastingFullyTypedFormatSupported`). B8G8R8A8, A8 and
  the packed 16-bit formats have no integer format in their family. With
  relaxed format casting, a resource of those formats accepts
  R8G8B8A8_UINT, R8_UINT or R16_UINT views, but only if its list of
  castable formats names the view format. A view format the list lacks
  removes the device.

## Decision

- A logic op pipeline binds each normalized attachment through an integer
  view of the same size. A NIR pass converts the fragment shader's float
  outputs to the integers the hardware would write for the normalized
  format, swaps red and blue for B8G8R8A8, moves alpha to the first
  component for A8 and packs packed 16-bit formats into one component.
- The command buffer binds the integer views when a draw uses such a
  pipeline, and the attachments' own views for any other pipeline.
- Every color attachment image gets the integer format of its own format,
  and of each format in its format list, in its list of castable formats,
  where D3D12 needs it.
- Each attachment's write mask is translated to view components. Attachments
  must agree on every component they share; `RenderTarget[0]` gets the
  combined mask.
- Without the casting a format needs, the draw goes to a texture of the
  integer format. The attachment is copied to it through a buffer before the
  draw and copied back when another pipeline binds its render targets,
  before `vkCmdClearAttachments` and at the end of rendering.
  `DZN_DEBUG=logicopcopy` forces this path.
- Pipelines D3D12 cannot express draw without the logic op and log one
  warning: float or sRGB attachments mixed with others, write masks that
  conflict, a write mask naming only some components of a packed 16-bit
  format, alpha to coverage with a normalized attachment 0 (the coverage
  needs the float alpha), and multisampled attachments whose integer format
  lacks the sample count or that need the copy.
- Commits: "dzn: expose logicOp for integer attachments", "dzn: apply logic
  ops to UNORM and SNORM attachments", "dzn: apply logic ops to BGRA8, A8 and
  packed 16-bit attachments", "dzn: list the logic op view formats of all view
  formats of an image", "dzn: draw logic ops to a copy where D3D12 cannot
  cast the attachment".

## Consequences

- dzn is not conformant for the pipelines listed above. They draw as if the
  logic op were `COPY`.
- Every B8G8R8A8, A8 and packed 16-bit color attachment image has a list of
  castable formats, also swapchain and dma-buf images, so they are created
  through `CreateCommittedResource3` or `CreatePlacedResource2`.
- An imported resource has the castable formats its creator gave it. A logic
  op draw to an imported B8G8R8A8 or packed 16-bit image removes the device.
- A fragment output with a component qualifier is not reordered for
  B8G8R8A8, A8 and packed formats.
- The copy path copies the whole mip level and all layers of the view around
  every change of pipeline, which is slow. It is tested only with the debug
  flag, on hardware that can cast.
- CTS has no test with a logic op on more than one attachment. The shared op
  and mask rest on the D3D12 measurements above.
- CTS `dEQP-VK.pipeline.monolithic.logic_op*`: 400 pass, 400 skip (formats
  dzn does not support as attachments), none before. A sample of 4066 blend
  tests and 4907 format tests give the same results as before.
