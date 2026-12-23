# Shader ABI between the GXM runtime (runtime/gxm) and the GXP->SPIR-V translator (shadertool)

Version 1. The translator emits a base Vulkan 1.1 SPIR-V module per GXP program,
with entry point `main` and execution model Vertex or Fragment. The runtime
implementation is in [`gxm_gxp.cpp`](gxm_gxp.cpp), [`gxm_vk_core.cpp`](gxm_vk_core.cpp),
and [`gxm_vk_draw.cpp`](gxm_vk_draw.cpp).

## 1. Identifying / loading a shader

* A GXP program (`SceGxmProgram`, magic `GXP\0`) is identified by
  `hash = FNV-1a 64-bit over bytes [0, header.size)` where `header.size` is the little-endian u32 at byte offset 8
  (documented as "size of file, ignoring padding at the end after the parameter table").
  FNV-1a 64: `h = 0xcbf29ce484222325; for each byte b: h ^= b; h *= 0x100000001b3;` printed as 16 lowercase hex digits.
  (`<hash>` below.) The runtime logs the hash of every registered program; the translator must use the same range.
* Each shader has a `<hash>.spv` module (required, raw little-endian words) and
  a `<hash>.json` reflection sidecar (see §7). The Android bootstrap sets
  `GR_SHADER_DIR` to the prepared cache. Other builds check `GR_SHADER_DIR`,
  the compile-time default (normally `shadertool/out`), then
  `<plat_data_root>/shaders`.
* If the runtime cannot load a module, it logs `missing shader <hash>`, records
  the hash in `<data_root>/missing_shaders.txt`, and skips draws that need it.
  There is no fallback shader.
* Vertex and fragment modules are independent (no combined/specialised variants). Anything that depends on the *vertex
  program's* attribute formats or on blend state is done by the runtime in fixed function (see §3, §6).

## 2. Descriptor sets and push constants (one pipeline layout for every draw)

```glsl
// set 0, binding 0 : ALL uniform data of the draw (vertex + fragment), one ring buffer, bound once per frame.
layout(std430, set = 0, binding = 0) readonly buffer GxmRing { uvec4 ring[]; };   // raw bits; bitcast as needed
// set 1: textures. Vertex stage uses bindings 16..31, fragment stage bindings 0..15.
layout(set = 1, binding = U)        uniform sampler2D   fragTex_U;     // fragment texture unit U (0..15)
layout(set = 1, binding = U)        uniform samplerCube fragCube_U;    // if the GXP sampler is a cube sampler
layout(set = 1, binding = 16 + U)   uniform sampler2D   vertTex_U;     // vertex texture unit U (0..15)
// push constants (VERTEX|FRAGMENT, 96 bytes)
layout(push_constant) uniform GxmPC {
    uint ub_base[16];   // [0..7]  vertex  slots, [8..15] fragment slots; value = base index into ring[] in VEC4 units
    vec4 fb;            // x = render scale s (default 2.0), y = 1/s, z = target width in pixels (already scaled), w = target height (scaled)
    vec4 zv;            // x = z_offset, y = z_scale (GXM viewport depth transform), zw = 0
} pc;
```

* A descriptor binding that a shader does not declare is simply unused; undeclared bindings are fine. A sampler binding
  declared as `sampler2D` gets a 2D view, `samplerCube` a cube view (the runtime decides from the GXP sampler
  parameter: `semantic_index >> 4 & 1` = cube). Unbound units get a 1x1 white dummy of the right dimension.
* Texture sampling convention: the runtime has already applied the GXM texture swizzle/format conversion, so the
  shader just samples RGBA as float. Texture v=0 is the first row of the Vita texture (same as Vulkan; no flip).
  Filtering / address modes / lod bias come from the GXM texture object (runtime builds the `VkSampler`).
  Shadow/depth textures are plain `sampler2D` returning the depth in `.r`.
* UNIFORM BUFFER SLOTS. GXM buffer index `i` (0..13 user buffers, 14 = default uniform buffer) maps to slot
  `i` for `i <= 6` and slot `7` for the default buffer (14). User buffers 7..13 are not supported (logged).
  Vertex slots are `ub_base[0..7]`, fragment slots `ub_base[8..15]`. The runtime copies, at draw time, the guest memory
  (the pointer given to `sceGxmSetVertexUniformBuffer`/reserved default buffer) into the ring and writes the
  vec4 index into `ub_base`. Slots not bound have the value 0xFFFFFFFF (shader must not read them).
  GXP "SA/PA register offset" `w` (in 32-bit words) inside buffer slot `s` is read as
  `ring[pc.ub_base[s] + (w >> 2)][w & 3]`. Parameter `resource_index` of a UNIFORM-category parameter is the word
  offset into the *default* uniform buffer (container index 14). Floats are stored as IEEE-754 bits (as the guest
  wrote them via `sceGxmSetUniformDataF`), so `uintBitsToFloat(ring[..][..])` gives the float. Half-float/int params
  are raw bits at the offsets the GXP says.
