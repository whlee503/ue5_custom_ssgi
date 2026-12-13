# UE5 Custom SSGI with RDG Pipeline and Profiling-Based Optimization

A custom Screen Space Global Illumination (SSGI) prototype implemented as a **UE5 plugin inside a runnable host project** by directly extending the post-process rendering pipeline with **SceneViewExtension + RDG**.

This project focuses not only on implementing real-time GI, but also on **profiling bottlenecks and optimizing the pipeline for practical performance**.

> **Key result (current pipeline):** SVGF-denoised, half-resolution, multi-bounce screen-space GI as a UE5 plugin. It costs **0.43 ms** of GPU time (render resolution 1400x788), about the same as UE5's built-in SSGI at Epic quality (0.45 ms). It produces smooth, Lumen-like indirect lighting from one ray per half-resolution pixel, where UE SSGI still shows grain at 16 rays per pixel. UE SSGI traces about 20x more cheaply per ray (HZB, compute), which is the next optimization target. See [Re-measurement](#re-measurement-with-the-current-pipeline-v2).
>
> *First version (kept for history):* pipeline cost reduced from 1.85 ms to 0.46 ms; 5.03 ms Graphics Queue Avg vs Lumen 6.43 ms (stat GPU). That pipeline was later replaced; see Follow-up Improvements.
---

## Verification Status

This repository is not just a code snapshot of the plugin source.

It includes the **host UE5 project (`Test4.uproject`)**, plugin source, content, and demo assets, and it was **successfully verified by cloning into a separate directory and rebuilding the project from the cloned repository**.

That means the repository can be reviewed in two ways:

- **Code review:** inspect the plugin source, shader code, and project structure
- **Executable review:** clone the repository, open the UE5 project, rebuild, and run the demo map

---

## Overview
<p align="center">
  <img src="Docs/final_result.png" width="80%" alt="Final result">
</p>

This project started from a simple question:

**Can I inject a custom real-time GI system into UE5's post-process pipeline, and then optimize it enough to become a practical high-performance alternative for selected use cases?**

To answer that, I built a custom SSGI pipeline from scratch inside UE5 by:

- registering a custom `FSceneViewExtension`
- hooking into the post-process stage with **RDG**
- reconstructing scene information from **G-Buffer**
- implementing screen-space ray marching
- adding denoising and temporal accumulation
- preserving history across frames
- profiling each pass with **NVIDIA Nsight**
- redesigning the slowest parts of the pipeline

This repository is the technical implementation behind the portfolio project submitted for a graphics programming role.

---

## What I Implemented

### 1. UE5 rendering pipeline bridge
- Built a custom plugin module that accesses UE5 renderer internals
- Added shader source directory mapping for plugin shaders
- Registered a custom `FSceneViewExtension` after engine initialization
- Subscribed to the post-process pipeline before DOF

### 2. Multi-pass RDG architecture
- Implemented an RDG-based multi-pass pipeline instead of a single fullscreen shader
- Structured the pipeline as:
  1. **Ray Marching Pass**
  2. **Denoise X Pass**
  3. **Denoise Y + Temporal Accumulation Pass**
- Managed intermediate textures and final outputs through RDG
- Split **diffuse** and **specular** signals into separate render targets for better temporal behavior

### 3. G-Buffer based screen-space GI
- Read scene textures through UE5 scene texture parameters
- Reconstructed depth / normal / scene color information
- Implemented screen-space ray marching and hit testing
- Extended the prototype from an SSR-style starting point toward indirect diffuse/specular GI

### 4. Stateful temporal pipeline
- Preserved previous-frame results using `IPooledRenderTarget`
- Built ping-pong style history handling for diffuse and specular buffers
- Combined current-frame and history data to stabilize 1-SPP rendering

### 5. Profiling-based optimization
- Measured GPU cost with **NVIDIA Nsight**
- Identified major bottlenecks in:
  - ray marching pass
  - geometry-aware blur pass
