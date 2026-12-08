# CLAUDE.md — vkeng (vulkanRenderer)

C++17 Vulkan renderer. **Scope (rescoped 2026-10-31): a renderer, not a game engine foundation.** Physics, audio and scene serialization were removed as unused stubs (last present at commit 607f22d) and are out of scope. ~18k lines under `src/` and `include/vulkan-engine/`, 8 GLSL shaders. Three apps: `test_scene` (TestSceneApp), `model_viewer` (ModelViewerApp), and `rd_viewer` (RdViewerApp — loads `.rd` scene files). `Engine` owns the `Renderer`, which owns all rendering resources; an app only builds a scene and calls `renderer_->drawFrame(root, camera)`. New rendering features belong in `Renderer`, not in the apps. Architecture details live in [README.md](README.md).

## Build (primary: native Windows, since 2026-07-19)

Development migrated from WSL2 to native Windows to avoid WSL graphical issues.

- CMake: VS 2022 bundled, at `C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe` (not on PATH)
- Dependencies: vcpkg at `C:\Users\liber\vcpkg` (classic mode, glfw3 + glm installed x64-windows); Vulkan SDK 1.4.313.2 (`VULKAN_SDK` set); VMA is a git submodule

```
cmake -B build -G "Visual Studio 17 2022" -DCMAKE_TOOLCHAIN_FILE=C:/Users/liber/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build --config Debug --parallel
build\Debug\test_scene.exe
```

