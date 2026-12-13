# UE5 Custom SSGI with RDG Pipeline and Profiling-Based Optimization

A custom Screen Space Global Illumination (SSGI) prototype implemented as a **UE5 plugin inside a runnable host project** by directly extending the post-process rendering pipeline with **SceneViewExtension + RDG**.

This project focuses not only on implementing real-time GI, but also on **profiling bottlenecks and optimizing the pipeline for practical performance**.

> **Key result:** Custom screen-space GI as a UE5 plugin: one ray per half-resolution pixel, SVGF denoising, hybrid multi-bounce. At render resolution 1400x788 it costs **0.43 ms** of GPU time, about the same as UE5's built-in SSGI at Epic quality (0.45 ms, 16 rays per pixel). Measured against Lumen as the reference image, it is closer than UE SSGI: full-frame mean absolute error **6.6 vs 10.4** (8-bit), and on the ceiling, which receives only indirect light, **18.9 vs 46.1**, with grain at Lumen's level (UE SSGI is grainier even at 16 rays). Where it is weaker: UE SSGI traces about 20x more cheaply per ray, and the statue's shadow side is darker than in Lumen. See [GI Mode Comparison](#gi-mode-comparison).
>
> *First version:* the original diffuse + specular pipeline was optimized from 1.85 ms to 0.46 ms (Nsight). It was later replaced; see [Profiling and Optimization](#profiling-and-optimization).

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
  <img src="Docs/final_result_v2.png" width="80%" alt="Final result: current Custom SSGI pipeline">
</p>

This project started from a simple question:

**Can I inject a custom real-time GI system into UE5's post-process pipeline, and then optimize it enough to become a practical high-performance alternative for selected use cases?**

To answer that, I built a custom SSGI pipeline from scratch inside UE5 by:

- registering a custom `FSceneViewExtension`
- hooking into the post-process stage with **RDG**
- reconstructing scene information from the **G-Buffer**
- tracing cosine-weighted screen-space rays at half resolution
- denoising with an **SVGF**-style filter (temporal accumulation, variance estimate, à-trous wavelet)
- adding extra light bounces from the previous frame's GI
- preserving per-view history across frames
- profiling each pass (**NVIDIA Nsight**, UE `ProfileGPU`) and redesigning the slowest parts
- comparing against UE SSGI and Lumen with an automated benchmark (same camera, GPU timings, per-region image error)

This repository is the technical implementation behind the portfolio project submitted for a graphics programming role.

---

## What I Implemented

### 1. UE5 rendering pipeline bridge
- Built a custom plugin module that accesses UE5 renderer internals
- Added shader source directory mapping for plugin shaders
- Registered a custom `FSceneViewExtension` after engine initialization
- Subscribed to the post-process pipeline before DOF

### 2. Multi-pass RDG architecture
- Five RDG passes instead of a single fullscreen shader: **Ray March → Temporal → Variance → À-trous (x4) → Composite**
- Trace and filter passes run at half resolution; the composite upsamples to full resolution
- History (filtered lighting, luminance moments, history length, view depth) is kept across frames with `QueueTextureExtraction`

### 3. G-Buffer based screen-space GI
- Read scene textures through UE5 scene texture parameters (depth, normal, base color, scene color)
- Cosine-weighted diffuse rays marched through the full-resolution depth buffer, with near-plane clipping and a perspective-correct hit-distance fade
- Diffuse only, albedo demodulated: the filters work on incoming light, and albedo is multiplied back at full resolution
- Hybrid multi-bounce: hit radiance = this frame's scene color + last frame's GI at the hit point × hit albedo

### 4. Stateful temporal pipeline
- Per-view history buffers (`IPooledRenderTarget`, keyed by view)
- Reprojection with depth-based rejection, adaptive `max(1/N, floor)` accumulation, pre-exposure correction and camera-cut reset
- Luminance moments give a per-pixel variance that steers the à-trous filter

### 5. Profiling-based optimization
- First round (Nsight): **3D ray marching → 2.5D DDA**, **2D blur → separable Gaussian** (1.85 → 0.46 ms)
- Second round (`ProfileGPU`): the SVGF filter at full resolution cost 1.34 ms; the **half-resolution pipeline** brought it to 0.41 ms with about 1/255 mean image difference
- Python benchmark harness (`Tools/`) for a repeatable camera, GPU timings and image comparisons

---

## Technical Highlights

### SceneViewExtension + RDG integration
Instead of modifying UE5 engine source directly, I used `FSceneViewExtensionBase` as a safe integration point and injected custom rendering passes into the engine's post-process flow.

This allowed me to build an engine-level rendering feature as an external plugin while keeping the implementation inside a normal UE5 project.

### History buffer management
A temporary RDG texture is reset every frame, so temporal accumulation requires persistent external resources.

To solve that, I used `IPooledRenderTarget` to keep per-view history across frames: the filtered lighting, plus a second target with luminance moments, history length and view depth. The current outputs are extracted back into history at the end of the pass chain.

### Diffuse only, demodulated lighting
The first version traced diffuse and specular separately. Specular rays were picked too rarely on dielectrics and smeared under camera motion, so, like UE's own SSGI, the plugin now traces diffuse only and leaves reflections to SSR/Lumen. Tracing and filtering work on incoming light without albedo, so texture detail never passes through the blur or the accumulation.

### Low-discrepancy temporal sampling
Ray directions use a temporal Halton sequence (bases 2, 3, 5) offset per pixel by a spatial hash (Cranley-Patterson rotation), so each pixel walks a well-distributed sequence over frames instead of independent random numbers.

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

### Cost history

| Stage | Pipeline | GPU time | Tool |
|---|---|---:|---|
| v1, before optimization | diffuse + specular, 3D ray march, 2D blur | 1.85 ms | Nsight |
| v1, after optimization | 2.5D DDA, separable blur | 0.46 ms | Nsight |
| Review rounds | diffuse only, separable blur, adaptive temporal | 0.64 ms | ProfileGPU |
| SVGF filter | temporal + variance + à-trous x5, full resolution | 1.34 ms | ProfileGPU |
| Half resolution | trace and filter on 1/4 of the pixels | 0.41 ms | ProfileGPU |
| Multi-bounce | + GI history lookup at ray hits | 0.44 ms | ProfileGPU |
| **Current** | à-trous x4 | **0.43 ms** | ProfileGPU |

ProfileGPU rows: render resolution 1400x788, RTX 4070 Ti SUPER, median of several captures. Nsight and ProfileGPU numbers are not directly comparable. The 0.64 ms pipeline produced square, blocky GI artifacts, so the step to 1.34 ms bought quality, and the half-resolution pipeline paid the cost back (details in [Follow-up Improvements](#follow-up-improvements)).

### First round (v1)

Using **NVIDIA Nsight**, I found that the main performance bottlenecks were:
- the ray marching pass
- the blur / denoising pass

<p align="center">
  <img src="Docs/perf_before.png" width="80%" alt="performance Before">
</p>

Optimization work:
- Converted brute-force **3D ray marching** into a more efficient **2.5D DDA-based traversal**
- Replaced expensive 2D blur with **separable Gaussian blur**
- Reduced unnecessary per-step computation inside the inner traversal loop
- Restructured the pipeline to better fit UE5's RDG workflow

Result: **1.85 ms → 0.46 ms** (~75.13%).

<p align="center">
  <img src="Docs/nsight_profile.png" width="48%" alt="Nsight profiling">
  <img src="Docs/perf_after.png" width="48%" alt="Performance After">
</p>

---

## Follow-up Improvements

After the initial implementation and optimization pass, the pipeline went through a review-driven hardening round focused on trace accuracy and temporal stability.

### Trace accuracy
- **Distance-based fade for ray hits.** GI contribution now fades with hit distance (squared falloff reaching zero exactly at the trace limit). The hit distance is computed with a **perspective-correct remap** of the screen-space march fraction using the segment's clip-space `w` endpoints — using the raw screen-space fraction would make the fade view-dependent. The fade is a screen-space confidence/variance control (an intentional bias), not a physical attenuation term.
- **Near-plane clipping.** Rays pointing toward the camera could place the segment end point behind the camera (clip `w <= 0`), flipping the perspective divide and marching in a meaningless direction. The traced segment is now clipped against the near plane, and the traced world length is scaled accordingly so the hit-distance remap stays exact.

### Temporal stability
- **Per-view history.** History buffers are keyed by `View.GetViewKey()`, so multiple viewports (editor + PIE) no longer overwrite each other's accumulation. Entries from closed viewports are evicted automatically.
- **Depth-based history rejection.** Each pixel's view depth is stored with the history (first in the alpha channel of the lighting history, now in the meta history target). On reprojection it is compared against the depth the surface should have had in the previous frame; a mismatch means the history texel was written by a different (occluding) surface, and history is discarded. This removes disocclusion ghosting at object edges during camera translation.
- **Neighborhood variance clipping.** Reprojected history can be clamped to the mean ± γσ of the current frame's blurred GI (collected inside the existing blur loop at no extra bandwidth cost). A min/max AABB was evaluated first but produced blocky artifacts: with sparse 1spp GI, any tight neighborhood bound couples the smooth history to kernel-scale noise splotches. The validated default is therefore intentionally loose (γ = 99), which effectively only resets history where the neighborhood is unanimously empty; γ can be lowered for scenes with dynamic lighting. *(Removed later together with the blur; see the SVGF section.)*
- **Longer accumulation.** With rejection handling stale history, the default diffuse temporal blend weight was lowered from 0.025 to **0.0025** (~400-frame convergence), visibly reducing residual noise in the static demo scene. *(Replaced later by the adaptive weight below; its floor is now 0.02.)*
- **Reprojection validation** against the real render rect (`View.BufferBilinearUVMinMax`) instead of the 0–1 UV range, plus rejection of points behind the previous camera.

### Temporal core fixes (second review round)

A source-level comparison with UE's built-in SSGI (see [Design Comparison with UE5's Built-in SSGI](#design-comparison-with-ue5s-built-in-ssgi)) and a fresh code review showed that accumulation, not tracing or filtering, was the main quality limit:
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

The old separable bilateral blur produced square, mosaic-like GI blotches. The Gaussian (σ = 3.45) was truncated at radius 5, where the edge weight is still 0.35, so the kernel was effectively an 11x11 box with hard edges. Each sparse 1spp hit was stamped as a square, and because the blur ran *before* temporal accumulation, freshly reset regions showed those stamps directly.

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

## Design Comparison with UE5's Built-in SSGI

Before re-measuring, I read the UE 5.7 source of the built-in Screen Space GI (Beta) to see how it differs from this plugin.

| | UE SSGI (Beta) | Custom SSGI |
|---|---|---|
| Where it runs | Inside deferred lighting, before direct lights (`RenderDiffuseIndirectAndAmbientOcclusion`) | Post-process callback (`BeforeDOF`), after all lighting; no engine changes |
| Hit radiance | Previous frame's scene color, reprojected; extra bounces come through the frame feedback | This frame's scene color + last frame's GI at the hit point (hybrid multi-bounce) |
| Trace | Fixed 8 steps (12 at Quality 4) through FurthestHZB mips that get coarser with distance, compute shader (`SSRTRayCast.ush`) | 40 linear steps through the full-resolution depth buffer, pixel shader |
| Rays | 4 / 8 / 16 / 32 per half-resolution pixel (Quality 1-4; Epic = 16) | 1 per half-resolution pixel |
| Ray averaging | Karis-weighted (see [below](#why-ue-ssgis-indirect-light-is-dark-and-blue)) | Plain mean |
| Denoiser | SSD: 8-tap spatial reconstruction + short temporal history | SVGF: long temporal accumulation, variance estimate, 4 à-trous iterations |
| Missed rays | Radiance 0; AO = 1 - hit fraction, which later occludes the skylight | Radiance 0, no fallback |
| Ambient occlusion | Outputs its own AO and replaces SSAO | None; SSAO and DFAO still run |

- **Two ways to spend a ray budget.** UE shoots many rays per pixel with a coarse, cheap trace and keeps a short history, so it reacts quickly to lighting changes. This plugin shoots one ray with a fine trace and relies on long accumulation and a stronger spatial filter, so it converges cleanly in static scenes but reacts slowly.
- **Cost is set by depth fetches, not rays.** Per full-resolution pixel, UE at Epic quality reads about 32 depth texels (16 rays x 8 steps / 4 for half resolution), mostly from small HZB mips that stay in cache. The plugin reads up to 40 texels from the full-resolution depth buffer in random directions. This is why UE's trace is about 20x cheaper per ray in the measurements below.
- **The insertion point decides the radiance source.** Running before direct lighting, UE can only read last frame's lighting. Running after it, the plugin reads this frame's direct light, but adds GI on top of lighting that is already composited (including the skylight). The engine has a GI plugin hook at UE's insertion point (`EDynamicGlobalIlluminationMethod::Plugin`), which would bring the opposite trade-off.

---

## GI Mode Comparison

The current pipeline was compared with UE5's own GI options in the same scene. The goal is not to claim that the custom SSGI replaces Lumen, but to measure what it costs and how close its image gets, next to UE's built-in screen-space GI.

### Setup

Measured with `Tools/ssgi_benchmark.py` (commands in [Reproducing the measurements](#reproducing-the-measurements)):
- Same camera every run: player input locked, FOV 70 so only the inside of the box is visible (with the outside in view, the bright exterior adds red fireflies)
- 1920x1080 window, TSR render resolution 1400x788, RTX 4070 Ti SUPER, VSync off
- 600 warm-up frames, then the median of 9 `ProfileGPU` captures
- The demo map's post process volume overrides the GI method, so the harness switches it on the volume (`--gi=none|ssgi|lumen`); reflections are SSR in every mode
- Custom SSGI uses the current defaults (half resolution, 4 à-trous iterations, multi-bounce)
- UE SSGI at Epic quality (`r.SSGI.Quality 3`: 16 rays per half-resolution pixel) and at `r.SSGI.Quality 1` (4 rays per half-resolution pixel); Custom traces 1 ray per half-resolution pixel

<p align="center">
  <img src="Docs/GI_Mode_Comparison_v2.png" width="100%" alt="No GI, Custom SSGI, UE SSGI Quality 1 and 3, Lumen, and ceiling close-ups">
</p>

### GPU cost

| Mode | GI passes (graphics queue) | Async compute | Replaced passes | Net vs No GI |
|---|---:|---:|---|---:|
| No GI | - | - | (SSAO 0.10 ms + DFAO 0.19 ms run) | - |
| **Custom SSGI** (1 ray / half-res px) | **0.43 ms** | - | none (SSAO and DFAO still run) | **+0.43 ms** |
| UE SSGI, Quality 1 (4 rays / half-res px) | 0.18 ms | - | SSAO (-0.10 ms) | +0.08 ms |
| UE SSGI, Quality 3 = Epic (16 rays / half-res px) | 0.45 ms (0.24-0.88) | - | SSAO (-0.10 ms) | +0.35 ms |
| Lumen (hardware ray tracing) | 0.25 ms | +1.46 ms | SSAO (-0.10 ms), DFAO (-0.17 ms) | about 0 on graphics, +1.46 ms async |

Whole-frame GPU time is not in the table. It moved by up to 1 ms between runs of the *same* mode (No GI: 4.21 ms and 5.21 ms), more than most of the differences; the GI passes themselves repeat within about 0.01 ms.

- **Cost:** about the same as UE SSGI at Epic quality, more than Quality 1.
- **Per ray, UE's trace is far cheaper:** `SSGI 700x394` takes 0.04 ms for 4 rays per pixel, while `CustomSSGI_RayMarch` takes 0.19 ms for 1 ray per pixel (about 20x per ray). UE marches 8 steps through HZB mips in a compute shader; this plugin marches 40 linear steps through the full-resolution depth buffer in a pixel shader. HZB tracing in a compute shader is the clear next optimization.

### Image error against Lumen

`Tools/compare_gi_images.py` compares each mode's final image with the Lumen image inside fixed regions. Lumen is the reference because it is the most complete GI in the engine (hardware ray tracing, sees off-screen geometry), not because it is ground truth.

<p align="center">
  <img src="Docs/GI_Error_Regions.png" width="70%" alt="Measurement regions on the Lumen image">
</p>

Metrics on the 8-bit sRGB images: **luma** = mean luma relative to Lumen (1.00 = same brightness), **MAE** = mean absolute difference over R, G, B (0-255, lower is closer), **PSNR** in dB (higher is closer), **grain** = RMS of luma minus a 3 px Gaussian blur of it (high-frequency noise, measured on the image itself).

| Region | Metric | No GI | **Custom SSGI** | UE SSGI Q1 | UE SSGI Q3 |
|---|---|---:|---:|---:|---:|
| Ceiling (indirect only) | luma vs Lumen | 0.00 | **1.13** | 0.61 | 0.59 |
| | MAE | 110.8 | **18.9** | 45.5 | 46.1 |
| | PSNR | 6.7 | **20.8** | 13.3 | 13.2 |
| | grain (Lumen 0.88) | 0.17 | **0.80** | 2.60 | 1.37 |
| Floor in shadow (indirect only) | luma vs Lumen | 0.58 | 0.81 | 0.93 | 0.91 |
| | MAE | 22.1 | **11.7** | 40.4 | 39.8 |
| | PSNR | 20.5 | **25.0** | 13.9 | 14.0 |
| Statue, shadow side | luma vs Lumen | 0.04 | 0.36 | 0.70 | 0.69 |
| | MAE | 16.0 | 12.7 | 12.5 | **12.1** |
| | PSNR | 23.7 | 25.3 | 25.2 | **25.4** |
| Directly lit walls (3 regions) | MAE | 0.9-3.9 | 1.0-4.0 | 0.8-4.2 | 0.8-4.2 |
| Full frame | luma vs Lumen | 0.82 | **1.00** | 0.96 | 0.96 |
| | MAE | 15.5 | **6.6** | 10.4 | 10.4 |
| | PSNR | 16.9 | **25.3** | 21.1 | 21.1 |

Grain is listed only for the ceiling: on the floor, the walls and the statue it is dominated by real detail (soft-shadow dithering, texture, geometry) and is about the same in every mode, No GI included.

- **Ceiling:** Custom is 13% brighter than Lumen with a similar neutral tone (sRGB 130, 124, 131 vs 117, 111, 107). UE SSGI is 40% darker and blue (68, 62, 104); see [why](#why-ue-ssgis-indirect-light-is-dark-and-blue). Custom's grain (0.80) is at Lumen's level (0.88); UE SSGI goes from 2.60 to 1.37 with 4x the rays but stays grainier. SVGF with long temporal accumulation is what makes one ray per pixel smooth; the price is slower reaction to lighting changes than UE's short history.
- **Floor shadow:** Custom is closest (MAE 11.7) but tinted purple by the red and blue walls (55, 37, 66 vs Lumen's neutral 54, 53, 52). UE SSGI has the right brightness but a much stronger purple tint (78, 33, 129).
- **Statue:** Custom's weak spot. The shadow side gets only 36% of Lumen's brightness (UE SSGI 70%). The cause is not isolated yet; rays that leave the screen return nothing (no off-screen or sky fallback), which hits concave, self-occluded geometry hardest. MAE is similar in all modes because the region is dark.
- **Direct-lit walls** change by only 1-4 levels in every mode, so the full-frame numbers are driven by the indirectly lit regions.

### Why UE SSGI's indirect light is dark and blue

The ceiling numbers look backwards at first: UE SSGI shoots 16x as many rays, yet it is further from Lumen. The source points to how it averages its rays, not how it traces them. This is inferred from the source and the measured colors; it was not verified by disabling the define.

- `SSRTDiffuseIndirect.usf` enables `CONFIG_KARIS_WEIGHTING` whenever a pixel has more than one ray (every quality level). Each hit color is compressed as `c / (1 + luma(c))` before averaging, and the mean is expanded back with `/ (1 - luma)`.
- Averaging in the compressed space underweights bright samples, so the result is never above the true mean. The ceiling's main light source is the spot-lit white floor, the brightest sample of all.
- Luma weights green 0.72, red 0.21 and blue 0.07, so green and white hits are compressed hard while blue hits pass almost unchanged. UE SSGI's indirect regions are ordered B > R > G, the reverse of the luma weights: ceiling (68, 62, 104) and floor shadow (78, 33, 129), against Lumen's neutral (117, 111, 107) and (54, 53, 52).
- With assumed (not measured) hits for a ceiling pixel (30% white floor, 25% blue wall, 20% each red and green wall, 5% misses), Karis averaging gives 51% of the true mean's brightness and raises the blue/green ratio from 1.12 to 1.61: the same direction as the measurement (0.59x brightness, blue tint).
- It is a deliberate trade-off. With 4-16 rays and a short history, one ray hitting the bright floor would be a firefly; Karis weighting removes it at the cost of bias. This plugin keeps the unbiased mean and removes noise with accumulation and SVGF instead. Its price is the red firefly speckles on the statue, exactly the noise Karis weighting suppresses.

<details>
<summary>First version (v1) comparison, kept for history</summary>

These numbers are from the first version of the pipeline (diffuse + specular, separable blur), measured with **UE5 stat GPU Graphics Queue Total Avg** on an **RTX 4070 Ti**, from a different camera.

<p align="center">
  <img src="Docs/Lumen_Screenshot.png" width="48%" alt="UE5 Lumen">
  <img src="Docs/SSGI_Screenshot.png" width="48%" alt="Custom SSGI">
</p>

<p align="center">
  <img src="Docs/UE5_None_Screenshot.png" width="48%" alt="No GI Direct Light Only">
  <img src="Docs/UE5_SS_Screenshot.png" width="48%" alt="UE5 Screen-Space GI">
</p>

| Mode                | Rendering Time (Avg.) |   vs Lumen | Extra vs No GI | Estimated FPS |
| ------------------- | --------------------: | ---------: | -------------: | ------------: |
| No GI               |               4.56 ms |    -29.31% |              - |        219.30 |
| Lumen               |               6.43 ms |          - |       +1.87 ms |        155.52 |
| UE5 Screen-Space GI |               5.34 ms |     -17.0% |       +0.78 ms |        187.27 |
| Custom SSGI         |               5.03 ms |     -21.8% |       +0.47 ms |        198.81 |

The whole-frame numbers in this table turned out to vary by about 1 ms between runs of the same mode (see above), so the v2 comparison reports the GI passes instead.

</details>

---

## Tech Stack

- **Language:** C++
- **Engine:** Unreal Engine 5
- **Graphics Framework:** RDG (Render Dependency Graph)
- **Engine Hook:** `FSceneViewExtension`
- **Shader Language:** HLSL / `.usf`
- **Profiling / Debugging:** NVIDIA Nsight, UE `ProfileGPU`, Python benchmark harness (UE Python + Pillow)
- **Concepts:** G-Buffer reconstruction, screen-space ray marching, SVGF (temporal accumulation, variance estimation, à-trous wavelet), albedo demodulation, joint bilateral upsampling, multi-bounce from history, low-discrepancy sampling

---

## Repository Structure

```text
Test4.uproject
Config/
Content/
  NewMap1.umap
  ...
Docs/
  final_result_v2.png
  GI_Mode_Comparison_v2.png
  GI_Error_Regions.png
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
Tools/
  ssgi_benchmark.py
  parse_profilegpu.py
  compare_gi_images.py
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
- RDG pass creation (five passes, half-resolution view rect)
- render target allocation
- console variables
- fullscreen pass execution
- history extraction

### `Plugins/CustomSSGI/Shaders/CustomSSGI.usf`
Shader implementation for:
- ray marching with representative-pixel selection and multi-bounce (`MainPS`)
- temporal accumulation and luminance moments (`TemporalPS`)
- spatial variance estimate for short histories (`VariancePS`)
- à-trous wavelet filter (`AtrousPS`)
- joint bilateral upsample, albedo re-modulation and debug views (`CompositePS`)

### `Tools/`
- `ssgi_benchmark.py`: runs inside `-game` through UE Python. Locks the camera, switches the GI mode, takes `ProfileGPU` captures and screenshots, then quits
- `parse_profilegpu.py`: median / min / max of per-pass GPU times and queue frame times from the log
- `compare_gi_images.py`: per-region error of each mode's screenshot against a reference mode (Lumen)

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

### Reproducing the measurements
Each run starts the demo map in `-game`, waits 600 frames, writes `ProfileGPU` captures to the log and screenshots to `Saved/Screenshots/SSGIBench/<label>/`, then quits.

```powershell
Start-Process -Wait "<UE_5.7>\Engine\Binaries\Win64\UnrealEditor.exe" -ArgumentList "`"$PWD\Test4.uproject`" /Game/NewMap1 -game -windowed -ResX=1920 -ResY=1080 -nosplash -log -abslog=`"$PWD\Saved\custom.log`" -ExecCmds=`"py $PWD\Tools\ssgi_benchmark.py --label=custom --fov=70 --profiles=9 --gi=none`""
```

Other modes change only `-ExecCmds` (and the log name); `<repo>` is the repository folder:
- No GI: `r.CustomSSGI.Enable 0, py <repo>/Tools/ssgi_benchmark.py --label=nogi --fov=70 --profiles=9 --gi=none --shots=final`
- UE SSGI Epic: `r.CustomSSGI.Enable 0, py <repo>/Tools/ssgi_benchmark.py --label=ssgi_q3 --fov=70 --profiles=9 --gi=ssgi --shots=final`
- UE SSGI Quality 1: `r.CustomSSGI.Enable 0, r.SSGI.Quality 1, py <repo>/Tools/ssgi_benchmark.py --label=ssgi_q1 --fov=70 --profiles=9 --gi=ssgi --shots=final`
- Lumen: `r.CustomSSGI.Enable 0, py <repo>/Tools/ssgi_benchmark.py --label=lumen --fov=70 --profiles=9 --gi=lumen --shots=final`

Then:

```powershell
python Tools/parse_profilegpu.py Saved/custom.log --match "^DiffuseIndirectAndAO" --match "^ScreenSpace AO"
```

```powershell
python Tools/compare_gi_images.py --ref lumen --modes nogi custom ssgi_q1 ssgi_q3
```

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
- rays that miss return zero radiance — there is no sky/probe fallback yet, so the technique loses energy compared to a reference; in the comparison the statue's shadow side gets only 36% of Lumen's brightness
- the long temporal accumulation that makes one ray per pixel smooth also makes indirect light react slowly to lighting changes (extra bounces even more so)
- bright surfaces next to the view (e.g. the red wall, or the scene outside the box) produce firefly speckles that the half-resolution filter averages out less
- per ray, the linear depth-buffer march is about 20x more expensive than UE SSGI's HZB trace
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