- Replaced expensive parts of the pipeline with more efficient designs:
  - **3D ray marching → 2.5D DDA**
  - **2D blur → separable Gaussian blur**

---

## Technical Highlights

### SceneViewExtension + RDG integration
Instead of modifying UE5 engine source directly, I used `FSceneViewExtensionBase` as a safe integration point and injected custom rendering passes into the engine's post-process flow.

This allowed me to build an engine-level rendering feature as an external plugin while keeping the implementation inside a normal UE5 project.

### History buffer management
A temporary RDG texture is reset every frame, so temporal accumulation requires persistent external resources.

To solve that, I used `IPooledRenderTarget` to preserve diffuse/specular history buffers across frames and extracted the current outputs back into history at the end of the pass chain.

### Diffuse / specular separation
Diffuse and specular components have very different temporal and spatial characteristics.

I separated them into different render targets and histories so that each signal could be filtered and accumulated more appropriately.

### Low-discrepancy temporal sampling
To improve convergence and temporal stability, I experimented with low-discrepancy sampling ideas such as **Halton sequence** instead of relying only on naïve per-frame random noise.

---

## Pipeline Structure

```text
SceneViewExtension registration
    ↓
SubscribeToPostProcessingPass(BeforeDOF)
    ↓
Pass 1: CustomSSGI_RayMarch (half resolution)
    - pick one representative pixel per 2x2 quad (checkerboard nearest/farthest depth)
    - trace one cosine-weighted ray against the full-resolution depth buffer (diffuse only)
    - hit radiance = current scene color + last frame's GI at the hit point x hit albedo (multi-bounce)
    - output incoming radiance without albedo (demodulated), packed normal, view depth
    ↓
Pass 2: CustomSSGI_Temporal
    - reproject history, depth-based rejection
    - adaptive 1/N accumulation + luminance moments -> variance
    ↓
Pass 3: CustomSSGI_Variance
    - spatial 7x7 variance estimate while history < 4 frames
    ↓
Pass 4: CustomSSGI_Atrous (x4, step 1, 2, 4, 8)
    - variance-guided edge-aware wavelet filter
    ↓
    (passes 2-4 run at half resolution)
    ↓
Pass 5: CustomSSGI_Composite (full resolution)
    - joint bilateral upsample (bilinear x normal/plane weights)
    - re-modulate by full-resolution diffuse albedo, add to scene color, debug views
    ↓
QueueTextureExtraction
    - save first a-trous output (colour history) and moments/history length/depth for next frame
```

---

## Profiling and Optimization

The most important part of this project was not just making GI work, but making it **measurably faster**.

### Bottlenecks found
Using **NVIDIA Nsight**, I found that the main performance bottlenecks were:
- the ray marching pass
- the blur / denoising pass

<p align="center">
  <img src="Docs/perf_before.png" width="80%" alt="performance Before">
</p>

### Optimization work
- Converted brute-force **3D ray marching** into a more efficient **2.5D DDA-based traversal**
- Replaced expensive 2D blur with **separable Gaussian blur**
- Reduced unnecessary per-step computation inside the inner traversal loop
- Restructured the pipeline to better fit UE5's RDG workflow

### Result
- **Before optimization:** 1.85 ms
- **After optimization:** 0.46 ms
- **Improvement:** ~75.13%

<p align="center">
  <img src="Docs/nsight_profile.png" width="48%" alt="Nsight profiling">
  <img src="Docs/perf_after.png" width="48%" alt="Performance After">
<p align="center">
  <img src="Docs/final_result.png" width="80%" alt="Final result">
</p>

---

## Follow-up Improvements

After the initial implementation and optimization pass, the pipeline went through a review-driven hardening round focused on trace accuracy and temporal stability.

