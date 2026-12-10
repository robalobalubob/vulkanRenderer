# vkeng

A C++17 real-time **Vulkan renderer**. Features a multi-pipeline material system, component-based scene graph, shadow mapping, frustum culling, and a loader that re-renders RD scene files.

![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)
![Vulkan](https://img.shields.io/badge/Vulkan-1.2%2B-red)
![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20Windows-lightgrey)

## Scope

This project is a renderer, and its work goes into image quality and the rendering architecture. Gameplay systems such as physics, audio and scene saving are out of scope.

## Features

### **glTF 2.0 Loading**
- **Own parser**: a strict JSON parser (`Json.cpp`) and a glTF document layer (`GltfDocument.cpp`) for `.gltf` and `.glb` files, with external files or base64 data URIs. Every index and byte range is validated, and errors name the element, e.g. `accessors[3]: elements run past the end of bufferView 1`
- **Checked against cgltf**: `gltf_oracle_test` loads each file with our parser and with cgltf (used only in that test) and compares every accessor value, node matrix, material and image. It matches on the generated test asset and on the Khronos samples NormalTangentMirrorTest and DamagedHelmet
- **Scene building** (`GltfSceneLoader`): nodes with their transforms (including shear from rotated children of non-uniformly scaled parents), one child node per extra primitive, sRGB base colour and emissive textures, linear normal / metallic-roughness / occlusion textures, alpha modes, double-sided materials, flat normals when a file has none, computed tangents when it has none, reversed winding for mirrored nodes, glTF's default material
- **Not supported yet**: animation, skins, morph targets, cameras, lights (`KHR_lights_punctual`), sparse accessors, a second UV set, sampler wrap/filter settings (always repeat + trilinear, glTF's defaults), draw modes other than triangles (skipped with a warning). Files that list anything in `extensionsRequired` are rejected with a clear message
- **Test asset**: `tools/make_gltf_test_asset.py` generates `assets/gltf/test_scene` in all three containers; the Khronos glTF Validator (`tools/validate_gltf.js`) reports no errors on them. The `gltf_scene` render test covers interleaved and shared accessors, three index widths, normalized attributes, a matrix node, shear, mirroring, two primitives in one mesh, sRGB and linear textures, supplied and computed tangents, alpha mask, a double-sided back face, and a primitive with no normals, indices or material. Not covered by any test yet: BLEND mode, and the warning paths (a second UV set, an undecodable image). Sampler settings and optional extensions are ignored; extensions get a warning, samplers don't

### **Material System**
- **5 texture slots following glTF conventions**: base color, normal, metallic-roughness, occlusion, emissive
- **Normal mapping**: TBN matrix computed per-vertex, tangent-space normals applied in the fragment shader. The bitangent is `cross(N, T) * w` and points image-up (toward decreasing v), as in glTF; checked against Khronos's NormalTangentMirrorTest. Materials without a normal texture skip normal mapping (the flat fallback texel decodes to 0.0039, not 0)
- **Double-sided materials** draw back faces and, as glTF requires, light them with the normal reversed (`MaterialFactors::flipBackFaceNormals`; RD materials turn it off)
- **Metallic-roughness PBR** (glTF's model): `metallicFactor` and `roughnessFactor`, multiplied by the metallic-roughness texture (G = roughness, B = metallic). `MaterialFactors::shadingModel` picks Cook-Torrance (default) or Blinn-Phong, which uses `specularColor` and `shininess`
- **Fallback textures**: 1x1 white (base color/occlusion/emissive), flat normal (128,128,255), and a white metallic-roughness texture (so an untextured material uses its factors unchanged)
- **Mipmaps**: every loaded texture gets a full mip chain, built on upload by linear-filtered blits (`MemoryManager::uploadToImage`); samplers are trilinear
- **Anisotropic filtering**: at the device's maximum (16x on desktop GPUs), so textures seen at grazing angles stay sharp without shimmering. Before/after: `docs/screenshots/texture_filtering_states.png`
- **Alpha modes**: Opaque, AlphaMask (shader discard below cutoff), AlphaBlend (depth write disabled, sorted back-to-front)

### **Multi-Pipeline Rendering**
- **PipelineManager**: caches pipeline variants keyed by blend mode, cull mode, depth state, and shader paths
- **Deferred draw call collection**: opaque and transparent queues, transparent draws sorted back-to-front
- **Disk-persistent pipeline cache**: `VkPipelineCache` loaded on startup, saved on shutdown
- **Shadow pass**: depth-only render pass with front-face culling, light-space matrix, shadow map sampler
- **Shadow mapping**: 3x3 PCF sampling with slope-scaled bias, applied to the first directional light
- **HDR rendering**: the scene renders into an `R16G16B16A16_SFLOAT` target, so light above 1.0 survives to post-processing
- **Bloom**: progressive downsample (13-tap filter, Karis average on the first step) and tent-filter upsample chain, averaged over its levels and mixed into the scene at strength 0.15 (`Renderer::setBloomStrength`, 0 disables it); flat areas keep their brightness and only the halos are added
- **ACES tone mapping and exposure** in a fullscreen composite pass (`Renderer::setExposure`); gamma handled by the sRGB swapchain. The clear colour is inverse-tone-mapped, so backgrounds appear exactly as authored

### **Lighting**
- **Cook-Torrance PBR** by default: GGX distribution, Smith geometry term (Schlick-GGX, k = (r+1)^2/8), Schlick Fresnel, with F0 = 4% for dielectrics and the base colour for metals. Light intensity means what a white matte surface facing the light reflects, so pi is folded into the light rather than the BRDF. Metallic x roughness check: `model_viewer --material-grid`, `docs/screenshots/pbr_material_grid.png`
- **Image-based lighting** (split sum, Karis 2013): compute shaders bake an environment cube (a procedural test sky, a uniform colour, or an equirectangular `.hdr`), an irradiance cube, a GGX-prefiltered cube with one mip per roughness step and a BRDF table, in about 8 ms. Cook-Torrance materials then take their ambient light from the environment, and a skybox draws it behind the scene. `model_viewer --material-grid --env sky` (or `furnace`, or a path to an `.hdr`); `docs/screenshots/ibl_before_after.png`
- **Blinn-Phong** for RD scenes, whose format specifies Phong-style shaders (matte, plastic, metal)
- Lights are `Light` components attached to scene nodes
- **Directional, point, and spot lights** -- up to 8 per frame
- **Inverse-square attenuation** with a smooth range window for point/spot lights (no pop at the range cutoff)
- Ambient, diffuse, specular, and emissive contributions; scene-settable global ambient and background color
- **Material data lives in a per-frame storage buffer** (set 0, binding 1) indexed by a material index in
  push constants, rather than packed into the 128-byte push constant block. Boolean properties (unlit,
  alpha mask) are an explicit `MaterialFlagBits` bitfield, so adding a material property does not mean
  finding a spare float component to overload

### **RD Scene Support**
- **RdSceneLoader**: parses RD (Rendering Description) scene files -- a RenderMan-inspired format from
  university graphics courses -- and builds engine scene graphs from them
- **Full geometry command coverage**: camera setup, transform stack, matte/plastic/metal surfaces
  (Ka/Kd/Ks/Specular), ambient/far/point/cone lights, and every geometry command in the spec --
  Sphere, SqSphere, Torus, SqTorus, Cube, Cylinder, Cone, Disk, Hyperboloid, Paraboloid, Tube,
  PolySet, Subdivision, Patch, Curve, Point, PointSet, Line, LineSet, Circle
- **Object blocks**: `ObjectBegin`/`ObjectEnd`/`ObjectInstance`, including `$n` parameter substitution
- **Superquadric primitives**: `PrimitiveFactory` generates superquadric spheres and tori with analytic normals,
  including partial sweeps and z-extent sections; swept surfaces honor partial angular extents
- **Bezier curves and patches** tessellated with analytic normals from the control mesh
- **Vertex-colored PolySets** with generated smooth normals (fractal terrains, arbitrary polygon meshes)
- **Line and point topologies**: `PipelineConfig` carries primitive topology and polygon mode, so RD's
  one- and zero-dimensional primitives and its `OptionBool "Wireframe"` render natively
- **rd_viewer** application: renders any `.rd` file from its authored camera, with free-fly and orbit controls,
  multi-frame animation playback, and headless PPM capture

### **Camera System**
- **FirstPersonCameraController**: FPS-style camera with WASD movement
  - Mouse look with configurable sensitivity
  - Sprint mode (Shift) and precision mode (Alt)
  - World-aligned vertical movement (Space/Ctrl)
- **OrbitCameraController**: 3D viewport-style camera
  - Click-and-drag orbit controls
  - Mouse wheel zoom with exponential scaling
  - Pan with middle/right mouse or keyboard
  - Full keyboard fallback controls (WASD/QE/Arrow keys)

### **Performance**
- **Frustum culling**: bounding sphere test per mesh against the camera frustum each frame, with periodic draw/cull stats logged
- **Multiple frames in flight**: 2 frames in flight with per-frame fences/acquire semaphores and per-swapchain-image render-finished semaphores

### **Engine Subsystems**
- **Time**: frame delta, fixed timestep accumulator, time scale, FPS tracking
- **EventSystem**: type-safe publish/subscribe event bus for decoupling subsystems

### **Developer Experience**
- **Structured logging**: color-coded, categorized logging (GENERAL, INPUT, CAMERA, RENDERING, VULKAN, MEMORY)
- **Render regression tests**: RD scenes and the model viewer are captured and compared with saved images through CTest
- **VMA integration**: Vulkan Memory Allocator for efficient GPU memory management
- **RAII design**: every Vulkan handle created in a constructor is destroyed in the destructor
- **Cross-platform**: CMake build system, no platform-specific headers in engine code

## Quick Start

### Prerequisites

- **C++17 compatible compiler** (GCC 7+, Clang 5+, MSVC 2017+)
- **CMake 3.16+**
- **Vulkan SDK** (1.2+) -- provides `glslc` for shader compilation
- **GLFW 3.3+**
- **GLM** (OpenGL Mathematics library)
- **Vulkan Memory Allocator (VMA)**

#### Ubuntu/Debian
```bash
sudo apt update
sudo apt install cmake build-essential libglfw3-dev libglm-dev
# Install Vulkan SDK from https://vulkan.lunarg.com/
# VMA is included as a submodule in third_party/vma
```

#### Windows
- Install the Vulkan SDK from [LunarG](https://vulkan.lunarg.com/) (includes `glslc` and validation layers)
- Install vcpkg and run:
```cmd
vcpkg install glfw3 glm
```

### Building

```bash
# Clone the repository (include submodules for VMA)
git clone --recurse-submodules https://github.com/robalobalubob/vulkanRenderer.git
cd vulkanRenderer

# Configure and build
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j$(nproc)

# Run the test scene
./build/test_scene

# Run the model viewer (defaults to cube.obj if no path given)
./build/model_viewer
./build/model_viewer path/to/model.obj

# Render an RD scene file
./build/rd_viewer path/to/scene.rd

# Render one frame headlessly and write it out (RD's own Display "PNM" format)
./build/rd_viewer path/to/scene.rd --capture shot.ppm
./build/rd_viewer path/to/animation.rd --capture shot.ppm --frame 12
```

On Windows with vcpkg, pass the toolchain file to cmake:
```cmd
cmake -B build -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
cmake --build build
```

## Controls

### test_scene (TestSceneApp)

`--capture <out.ppm>` renders a few frames, writes a binary PPM, and exits (no golden test: the scene animates).

| Key/Action | Behavior |
|------------|----------|
| **ESC** | Quit |
| **F1** | Toggle cursor capture |
| **WASD / Mouse** | Move and look (FirstPerson mode) |
| **Shift / Alt** | Sprint / precision movement |
| **Space / Ctrl** | Move up / down |
| **C** | Toggle between FirstPerson and Orbit camera |
| **V** | Toggle frustum culling |
| **R** | Reset camera |

### model_viewer (ModelViewerApp)

The model viewer uses orbit controls by default. Pass an optional OBJ, `.gltf` or `.glb` path as an argument
(a glTF file is shown on its own, framed on its bounds, without the OBJ comparison sphere; the `gltf_scene`
render test uses `assets/gltf/test_scene.glb`), and
`--capture <out.ppm>` to render a few warm-up frames, write a binary PPM, and exit.
`--checker-floor` adds a large procedural checkerboard floor, the texture-filtering stress test
(the `texture_filtering` render test uses it). `--material-grid` replaces the model with a grid of
gold spheres, roughness 0.1 to 1.0 left to right, metallic on the top row and dielectric below
(the `material_grid` render test uses it).

| Key/Action | Behavior |
|------------|----------|
| **ESC** | Quit |
| **F1** | Toggle cursor capture |
| **WASD / Arrow Keys** | Orbit / pan target |
| **Mouse drag** | Orbit (when cursor visible) |
| **Q / E** | Zoom in / out |
| **Mouse Wheel** | Zoom |
| **Middle / Right Mouse** | Pan (when cursor visible) |
| **R / F** | Reset camera / frame the loaded model |
| **1 / 2 / 3** | Lit / Unlit / Normal debug shading |
| **N** | Toggle smooth vs. flat normals for meshes without authored normals |
| **C** | Toggle frustum culling |
| **H** | Reprint viewer controls to the log |

A smooth reference sphere is placed to the right of the loaded model. Use it as a known-good smooth-normal surface when comparing against faceted assets.

### rd_viewer (RdViewerApp)

Renders an `.rd` scene file (required first argument) from the camera authored in the file. The window
adopts the scene's `Display` title and `Format` size. The authored view is held until you start flying.

A file containing multiple `FrameBegin`/`FrameEnd` blocks is played back as an animation. Every frame's
scene graph is built up front and kept resident, so stepping between frames is only a root swap; meshes
that recur across frames are built once by the loader's cache.

| Key/Action | Behavior |
|------------|----------|
| **ESC** | Quit |
| **F1** | Toggle cursor capture |
| **WASD / Q / E** | Start free-fly mode and move |
| **C** | Toggle between orbit (around the scene) and free-fly |
| **R** | Return to the authored RD camera view |
| **V** | Toggle frustum culling |
| **Space** | Play/pause animation (multi-frame files) |
| **Left / Right** | Step one frame back/forward (pauses playback) |
| **Up / Down** | Increase/decrease playback rate |

`--capture <out.ppm>` renders a few warm-up frames, writes a binary PPM, and exits -- useful for
generating reference images without a window in front of you. `--frame <n>` picks which animation frame
to capture. PPM is deliberate: it needs no image library and is the format RD's own `Display "PNM"` mode
produced, so captures are directly comparable with rd_view output.

#### RD command support notes

| Command | Behavior |
|---------|----------|
| `Cylinder`, `Cone` | Open surfaces with no end caps, per the RenderMan convention; rendered two-sided |
| `Circle` | Drawn in the XY plane rather than screen-aligned (a static mesh cannot billboard) |
| `Subdivision` | Renders the control cage; the Catmull-Clark limit surface is not computed |
| `Fill` | Skipped -- a screen-space flood fill has no equivalent in a depth-buffered rasterizer |
| `MapLoad`, `Map`, `MapSample`, `MapBound`, `MapBorder` | Parsed and skipped; texture mapping is not implemented |
| `Point`, `PointSet` | Drawn as single pixels, matching rd_view |

Points, lines and curves render unlit: RD gives them the drawing colour directly rather than shading them,
so the loader routes that colour through the emissive slot and sets the material's unlit flag. They still
pass through tone mapping, so a white line matches a fully lit white surface.

## Project Structure

```
vulkanRenderer/
+-- include/vulkan-engine/
|   +-- core/          Engine, VulkanInstance, VulkanDevice, VulkanSwapChain,
|   |                  MemoryManager, Buffer, InputManager, Logger, Time, EventSystem,
|   |                  RuntimePaths
|   +-- rendering/     Renderer, Pipeline, PipelineManager, RenderPass, ShadowPass,
|   |                  Camera, CameraController, CommandPool, DescriptorSet, Vertex, Uniforms
|   +-- resources/     Mesh, MeshLoader, Texture, TextureLoader, Material,
|   |                  PrimitiveFactory, ResourceManager, Json, GltfDocument
|   +-- components/    Component (base), MeshRenderer, Light
|   +-- scene/         SceneNode, RdSceneLoader, GltfSceneLoader
|   +-- math/          Transform
|   +-- examples/      TestSceneApp, ModelViewerApp, RdViewerApp
+-- src/               Implementations mirroring the include structure
+-- shaders/           GLSL shader sources (compiled to SPIR-V by CMake)
+-- assets/            Models and RD scenes staged into the build directory at build time
+-- tests/             Render regression tests, their saved images (tests/golden/), and unit tests
+-- tools/             make_gltf_test_asset.py (generates assets/gltf/)
+-- third_party/vma/   Vulkan Memory Allocator (git submodule)
+-- third_party/include/  stb_image, tiny_obj_loader, cgltf (cgltf: test oracle only)
+-- build/             CMake output -- staged shaders (build/shaders/) and assets (build/assets/)
```

## Architecture Overview

### Core Systems
- **VulkanInstance**: Vulkan initialization with validation layers
- **VulkanDevice**: physical/logical device selection and queue management
- **VulkanSwapChain**: swapchain creation, image views, and resize handling
- **MemoryManager**: VMA-based allocation with a `Result<T>` error-handling pattern
- **InputManager**: GLFW input with WSL/XWayland scroll workaround
- **Logger**: structured, categorized logging with configurable level and optional file output
- **Time**: frame delta, fixed timestep accumulator, time scale, FPS tracking
- **EventSystem**: type-safe publish/subscribe bus

### Rendering Pipeline
- **Renderer**: owned by `Engine` and available to apps as `renderer_`. Owns the render passes, pipeline manager, descriptors, uniform buffers and shadow map, and rebuilds what depends on the swapchain after a resize. An app only supplies a scene and a camera to `drawFrame()`
- **Frame sequence**: acquires swapchain image, records shadow pass, scene pass (into the HDR target), bloom downsample and upsample passes, composite pass (into the swapchain image), submits, presents
- **RenderPass**: color + depth render pass with subpass dependencies; the scene pass ends with its color image ready to be sampled
- **PostProcess**: owns the HDR target, the bloom chain (half resolution down to a few pixels, up to 6 levels) and the composite pass, with its own fullscreen-triangle pipelines; resized with the swapchain
- **ShadowPass**: depth-only render pass producing a shadow map sampled in the main pass
- **Environment**: bakes the image-based lighting maps with compute shaders on one command buffer, and holds 1x1 black fallbacks so descriptor set 2 is always valid. The skybox is a fullscreen triangle at depth 1.0, drawn by `Renderer` between the opaque and transparent draws
- **PipelineManager**: creates and caches `Pipeline` variants keyed by `PipelineConfig`; owns the shared `VkPipelineLayout` and `PipelineCache`
- **Pipeline**: wraps a `VkPipeline` -- configures all fixed-function state from a `PipelineConfig`
- **Camera**: perspective projection, view matrix via `glm::lookAt`, frustum extraction for culling

### Scene Management
- **SceneNode**: hierarchical scene graph with lazy-evaluated, cached world transforms
- **Component**: composition-based functionality attached to scene nodes
- **MeshRenderer**: holds a `Mesh` and optional `Material`, submitted as a draw call by the Renderer
- **Light**: directional/point/spot light data, collected by the Renderer into the global UBO each frame
- **Transform**: 3D position/rotation/scale with matrix operations

### Resource Layer
- **Material**: PBR scalar factors (base color, metallic, roughness, emissive, normal scale, occlusion strength, alpha cutoff) plus up to 5 PBR texture slots
- **Mesh**: vertex and index buffers on the GPU; stores a bounding sphere for frustum culling
- **Texture**: GPU image + sampler RAII wrapper
- **PrimitiveFactory**: static methods returning shared_ptr<Mesh> for box, sphere, plane, cylinder, cone, torus, quad

## Configuration

### Logging
```cpp
// Set log level (TRACE, DEBUG, INFO, WARN, ERROR, CRITICAL)
vkeng::Logger::getInstance().setLogLevel(vkeng::LogLevel::DEBUG);

// Enable file logging
vkeng::Logger::getInstance().enableFileLogging("engine.log");

// Use in code
LOG_INFO(RENDERING, "Draw calls: {}, culled: {}", draws, culled);
LOG_ERROR(VULKAN, "Failed to create buffer: {}", error_message);
```

### Camera Sensitivity
```cpp
// FirstPerson camera
firstPersonController->setMouseSensitivity(0.002f);
firstPersonController->setMovementSpeed(10.0f);

// Orbit camera
orbitController->setOrbitSensitivity(0.5f);
orbitController->setZoomSensitivity(1.0f);
orbitController->setPanSensitivity(0.02f);
```

## Development

### Adding New Components
```cpp
class MyComponent : public vkeng::Component {
public:
    void update(float deltaTime) override {
        LOG_DEBUG(GENERAL, "MyComponent update: {}", deltaTime);
    }
};

// Attach to a scene node
node->addComponent<MyComponent>();

// Retrieve later
auto* comp = node->getComponent<MyComponent>();
```

### Creating Primitives
```cpp
auto mesh = vkeng::PrimitiveFactory::createUvSphere(memoryManager, 1.0f, 24, 48);
auto material = std::make_shared<vkeng::Material>("orange_plastic");
material->setBaseColorFactor(glm::vec4(1.0f, 0.5f, 0.2f, 1.0f));
material->setMetallicFactor(0.0f);
material->setRoughnessFactor(0.5f);
renderer->createMaterialDescriptors(*material);

auto node = std::make_shared<vkeng::SceneNode>("sphere");
node->addComponent<vkeng::MeshRenderer>(mesh, material);
rootNode->addChild(node);
```

### Memory Management
```cpp
// Create buffers through MemoryManager
auto bufferResult = memoryManager->createBuffer({
    .size = dataSize,
    .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
    .hostVisible = true
});

if (bufferResult.isSuccess()) {
    auto buffer = bufferResult.getValue();
}
```

### Shader Compilation
```bash
# Shaders are compiled automatically during the normal CMake build.
# SPIR-V output goes to build/shaders/.
cmake --build build --target compile_shaders

# Manual compilation (requires glslc on PATH)
cd shaders/
./compile_shaders.sh
./compile_shaders.sh ../build/shaders
```

### Adding New .cpp Files
When adding a new source file to the engine, register it in the `vulkan-engine` STATIC library source list in [CMakeLists.txt](CMakeLists.txt). Forgetting this step will cause linker errors.

### Render Regression Tests
```bash
cmake --build build --config Debug --parallel
ctest --test-dir build -C Debug --output-on-failure
```

Each test renders a scene with `rd_viewer --capture` or `model_viewer --capture` and compares it with its
image in `tests/golden/`, allowing small per-channel differences. A test also fails if the run logs a validation message or an error;
validation layers only run in Debug builds, so use Debug for the full check. Each test opens a window briefly.

Three unit tests run without a window: `unit_json` (the JSON parser), `unit_gltf` (files the glTF parser
must reject, base64, the `.glb` container) and `unit_gltf_oracle` (our glTF parser against cgltf).

Two image-based lighting tests check against an independent computation instead of a saved image, and need
Python 3 (CMake skips them without it). `ibl_furnace` (`tools/furnace_check.py`) lights white spheres with a
uniform environment and compares each one's brightness with a numerical integration of the BRDF.
`ibl_equirect` (`tools/equirect_check.py`) writes the procedural sky to an `.hdr` file, loads it, and checks
that it renders like the sky computed directly.

The saved images came from one machine, so a different GPU or driver may need its own. After an intended
visual change, set `VKENG_UPDATE_GOLDENS=1` while running `ctest` to replace them, then review the new images.

## Known Gaps

- **Image-based lighting** is opt-in (`model_viewer --env`); without an environment, ambient is a flat term and metals are dark away from their highlights. It counts single scattering only, so rough metals come out darker than they should (a white furnace test shows it), and it reads equirectangular `.hdr` files only.
- **glTF**: see "Not supported yet" under glTF 2.0 Loading. Mirroring is handled when a file is loaded, by reversing triangles; the renderer itself always treats counter-clockwise as front, so a node scaled negatively at runtime draws inside-out.
- **Post-processing**: bloom and tone mapping only; no auto-exposure, and no screen-space effects (SSAO, SSR) yet. Bloom has no mask, so a light background glows over the edges of dark objects in front of it, and the debug views (normals, unlit) also pass through bloom and ACES.
- **Antialiasing**: no MSAA (geometry edges alias; textures are filtered).
- **Shadow coverage**: the first directional light only, over a fixed 20-unit box around the world origin.
- **Instanced rendering**: `CommandBuffer` accepts an instance count but always draws with 1.
- **Hierarchical frustum culling**: culling is per-mesh only; subtrees are not rejected early.
- **RD texture mapping**: the `Map*` command family is parsed but not applied; `"painted plastic"` falls back to `plastic`.
- **RD subdivision surfaces**: `Subdivision` renders its control cage rather than the Catmull-Clark limit surface.

## Planned Work: Educational Projects

These are **educational** projects: learning exercises to keep skills sharp, kept apart from the renderer's main roadmap.

- **Educational: progressive path tracer in Vulkan**, with a BVH acceleration structure and importance sampling.
- **Educational: Gaussian splatting viewer in Vulkan**, rendered in real time. The splats are trained from camera poses produced by a separate structure-from-motion pipeline.

## Troubleshooting

- Check console output for `[ERROR]` and `[WARN]` log lines.
- Enable `DEBUG` logging (`Logger::setLogLevel`) for per-frame draw/cull stats and allocation details.
- Review Vulkan validation layer output -- the engine enables validation layers in debug builds.
- Ensure the Vulkan SDK is installed and `glslc` is on your PATH or pointed to by `VULKAN_SDK`.
- If the pipeline cache file (`pipeline.cache`) becomes stale after a driver update, delete it -- the driver validates the blob header and will rebuild it automatically, but some drivers log warnings instead of silently discarding.

## Acknowledgments

- **Vulkan Memory Allocator** -- AMD's GPU memory management library
- **GLFW** -- multi-platform window and input library
- **GLM** -- OpenGL Mathematics library
- **Vulkan SDK** -- Khronos Group's Vulkan development kit