* Memory-read user buffers (skinning palettes: JSON `uniform_buffers[].memory_read = true`) have no container size in the GXP; the runtime copies exactly the JSON `words`
  (clamped to committed guest pages), falling back to 4096 words when the JSON has no entry.
* The ring is also padded: reads up to 64 KiB past a slot base never fault (but contain stale data).

## 3. Vertex stage interface

* Inputs: `layout(location = L) in <type> name;`. `L` = rank of the attribute among the program's
  ATTRIBUTE-category parameters sorted by ascending `resource_index` (0,1,2,...). (JSON `attributes[].location` must
  equal this rank.) Array attributes occupy consecutive locations.
  Type: `float`/`vec2`/`vec3`/`vec4` for param types F32/F16/C10 (and also for 8/16-bit types when the game uses a
  *normalised or scaled* format), `uint/uvec*` for U32/U16/U8, `int/ivec*` for S32/S16/S8 where the GXP
  parameter type says so. Component count = the GXP parameter `component_count`. The runtime picks the VkFormat:
  float shader inputs get UNORM/SNORM/USCALED/SSCALED/SFLOAT of the game's `SceGxmAttributeFormat`; integer shader
  inputs get UINT/SINT. Missing components follow Vulkan rules (0,0,0,1).
* Outputs (all `vec4`, smooth interpolation unless noted), fixed locations = bit index in the GXP vertex-output mask:

  | location | meaning                       | | location | meaning     |
  |----------|-------------------------------|-|----------|-------------|
  | 0        | COLOR0                        | | 3 + n    | TEXCOORDn (n = 0..9) -> locations 3..12 |
  | 1        | COLOR1                        | | builtin  | `gl_Position`, `gl_PointSize` (PSIZE), `gl_ClipDistance[0..7]` (CLIP0..7) |
  | 2        | FOG (in .x)                   | |          |             |

* `gl_Position`: write the raw GXM clip-space position **with the depth viewport transform applied**:
  `z' = (pc.zv.x + pc.zv.y * (pos.z / pos.w)) * pos.w` (so the Vulkan clip volume is z in [0,w], viewport depth 0..1).
  Do NOT flip Y: the runtime sets a negative-height Vulkan viewport reproducing GXM's window mapping exactly
  (`win_x = xOff + xScale*ndc_x`, `win_y = yOff + yScale*ndc_y`, yScale normally negative).
* Instance/vertex index: `gl_VertexIndex` -> GXM index; `gl_InstanceIndex` as-is (the runtime draws with
  `firstVertex = 0, baseVertex = 0`; the GXM index buffer values are used unchanged).