### Trace accuracy
- **Distance-based fade for ray hits.** GI contribution now fades with hit distance (squared falloff reaching zero exactly at the trace limit). The hit distance is computed with a **perspective-correct remap** of the screen-space march fraction using the segment's clip-space `w` endpoints — using the raw screen-space fraction would make the fade view-dependent. The fade is a screen-space confidence/variance control (an intentional bias), not a physical attenuation term, and is softened by roughness for specular since real mirror reflections do not attenuate with distance.
- **Near-plane clipping.** Rays pointing toward the camera could place the segment end point behind the camera (clip `w <= 0`), flipping the perspective divide and marching in a meaningless direction. The traced segment is now clipped against the near plane, and the traced world length is scaled accordingly so the hit-distance remap stays exact.

### Temporal stability
- **Per-view history.** History buffers are keyed by `View.GetViewKey()`, so multiple viewports (editor + PIE) no longer overwrite each other's accumulation. Entries from closed viewports are evicted automatically.
- **Depth-based history rejection.** Each pixel's view depth is stored in the otherwise-unused alpha channel of the diffuse history target. On reprojection it is compared against the depth the surface should have had in the previous frame; a mismatch means the history texel was written by a different (occluding) surface, and history is discarded. This removes disocclusion ghosting at object edges during camera translation.
- **Neighborhood variance clipping.** Reprojected history can be clamped to the mean ± γσ of the current frame's blurred GI (collected inside the existing blur loop at no extra bandwidth cost). A min/max AABB was evaluated first but produced blocky artifacts: with sparse 1spp GI, any tight neighborhood bound couples the smooth history to kernel-scale noise splotches. The validated default is therefore intentionally loose (γ = 99), which effectively only resets history where the neighborhood is unanimously empty; γ can be lowered for scenes with dynamic lighting.
- **Longer accumulation.** With rejection handling stale history, the default diffuse temporal blend weight was lowered from 0.025 to **0.0025** (~400-frame convergence), visibly reducing residual noise in the static demo scene.
- **Reprojection validation** against the real render rect (`View.BufferBilinearUVMinMax`) instead of the 0–1 UV range, plus rejection of points behind the previous camera.

### Temporal core fixes (second review round)

A source-level comparison with UE's built-in SSGI ([Docs/UE_SSGI_Comparison.md](Docs/UE_SSGI_Comparison.md)) and a fresh code review ([Docs/CustomSSGI_Review.md](Docs/CustomSSGI_Review.md)) showed that accumulation, not tracing or filtering, was the main quality limit:
- **Adaptive temporal weight.** A per-pixel history length N (now a dedicated R16F history buffer) drives `max(1/N, floor)`. With the fixed 0.0025 weight, freshly reset pixels (startup, disocclusion, screen edges entering view) kept their first 1spp frame for ~277 frames before the error halved.
- **Pre-exposure correction.** History is rescaled by `PreExposure / PrevPreExposure`, so auto exposure changes no longer drag old brightness through the long accumulation.
- **Camera cut reset**, **decorrelated ray jitter** (the step offset no longer reuses the polar-angle random number) and **roughness-only raw/blurred specular selection** (glossy dielectrics were always blurred).
- **Debug views** (`r.CustomSSGI.DebugView`) to inspect each stage.

### Scope change: diffuse-only, demodulated signal

The first version traced diffuse and specular with stochastic lobe selection and kept separate histories. The review found two structural problems with the specular path: on dielectrics the specular lobe was picked only ~4% of the time, so a 25x-weighted sample arrived about once every 25 frames (fireflies after accumulation), and reflections were reprojected with surface motion, which smears them when the camera moves. Fixing both is essentially a separate SSR denoiser.

UE's own SSGI is also diffuse-only and leaves reflections to SSR/Lumen, so the plugin now does the same:
- **Every ray is a cosine-weighted diffuse ray.** No ray budget is lost to the specular lobe; the specular render targets, blur and history are gone.
- **Albedo demodulation.** The trace, blur and temporal filter work on incoming radiance only; `BaseColor * (1 - F) * (1 - Metallic)` is applied at composition. Texture detail no longer goes through the blur and accumulation, and `(1 - F)` leaves the reflected energy to UE's reflections.
- **Project settings:** `r.DynamicGlobalIlluminationMethod=0` (no Lumen GI on top of the custom GI) and `r.ReflectionMethod=2` (SSR), matching the conditions UE SSGI is compared under.