**WSL fallback:** Ubuntu-22.04 distro (`wsl -d Ubuntu-22.04 -u robalob` — default distro is docker-desktop, don't use it), repo copy at `~/projects/vulkanRenderer`, full toolchain installed.

**Gotchas:**
- Only `assets/rd/` and `assets/cube.obj` are tracked. The other assets have unknown licensing and stay gitignored, so copy them by hand for a new checkout; `test_scene` wants `testPNG.png`.
- New engine `.cpp` files must be registered in the `vulkan-engine` STATIC library list in `CMakeLists.txt`.

## Git

Claude commits locally on `master` at natural checkpoints (no feature branches; confirmed by the user 2026-11-16). Push to `origin` only when the user asks.

## Testing

`ctest --test-dir build -C Debug --output-on-failure` (`ctest.exe` sits beside `cmake.exe`). The 10 render tests each render a scene through `rd_viewer` or `model_viewer`, compare it with `tests/golden/`, and fail on any validation message or error. Three unit tests need no window: `unit_json`, `unit_gltf` (files that must be rejected) and `unit_gltf_oracle` (our glTF parser vs cgltf, which is test-only). After changing `tools/make_gltf_test_asset.py`, regenerate `assets/gltf/`, run `node tools/validate_gltf.js` on it (Khronos glTF Validator; one-time `npm install` described in that file, not a project dependency), and regenerate the `gltf_scene` golden. When planting bugs to prove a test can fail, restore files by writing their text back, not by copying a backup (a copy keeps its old timestamp and the build skips it), and check the clean build passes afterwards. Run it before and after rendering changes. Set `VKENG_UPDATE_GOLDENS=1` to replace the images after an intended visual change, and review them. Vulkan leaves the exact anisotropic filter to the driver, so the `texture_filtering` and `gltf_scene` goldens (both show a textured surface at a grazing angle) are tied to this GPU and driver: if those tests alone fail after a driver update (or on the WSL fallback), look at the images, then regenerate them. The tests do not cover resizing or `test_scene` (its animation depends on frame timing), so after changing swapchain or lifecycle code, also resize, minimize and close each app and check its log for `Validation:`.

## Status (verified 2026-11-16, Debug and Release)

Build passing with no warnings on Windows (MSVC Debug and Release, default warning level); all three apps run with zero validation messages, including through resize, minimize and close.

Added 2026-12-08: **glTF lights and growing material pools** (built and tested on Linux with lavapipe in a cloud session; not yet built with MSVC).
- `KHR_lights_punctual`: `GltfDocument` parses the root `extensions.KHR_lights_punctual.lights` (validated: type, non-negative intensity, positive range, 0 <= inner < outer <= pi/2) and each node's light index; `GltfSceneLoader` adds a `Light` component with intensity / pi (the engine folds pi into lights, the extension does not) and range 0 mapped to 1e6. `unit_gltf` checks the defaults and nine rejections; `unit_gltf_oracle` now compares lights and node light indices with cgltf, on the new hand-written `tests/gltf/lights.gltf` (verified it catches a planted cone-angle offset). Checked by eye on Khronos LightsPunctualLamp (not committed).
- Material descriptor pools: the first pool holds 32 sets (materials plus the fallback and shadow sets). Past `maxSets`, `vkAllocateDescriptorSets` may fail or may quietly succeed depending on the driver (lavapipe succeeds), so `Renderer::allocateFromMaterialPool` counts allocations and opens a 64-set pool when the current one is full. Checked with a 40-textured-material file. `Material::createDescriptorSet` became `writeDescriptorSet` (the renderer allocates).
- All ten render outputs were byte-identical to master's on lavapipe; no golden changes.

Added 2026-11-16: **glTF 2.0 loading (PBR stage 2).** Own strict JSON parser (`Json.cpp`) and document layer (`GltfDocument.cpp`: .gltf/.glb, external files and data URIs, every index and byte range validated, node graph checked for cycles). `GltfSceneLoader` builds SceneNodes (matrix nodes decomposed; the engine's world matrices are compared with the file's and any difference is a warning), one child node per extra primitive, sRGB base colour/emissive and linear normal/MR/occlusion textures cached per (image, colour space), flat normals when NORMAL is missing, computed tangents when TANGENT is missing, reversed winding and negated tangent w for mirrored nodes, glTF's default material. `model_viewer` opens .gltf/.glb on their own, framed on scene bounds. Verification: `unit_gltf_oracle` matches cgltf v1.15 on every accessor value, matrix, material and image hash for the generated asset (3 containers) and the Khronos samples NormalTangentMirrorTest and DamagedHelmet (in ignored `assets/gltf_samples/`, CC-BY 4.0; DamagedHelmet also CC-BY-NC 4.0); the Khronos Validator reports 0 errors on the generated asset (it found 3 missing byteStrides first); all three containers render byte-identically; NormalTangentMirrorTest renders with file tangents and with computed tangents differ by 1 pixel, while the old tangent sign changes 8% and turns spheres into dents. New render test `gltf_scene` catches 10 planted loader bugs (1.2% to 27.6% of pixels). Not covered by any test: BLEND mode, the TEXCOORD_1 and undecodable-image warning paths. Sampler settings are ignored without a warning. Shading fixes made on the way (commit `31c6ab8`): normal mapping skipped without a normal texture (the flat fallback texel decodes to 0.0039, tilting every unmapped surface ~0.3 degrees; coverage and material_grid goldens changed slightly), bitangent points toward decreasing v, double-sided back faces lit with the normal reversed (RD opts out: measured, it would change 3 RD goldens).

Added 2026-11-16: **Cook-Torrance PBR (roadmap item 1, stage 1: shading only, no glTF yet).** `shader.frag` has a Cook-Torrance branch (GGX D, Smith/Schlick-GGX G with k = (r+1)^2/8, Schlick F, F0 = mix(0.04, base, metallic), roughness clamped to >= 0.045, alpha = roughness^2) chosen per material by `MaterialFlagCookTorrance`, set from `MaterialFactors::shadingModel` (default CookTorrance). `RdSceneLoader` sets BlinnPhong: the RD format specifies Phong-style shaders and its Ka/Kd/Ks mapping is written for them, so the six RD goldens did not change. **Light units:** intensity means what a white Lambertian surface facing the light reflects (the old convention), so pi is folded into the light: diffuse is `kD * albedo` (no 1/pi) and specular is `pi * DGF / (4 NdotL NdotV)`; existing intensities keep their meaning. **Fixed on the way:** the fallback metallic-roughness texture had B = 0, which forced metallic to 0 on every untextured material whatever its factor (glTF's rule is that a missing texture is 1.0); now white in G and B. Staged so the suite refereed: fallback fix, then the PBR branch with everything still Blinn-Phong (all 8 unchanged), then the flip (only `model_viewer` and `texture_filtering` changed: the sunlit side of every object shifted slightly, at most 21/255, and the floor got ~2% darker from kD = 1 - F; ambient-only areas were unchanged). New render test `material_grid` (`model_viewer --material-grid`): gold spheres, roughness 0.1-1.0 across, metallic 1 over 0, two point lights, sun dimmed to 0.6. Verified it fails with metallic forced to 0 (12.2%), roughness forced constant (5.4%), Cook-Torrance switched off (12.7%) and dielectric specular removed (0.95%, max difference 129: dielectric highlights are physically faint, 4% spread over the lobe, so this is the weakest signal but still ~9x the threshold). `test_scene` gained `--capture` and was checked by eye. Expected look, not a bug: smooth metals are black except for highlights, because there is no environment lighting to reflect.

Added 2026-11-16: **mipmaps and anisotropic filtering.** `TextureLoader::createFromPixels` (which `load()` now calls) gives every texture a full mip chain when its format supports linear-filtered blits; `MemoryManager::uploadToImage` copies level 0, then blits each level from the one above, moving each level TRANSFER_DST -> TRANSFER_SRC -> SHADER_READ_ONLY. `Image`/`createImage` take an optional `mipLevels` (default 1: render targets must stay single-level, since an attachment view may cover only one level). `Texture`'s sampler is trilinear with `maxLod` = level count and anisotropy at `VulkanDevice::maxSamplerAnisotropy()` (the device now enables `samplerAnisotropy` when offered). New render test `texture_filtering`: `model_viewer --checker-floor`, a 1024x1024 checker tiled 8x over a 400-unit floor (`createPlane` gained `uvRepeat`). Verified it fails with mipmaps off (28.6% of pixels without anisotropy, 1.3% with it) and with anisotropy off (22.1%); this GPU gives 16x (logged at debug level when a texture loads); states compared in `docs/screenshots/texture_filtering_states.png`. Gotcha found on the way: with 2-texel squares untiled, 16x anisotropy never needed a level below 0, so the test could not see mipmaps; the texels had to get smaller. `vkeng_add_render_test` passes extra arguments after `frame` to the viewer.

Added 2026-11-16: **transparency render test** (`assets/rd/transparency.rd`, the only scene using `Opacity`). Three groups: three overlapping spheres for back-to-front sort order, glass half over a bright highlight for HDR blending, an opaque cube in front of a transparent one for the depth test. Verified that the test has teeth: reversing the transparent sort comparator fails only this test (3.3% of pixels).

Added 2026-11-16: **HDR target, bloom and a composite pass** (`rendering/PostProcess`). The scene renders into an `R16G16B16A16_SFLOAT` image; `PostProcess` runs a downsample/upsample bloom chain (Jimenez 2014: 13-tap down with a Karis average on the first step, tent-filter up with additive blending) and a composite that divides the bloom by its level count (each up pass adds, so level 0 holds one copy per level; without this, flat areas brightened ~25%), mixes it in at strength 0.15, applies exposure and ACES, and writes the swapchain. `shader.frag` no longer tone-maps. The clear colour is inverse-tone-mapped (`PostProcess::inverseTonemap`) so backgrounds stay as authored; if the ACES constants change, change both copies. Fullscreen passes draw a vertex-less triangle with their own pipelines, not `Pipeline`, which assumes mesh vertex input. With bloom at 0 the renders matched the old goldens within 1/255; the goldens were then regenerated with bloom on. All three apps verified through resize (down to 120x51), minimize and close with no validation messages. Before/after: `docs/screenshots/bloom_before_after.png` (superquadrics; left without bloom).

Added 2026-10-31 (committed in cd969f1): **rendering setup moved out of the apps.** `Renderer` now owns the render pass, pipeline manager, descriptors, uniform buffers and shadow pass, and rebuilds them itself on resize; `Engine` owns the `Renderer` and handles `requestCapture()`, so every app can capture. Path resolution moved to `core/RuntimePaths`. `HelloTriangleApp` was renamed `TestSceneApp`. Renders were byte-identical before and after.

Added 2026-07-26 (committed in 607f22d): **RD support completed to full geometry-spec coverage.**
- **Pipeline topology/polygon mode**: `PipelineConfig` gained `topology` (TriangleList/LineList/LineStrip/
  PointList) and `polygonMode` (Fill/Line/Point); `Mesh` carries its topology and the renderer picks a
  matching variant. `VulkanDevice` now queries and enables `fillModeNonSolid`/`wideLines`/`largePoints`
  (it previously enabled *no* optional features). This is what makes RD lines, points and
  `OptionBool "Wireframe"` renderable at all.
- **New primitives**: `createRdCylinder/RdCone/RdDisk/Hyperboloid/Paraboloid/BezierPatch/BezierCurve/
  LineSet/PointSet`, all z-up RD convention with partial angular extents.
- **Loader**: every remaining geometry command, `ObjectBegin`/`ObjectInstance` with `$n` parameters
  (implemented by recording the token stream and replaying it through an `RdTokenSource` interface), and
  multi-frame `FrameBegin`/`FrameEnd` parsing. `load()` now returns `RdSceneFile` (frames + display
  settings) rather than a single `RdScene`.
- **rd_viewer**: animation playback (Space/arrows) and `--capture <out.ppm> [--frame n]` headless capture.
- **Screenshots**: `docs/screenshots/rd_coverage.png`, `rd_neutron_static.png`, `rd_neutron_dynamic.png`.
- **New test scenes** (gitignored with the rest of `assets/`): `coverage.rd` (hand-written, exercises every
  command the generators don't emit), `neutron_static.rd`, `neutron_dynamic.rd` (40 frames) — the latter two
  generated from the portfolio generators via WSL g++.

Added 2026-07-26 (committed in 2096696): **material data moved out of push constants**, after auditing whether RD
support had dragged in RD-era simplifications. The audit found RD's *semantics* stayed properly inside
`RdSceneLoader`; these were the leaks, all now fixed:
- **Material data now lives in a per-frame storage buffer** (set 0, binding 1), indexed by a material index
  in `MeshPushConstants` — which is now just `modelMatrix` + index (80 of 128 bytes). `GpuMaterial` carries
  an explicit `MaterialFlagBits` bitfield. This removed a sentinel I had added (negative `emissiveFactor.w`
  meaning "unlit") *and* the pre-existing `alphaCutoff`/`pbrFactors` packing. Adding a material property no
  longer means finding a spare float component.
- **`GlobalDescriptors.hpp`**: the set-0 layout/pool/set creation the three apps each duplicated verbatim
  now has one definition, so the layout cannot drift out of sync with the shaders per-app.
- **Wireframe moved from `MaterialFactors` to `MeshRenderer`** — it is rasterizer state, not a surface
  property (glTF has no such concept); nodes sharing a material can now differ in it.
- **`Renderer::captureFrame` routes through MemoryManager/VMA** instead of hand-rolled
  `vkCreateBuffer`/`vkAllocateMemory`. Note it needs `BufferUsage::TransferDst`, not `createStagingBuffer`
  (which is TRANSFER_SRC, for uploads).
- **`createRdCylinder/RdCone/RdDisk` renamed `createCylinderZ/ConeZ/DiskZ`** — the real distinction is the
  sweep axis, not the file format that motivated them.
- **Fixed a latent `Buffer::unmap()` bug** surfaced by the capture path: host-visible buffers are created
  `VMA_ALLOCATION_CREATE_MAPPED_BIT` (persistently mapped), so `map()` is a no-op but `unmap()` still called
  `vmaUnmapMemory` → VMA assertion. Now tracked with `m_explicitlyMapped`. Nothing had called `unmap()` before.

Verified byte-identical renders before/after the refactor (`md5sum` on captured PPMs).

**Winding convention (hard-won — do not re-derive):** front faces are standard CCW, i.e. the triangle's
right-hand normal points *toward* the viewer. `glm::perspective`'s handedness flip and the
`m_projectionMatrix[1][1] *= -1` at `Camera.cpp:134` cancel out; reasoning about either one alone gets the
answer backwards. Verified by rendering shapes single-sided and looking. `PrimitiveFactory`'s
`emitGridIndices` encodes this for all swept surfaces. **Fixed 2026-11-16:** the sphere and torus
generators (`createUvSphere`, `createSuperquadricSphere`, `createTorus`, `createSuperquadricTorus`) had their
own index loops in the opposite order, so every solid sphere and torus was inside-out: back-face culling
removed the half facing the camera and the far half's inner surface showed, lit from the wrong side. It went
unnoticed because the silhouette is identical. Quick check for any closed shape: put a small opaque cube
inside it; if the cube shows, the winding is reversed. Another: light the scene from behind; correctly wound
shapes go dark facing the camera.

Added 2026-07-20 (committed since): **RD scene support** — the graphics milestone enabling the portfolio
scenes from `C:\Users\liber\projects\portfolio\rd_view` to be re-rendered in this engine:
- `RdSceneLoader` (`src/scene/RdSceneLoader.cpp`): parses `.rd` files into scene graphs. See the header
  for the lighting-model mapping (RD Ka/Kd/Ks/Specular → material slots; ambient via renderer global
  ambient with Ka≈Kd; point-light-hosting primitives get an emissive glow since RD has no emission).
- `PrimitiveFactory::createSuperquadricSphere/Torus`: RD-convention z-up superquadrics, analytic normals,
  partial sweeps. RD `Sphere`/`Torus` route through them with exponents 1.
- `rd_viewer` app + `assets/rd/*.rd` test scenes (generated from the portfolio generators via WSL g++;
  gitignored with the rest of assets/). Screenshots: `docs/screenshots/rd_superquadrics.png`, `rd_terrain.png`.
- Renderer: settable global ambient (`setAmbientColor`) and background clear color (`setClearColor`).
- **Point/spot attenuation changed** from `(1-d/range)²` to windowed inverse-square (`window²/d²`) —
  physically correct and required by the RD spec. Existing scenes' point/spot intensities read differently
  (brighter near, dimmer far); test_scene still looks fine.
- **Sync fix**: render-finished semaphores are now per swapchain image (indexed by `imageIndex`), not per
  frame in flight — fixes intermittent `VUID-vkQueueSubmit-pSignalSemaphores-00067` at startup.

Conventions worth knowing:
- RD authored colors are display-space; the loader decodes them to linear (`pow 2.2`) so the sRGB
  swapchain round-trips them. FarLight vectors point **toward** the light (rd_view/OpenGL convention,
  opposite of the RD spec text — the scenes' comments confirm rd_view behaved this way).
- Windows note: `timeout N ./app.exe` with exit 124 = healthy run; check logs for `Validation:`, the prefix the debug callback actually writes.

Fixed 2026-07-19 (committed since): `Logger::log()` null source-location crash — `std::string filename = file;` with `file == nullptr` (the LOG_* macros never pass source location); instant 0xC0000005 on MSVC debug CRT, latent on Linux.

## Known Gaps

| Gap | Severity |
|---|---|
| No image-based lighting: ambient is a flat term on the diffuse body only, so metals are dark away from their highlights | Medium |
| glTF: no animation, skins, morph targets, cameras, sparse accessors, second UV set or sampler settings; files with `extensionsRequired` are rejected. Mirroring is fixed at load time (triangles reversed), so a node given a negative scale at runtime draws inside-out | Low |
| Post-processing is bloom + tone mapping only: no auto-exposure or screen-space effects | Low |
| Transparent objects cast no shadows (the shadow pass draws opaque draws only); sorting is per object origin, so intersecting or two-sided transparent shapes can blend in the wrong order | Low |
| Bloom has no mask: a light background glows over dark object edges; debug views (normals, unlit) also go through bloom and ACES | Low |
| No MSAA | Medium |
| Shadows: first directional light only, fixed 20-unit box at the origin (`Renderer::computeLightSpaceMatrix`) | Medium |
| Instanced rendering plumbed but `CommandBuffer` always draws 1 instance | Medium |
| `EventSystem` and the fixed-timestep loop have no users now the stubs are gone | Low |
| Frustum culling per-mesh only, no hierarchical subtree rejection | Low |
| RD `Map*` texture commands parsed but not applied; `Subdivision` renders its control cage | Low |
| `Buffer.cpp:151`: debug naming pending debug utils extension | Low |

## Roadmap (priority order — rescoped to a renderer 2026-10-31)

Done: Windows smoke test, shadow sampling, RD scene support to full geometry-spec coverage, stub removal,
render regression tests, rendering setup moved out of the apps, HDR render target and bloom, mipmaps and
anisotropic filtering, Cook-Torrance shading, glTF loading (all 2026-11-16).

1. Shadows fitted to the scene
2. MSAA (the HDR target would need a resolve step)
3. glTF extras, if wanted: animation and skins, cameras, sampler settings, a second UV set, sparse accessors, KHR_texture_transform
4. Later, if wanted: image-based lighting (environment map, split-sum), auto-exposure (luminance histogram), skybox, RD texture mapping (`Map*` family + PPM loader), Catmull-Clark subdivision,
   instancing wiring, hierarchical culling

### Educational projects (added 2026-11-10)

These are **educational**: learning projects that keep the user's skills sharp, not features the
renderer needs. They are listed apart from the numbered roadmap and are not ranked against it.
Since learning is the point, explain the approach and the reasoning as the work goes, not just the result.

### Lessons learned (added 2026-11-16)

The user builds a lecture series from this work in `lessons/` (gitignored, personal; `syllabus.md` lists the lectures). After meaningful work (a feature, a bug found, a testing insight), add or extend a topic file in `lessons/lessons_learned/` and its index in that folder's `README.md`. Follow the existing files' shape: concept, what happened, how it was found, takeaways, self-check questions, where to look, plus which syllabus lecture it feeds. Write them as you go, not only at the end of a session. Don't put lecture drafts there; lectures live in `lessons/` itself.

- **Educational: progressive path tracer in Vulkan**, with a BVH acceleration structure and importance
  sampling.
- **Educational: Gaussian splatting viewer in Vulkan**, rendered in real time. The splats are trained from
  camera poses produced by the user's structure-from-motion pipeline (`C:\Users\liber\projects\3D_reconstruction`).

Fixed 2026-07-19: the washed-out look was double gamma — `shader.frag` applied `pow(1/2.2)` on top of the sRGB swapchain's hardware encoding. Removed manual gamma, added ACES tone mapping, dropped test-scene material specular 0.35→0.06. Before/after: `docs/screenshots/blown_out_look.png` vs `tonemapped_look.png`. Note: the color pipeline convention is now "shader outputs linear; swapchain encodes" — any future shader must not gamma-correct manually. Since 2026-11-16, scene shaders also must not tone-map: they write linear HDR, and `composite.frag` tone-maps.