* Features guaranteed: shaderClipDistance, shaderFloat64 NOT guaranteed (don't use), 16-bit storage NOT guaranteed
  (do FP16 arithmetic in fp32; `RelaxedPrecision` decorations are fine).

## 4. Fragment stage interface

* Inputs: `layout(location = k) in vec4 ...` with the same location numbering as the vertex outputs
  (COLOR0=0, COLOR1=1, FOG=2, TEXCOORDn=3+n). Declare only the inputs the fragment GXP consumes (the vertex shader
  may write more; extra outputs are legal in Vulkan, missing ones are not: the runtime guarantees the vertex module
  writes every location the fragment module reads only if the translator declared them - if the vertex GXP lacks a
  varying, reads give undefined values; the translator should still declare it).
  `gl_FragCoord`: window position in *scaled* pixels; to get Vita pixel coordinates multiply by `pc.fb.y`.
  `gl_PointCoord` for SPRITECOORD.
* Output: `layout(location = 0) out vec4 outColor;` always `vec4` float; the runtime renders into RGBA8 UNORM targets
  (or whatever the color surface requires) and handles blending/color mask/formats. Depth replace -> `gl_FragDepth`
  (declare `DepthReplacing`). `discard` -> `OpKill` (or demote).
* The translator should not emit the GXM "fixed-function" alpha/blend; blending is in the pipeline.

## 5. What the runtime guarantees per draw

Pipeline layout: set 0 has the vertex/fragment ring SSBO; set 1 has 32 combined
image samplers and the framebuffer-fetch input attachment at binding 32.
Push constants occupy 96 bytes.
Dynamic state: viewport, scissor, depth bias, stencil compare/write mask/reference, blend constants unused.
Everything else (cull, polygon mode, depth/stencil, blend, topology, vertex layouts) is baked into pipeline objects
cached by a state hash (+ VkPipelineCache persisted to `<data_root>/pipeline_cache.bin`).

## 6. Conventions the translator can rely on

* Render target scale factor s (default 2) is applied to viewport/scissor only; shaders see scaled `gl_FragCoord`
  and `pc.fb`.
* sRGB/gamma texture modes, texture swizzles, palettes, compressed formats: decoded/handled in the runtime.
* Vertex attribute normalisation/conversion: runtime (VkFormat), see §3.
* Depth/stencil/blend/alpha-to-coverage/MSAA: runtime.

## 7. JSON sidecar (`<hash>.json`, all fields optional, extra fields ignored)

```json
{
  "hash": "0123456789abcdef", "stage": "vertex", "entry": "main",
  "attributes": [ { "name": "aPosition", "resource_index": 0, "location": 0 } ],
  "samplers":   [ { "unit": 0, "dim": "2d" } ],
  "uniform_buffers": [ { "index": 14, "words": 64 } ],
  "notes": "free text"
}
```
The runtime derives attribute locations and sampler dimensions from GXP. It
reads `fb_fetch` and `uniform_buffers` from the sidecar. Memory-read buffers use
the declared `words` size; other buffers can use `used_words` to limit the copy.
Ship the sidecar with its matching module, particularly for framebuffer fetch
and memory-read uniform buffers.

## 8. Test shaders

`runtime/gxm/test/shaders/` contains GLSL fixtures for this ABI. Before running
`gxm_test`, compile `quad.vert`, `quad.frag`, `fbfetch.frag`, `hdr_fetch.frag`,
and `hdr_dsb.frag` to adjacent `*.spv` files or to `GXM_TEST_SHADER_DIR`.
They are not checked in or built by CMake.

## 9. Implementation notes (runtime v1)
* Uniform array layout inside a buffer follows `sceGxmSetUniformDataF`: element stride = components*size, padded to 8 bytes for float
  parameters / 4 bytes otherwise (arrays of vec3 therefore have a 16-byte stride); scalars occupy a full 32-bit word.
* Env: `GR_SHADER_DIR`, `GXM_SCALE`/`GR_SCALE` (render scale, default 2), `GXM_ANISOTROPY` (0, 2, 4, 8, or 16; default 0), `GXM_VALIDATION=1`, `GXM_GPU=<index>`, `GXM_COLOR_LOAD=0` (don't load color at scene start).
* `GXM_REUSE_BLOOM_CROPS=1` (experimental, default off) reuses unchanged crops of the 768x384 bloom atlas within one scene. Full or overlapping render areas invalidate the copy. Enable `GXM_RENDER_AREA=1` if the host does not enable it already. On Android, Bloom optimization is also available in launcher Graphics and can be changed live in the game menu.

## 10. Framebuffer fetch (programmable blending) - implemented
* Fragment modules with JSON `"fb_fetch": true` (runtime fallback if no JSON: GXP flag FRAGCOLOR_USED) declare
  `layout(input_attachment_index = 0, set = 1, binding = 32) uniform subpassInput fb_in;`. Set 1 binding 32 is an INPUT_ATTACHMENT descriptor
  (fragment stage) bound to the scene's current colour attachment (layout GENERAL). Pipelines of such programs have fixed-function blending disabled
  (colour write mask kept).
* A target that has ever seen an fb_fetch draw is rendered with an "fbf" render pass variant (colour attachment layout GENERAL, subpass input attachment 0).
  The first fb_fetch draw into a target splits the scene once (end pass, LOAD-continue in the fbf variant); afterwards the hint is remembered per target.
* Device paths (logged at start: "framebuffer fetch path: ..."): **A** VK_EXT/ARM_rasterization_order_attachment_access when the device exposes it
  (Adreno/Mali): subpass flag + colour-blend flag, no barriers. **B** otherwise (e.g. NVIDIA): subpass self-dependency + a by-region
  memory barrier before every fb_fetch draw. Set `GXM_FBFETCH=B` to force path B.

### Optional dual-source variant

* A fragment shader with `fb_fetch: true` may ship `<hash>.dsb.spv` alongside
  its base module. It uses the same inputs and pipeline layout but does not
  read the input attachment. Location 0 index 0 outputs the additive term
  `X`; location 0 index 1 outputs the destination multiplier `Y`. Blending
  computes `X + dst * Y` with the existing write mask. To copy destination
  alpha, the shader outputs 0 and 1 for the respective alpha coefficients.
* A variant requires `dsb_size` in both the manifest record and sidecar and
  `dsb_sha1` in the sidecar (the first 16 lowercase hex digits of SHA-1).
  Sizes match the exact module byte count; base-only records omit all three
  receipts. The filename is derived from the hash, not from metadata.
* The runtime uses the variant only with `GXM_FBF_DSB=1`, hardware support,
  an RGBA16F target and no active guest blend equation. Otherwise it uses the
  base module, including when the optional module or pipeline fails to load.
  The fetch render pass and its descriptor layout are unchanged. Fixed-function
  precision and nonfinite results need not match the base shader bit for bit.