### SVGF spatial filter (replaces the separable blur)

The old separable bilateral blur produced square, mosaic-like GI blotches. The Gaussian (σ = 3.45) was truncated at radius 5, where the edge weight is still 0.35, so the kernel was effectively an 11x11 box with hard edges. Each sparse 1spp hit was stamped as a square, and because the blur ran *before* temporal accumulation, freshly reset regions showed those stamps directly. Full analysis: [Docs/CustomSSGI_Review.md](Docs/CustomSSGI_Review.md), section 5.

The filter is now SVGF-style (Schied et al. 2017): `Trace → Temporal → Variance → À-trous x4 → Composite` (x5 until the pipeline moved to half resolution, where 5 iterations covered 130x130 screen pixels).
- **Temporal first**, with luminance moments for a per-pixel variance estimate (spatial 7x7 estimate while history < 4 frames). Because colour accumulates over hundreds of frames, the sample variance is converted to the variance of the running average (`σ²·α/(2-α)`).
- **À-trous wavelet** (5x5 B3 spline, step 1-8) with normal, scale-invariant plane-distance and variance-guided luminance edge-stopping: noisy pixels are blurred wide, converged pixels are left almost untouched.
- **Packed normals** (R10G10B10A2, sky flag in alpha) so filter taps no longer decode the full G-Buffer. Full-precision depth is read from the depth buffer.
- The old variance clipping (`Temporal.ClampGamma`, effectively off at its default 99) was removed with the blur it depended on.

### Half-resolution pipeline

The SVGF filter fixed the mosaic but doubled the cost (0.64 ms → 1.34 ms, à-trous alone 0.72 ms). Trace, temporal accumulation, variance and à-trous now run at half resolution (1/4 of the pixels), and the composite upsamples the filtered lighting.
- **Checkerboard depth downsample:** each half-res pixel represents one 2x2 quad, alternating between the nearest and farthest depth. Always taking the nearest would erase the background between thin features, leaving those background pixels without a same-surface sample to upsample from; alternating keeps both sides of an edge inside every 2x2 upsample footprint.
- **Joint bilateral upsample:** bilinear weights multiplied by the same normal/plane edge-stopping weights as the à-trous filter; if all four taps belong to another surface, the most similar tap is used.
- **Why the loss is small:** lighting is demodulated, so only the smooth incident lighting is low-resolution. Albedo and texture detail are multiplied back at full resolution. The ray itself still marches the full-resolution depth buffer.
- **Result** (ProfileGPU, render resolution 1400x788): 1.34 ms → **0.41 ms**. Mean absolute difference from the full-resolution image is about 1/255. The visible cost is a few more red speckles on the statue: fireflies from the bright red wall that fewer same-surface neighbours average out. `r.CustomSSGI.HalfRes 0` restores full resolution for comparison.

### Multi-bounce (hybrid: current direct light + previous-frame GI)

UE SSGI takes hit radiance from the *previous* frame's scene color, which already contains GI, so extra bounces come for free but direct light lags one frame. This plugin runs after lighting, so a hit reads the *current* frame's direct light and adds the GI the hit surface received last frame: the hit point is reprojected into the GI history (same depth test as temporal accumulation), and the history's demodulated lighting is multiplied by the hit albedo (capped at 0.95). One more bounce accumulates per frame through the history and the series converges because each bounce is attenuated by albedo, screen-space misses and distance fade.
- Cost: +0.04 ms (ray march 0.15 → 0.19 ms, total 0.41 → 0.44 ms).
- Effect in the demo box: indirect light on the floor/statue rises by roughly a third. The final image changes by about 1%, because direct spotlight dominates the walls that the floor rays hit. `r.CustomSSGI.MultiBounce 0` gives single bounce for comparison.
- Extra bounces react to lighting changes at the temporal accumulation rate. The first bounce is unaffected.

### Runtime tuning (console variables)

| CVar | Default | Description |
| --- | ---: | --- |
| `r.CustomSSGI.Enable` | 1 | Toggle the whole pipeline. Disabling also releases history buffers. |
| `r.CustomSSGI.MaxRayLength` | 2000 | Maximum trace distance in world units (cm). |
| `r.CustomSSGI.MaxSteps` | 40 | Ray marching steps per pixel. |
| `r.CustomSSGI.Temporal.DiffuseAlpha` | 0.02 | Diffuse temporal blend weight; lower accumulates longer but reacts slower to lighting changes. Floor of the adaptive weight when `Temporal.Adaptive` is on. Was 0.0025 before the SVGF filter. |
| `r.CustomSSGI.Temporal.Adaptive` | 1 | Blend with `max(1/N, floor)` using the per-pixel history length N; `0` = legacy fixed weight (for A/B). |
| `r.CustomSSGI.Atrous.Iterations` | 4 | À-trous iterations (step 1, 2, 4, ...); 4 covers 33x33 trace pixels (66x66 screen pixels at half resolution). `0` = temporal accumulation only. |
| `r.CustomSSGI.Atrous.PhiLuminance` | 4 | Luminance edge-stopping strength in standard deviations. |
| `r.CustomSSGI.MultiBounce` | 1 | Weight of extra bounces taken from last frame's GI at the hit point; `0` = single bounce. |
| `r.CustomSSGI.HalfRes` | 1 | Trace and denoise at half resolution with a joint bilateral upsample; `0` = full resolution (for A/B). |
| `r.CustomSSGI.DebugView` | 0 | 1: raw 1spp trace, 2: denoised GI only, 3: history length, 4: history rejection mask, 5: ray hit mask, 6: lighting before albedo modulation, 7: relative std-dev fed to the à-trous filter. |

### Code quality
- Removed several hundred lines of dead/commented-out experiments across the shader and plugin C++.
- Fixed a GPU stat scope that measured nothing under deferred RDG execution (`SCOPED_GPU_STAT` → `RDG_GPU_STAT_SCOPE`).
- Fixed module header encoding (CP949 → UTF-8) and delegate lifetime handling on module shutdown.

---

## Additional GI Mode Comparison

After optimizing the custom SSGI pipeline, I also compared the result against several UE5 GI configurations in the same test scene.

The purpose of this comparison was not to claim that the custom SSGI is a full replacement for Lumen, but to evaluate how much indirect lighting and color bleeding it can provide at a lower rendering cost in a controlled screen-space scenario.

### Re-measurement with the current pipeline (v2)

Measured with `Tools/ssgi_benchmark.py`: same camera (input locked, FOV 70 so only the inside of the box is visible), 1920x1080 window, TSR render resolution 1400x788, RTX 4070 Ti SUPER, VSync off, median of 9 ProfileGPU captures after 600 warm-up frames. The demo map's post process volume overrides the GI method, so the harness switches it on the volume (`--gi=none|ssgi|lumen`); reflections are SSR in every mode. Custom SSGI uses the current defaults (half resolution, 4 à-trous iterations, multi-bounce).

<p align="center">
  <img src="Docs/GI_Mode_Comparison_v2.png" width="100%" alt="No GI, Custom SSGI, UE SSGI Quality 1 and 3, Lumen, and ceiling close-ups">
</p>

| Mode | GI passes (graphics queue) | Async compute | Replaced passes | Net vs No GI |
|---|---:|---:|---|---:|
| No GI | - | - | (SSAO 0.10 ms + DFAO 0.19 ms run) | - |
| **Custom SSGI** (1 ray / half-res px) | **0.43 ms** | - | none (SSAO and DFAO still run) | **+0.43 ms** |
| UE SSGI, Quality 1 (4 rays / half-res px) | 0.18 ms | - | SSAO (-0.10 ms) | +0.08 ms |
| UE SSGI, Quality 3 = Epic (16 rays / half-res px) | 0.45 ms (0.24-0.88) | - | SSAO (-0.10 ms) | +0.35 ms |
| Lumen | 0.25 ms | +1.46 ms | SSAO (-0.10 ms), DFAO (-0.17 ms) | about 0 on graphics, +1.46 ms async |

Whole-frame GPU time is not in the table. It moved by up to 1 ms between runs of the *same* mode (No GI: 4.21 ms and 5.21 ms), which is larger than most of the differences; the GI passes themselves repeat within about 0.01 ms.

- **Cost:** about the same as UE SSGI at Epic quality, more than Quality 1. Per ray, UE's trace is far cheaper: `SSGI 700x394` takes 0.04 ms for 4 rays per pixel, while `CustomSSGI_RayMarch` takes 0.19 ms for 1 ray per pixel (~20x per ray). UE marches 8 steps through HZB mips in compute shaders; this plugin marches 40 linear steps through the full-resolution depth buffer in a pixel shader. HZB tracing / compute conversion is the clear next optimization.
- **Ceiling (lit only indirectly):** Custom (sRGB mean 125, 118, 129) is close to Lumen (114, 107, 102) and smooth. UE SSGI is darker and bluer (69, 64, 110) and still grainy at 16 rays per pixel. The SVGF filter with long temporal accumulation is what makes one ray per pixel smooth. The price is slower reaction to lighting changes than UE's short history.
- **Statue:** Custom and UE SSGI show green/red bleeding from the side walls; Lumen lights it neutrally.

### First version (v1) comparison, kept for history

### Compared modes

* **No GI**: Direct light only baseline
* **Lumen**: UE5's high-quality GI baseline
* **UE5 Screen-Space GI (Beta)**: Built-in screen-space GI comparison
* **Custom SSGI**: My custom RDG-based screen-space GI implementation

### Visual comparison

<p align="center">
  <img src="Docs/Lumen_Screenshot.png" width="48%" alt="UE5 Lumen">
  <img src="Docs/SSGI_Screenshot.png" width="48%" alt="Custom SSGI">
</p>

<p align="center">
  <img src="Docs/UE5_None_Screenshot.png" width="48%" alt="No GI Direct Light Only">
  <img src="Docs/UE5_SS_Screenshot.png" width="48%" alt="UE5 Screen-Space GI">
</p>

### v1 performance comparison

These numbers are from the first version of the pipeline (before the review rounds) and are kept for history. Rendering time was measured using **UE5 stat GPU Graphics Queue Total Avg** on an **RTX 4070 Ti** environment.

| Mode                | Rendering Time (Avg.) |   vs Lumen | Extra vs No GI | Estimated FPS |
| ------------------- | --------------------: | ---------: | -------------: | ------------: |
| No GI               |               4.56 ms |    -29.31% |              - |        219.30 |
| Lumen               |               6.43 ms |          - |       +1.87 ms |        155.52 |
| UE5 Screen-Space GI |               5.34 ms |     -17.0% |       +0.78 ms |        187.27 |
| Custom SSGI         |           **5.03 ms** | **-21.8%** |   **+0.47 ms** |    **198.81** |

> Lower rendering time is faster.
> `Extra vs No GI` represents the additional rendering cost over the direct-light-only baseline.

### Analysis

The custom SSGI result is not intended to replace Lumen as a general-purpose GI solution.
However, in this test scene, it produced visible indirect lighting and color bleeding with only **+0.47 ms** over the direct-light-only baseline, while showing **21.8% lower rendering time than Lumen**.

This suggests that a custom screen-space GI pipeline can be useful as a lightweight GI option for selected scenes where screen-space limitations are acceptable.

---

## Tech Stack

- **Language:** C++
- **Engine:** Unreal Engine 5
- **Graphics Framework:** RDG (Render Dependency Graph)
- **Engine Hook:** `FSceneViewExtension`
- **Shader Language:** HLSL / `.usf`
- **Profiling / Debugging:** NVIDIA Nsight
- **Concepts:** G-Buffer reconstruction, screen-space ray marching, temporal accumulation, denoising, low-discrepancy sampling

---

## Repository Structure

```text
Test4.uproject
Config/
Content/
  NewMap1.umap
  ...
Docs/
  final_result.png
  nsight_profile.png
Plugins/
  CustomSSGI/
    CustomSSGI.uplugin
    Shaders/
      CustomSSGI.usf
    Source/
      CustomSSGI/
        CustomSSGI.Build.cs
        Public/
          CustomSSGI.h
          CustomSSGIViewExtension.h
        Private/
          CustomSSGI.cpp
          CustomSSGIViewExtension.cpp
Source/
  Test4/
  Test4.Target.cs
  Test4Editor.Target.cs
README.md
```

---

## Key Files

### `Plugins/CustomSSGI/Source/CustomSSGI/CustomSSGI.Build.cs`
Configures module dependencies and renderer access.
- `Renderer`
- `RenderCore`
- `RHI`
- renderer private include path

### `Plugins/CustomSSGI/Source/CustomSSGI/Private/CustomSSGI.cpp`
Plugin startup/shutdown logic.
- shader directory mapping
- post-engine-init registration
- `FSceneViewExtension` creation

### `Plugins/CustomSSGI/Source/CustomSSGI/Public/CustomSSGIViewExtension.h`
Defines the custom view extension.
- lifecycle hooks
- post-process subscription
- per-view history buffers (lighting + view depth, history length, pre-exposure)

### `Plugins/CustomSSGI/Source/CustomSSGI/Private/CustomSSGIViewExtension.cpp`
Core rendering implementation.
- custom post-process callback
- RDG pass creation
- render target allocation
- fullscreen pass execution
- history extraction

### `Plugins/CustomSSGI/Shaders/CustomSSGI.usf`
Shader implementation for:
- ray marching
- denoising
- temporal accumulation
- composition

---

## Build / Run

### Tested Environment
- **Engine Version:** UE 5.7.4
- **OS:** Windows
- **IDE:** Visual Studio 2022

### How to Run
1. Clone this repository
2. Make sure Git LFS is installed so `.uasset` and `.umap` files are pulled correctly
3. Open `Test4.uproject`
4. If prompted, rebuild the project modules
5. Launch the Unreal Editor
6. Open the demo map (`NewMap1`)
7. Run in PIE / standalone and inspect the custom SSGI result

### Clone / Rebuild Verification
This workflow was tested by:
- cloning the repository into a separate directory
- rebuilding the cloned UE5 project
- launching the project successfully
- confirming that the custom SSGI plugin works as intended in the cloned build

---

## Reproducibility Note

This repository is organized as an **executable UE5 demo project**, not just as a plugin-only code dump.

Because the repository includes the host project, plugin source, content, and demo map, reviewers can verify the work at multiple levels:
- source-level architecture and implementation
- shader integration and renderer access
- project buildability
- runtime behavior inside the demo scene

Minor setup adjustments may still be required if the reviewer uses a different UE5 minor version.

---

## Limitations

This is a **graphics programming prototype**, not a production replacement for UE5 Lumen.

Current limitations include:
- screen-space techniques cannot recover information outside the visible frame
- moving objects are not yet velocity-reprojected (the demo scene is static; camera motion, including translation, is fully reprojected)
- rays that miss return zero radiance — there is no sky/probe fallback yet, so the technique loses energy compared to a reference
- hit radiance is taken from the camera-facing scene color, which assumes hit surfaces are roughly Lambertian
- quality/performance trade-offs still depend on scene conditions
- production use would require more robustness, validation, and scalability work

---

## What I Learned

This project taught me that graphics programming is not just about producing an interesting image.

It is about:
- designing a rendering feature inside a complex engine architecture
- understanding how data moves across passes and frames
- using profiling tools to locate real bottlenecks
- controlling the trade-off between quality and performance with measurable data

The most valuable part of this work was moving from **“effect implementation”** to **“engine-level rendering architecture + profiling-driven optimization.”**

---

## Contact

- GitHub: https://github.com/whlee503
- Email: whlee503@ajou.ac.kr
