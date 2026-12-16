# PCSX2 with XeSS Frame Generation

> [!NOTE]
> **Disclaimer**
>
> - This repository is a **personal, experimental and unofficial fork** of [PCSX2](https://github.com/PCSX2/pcsx2). **It is not affiliated with, endorsed by or maintained by the PCSX2 team.** Do not report its bugs on the PCSX2 repository, forums or Discord.
> - The changes in this fork were made **with AI assistance** (Claude Code, by Anthropic). They build and were tested on a few games, but the code has not had expert human review and may contain bugs.
> - Nothing from this fork is submitted upstream: no AI-written pull requests, issues or comments, as required by PCSX2's [AGENTS.md](AGENTS.md).
> - It's very possible that this is the first and only version of this modification, since it's based on a personal theory and experiment, which was successfully verified. Every computer and game is different, so optimal performance isn't guaranteed in all scenarios. Please don't bother the PCSX2 developers—they have nothing to do with this fork. 
> - You are free to fork this repository and make your own improvements and modifications. 

PCSX2 is a free and open-source PlayStation 2 emulator. This fork (branch `fg-exp`) adds **frame generation** with Intel Xe Frame Generation (XeFG), fed with motion vectors rebuilt from the GS draws. For everything else, see the original project: <https://pcsx2.net>.

A BIOS dumped from a PS2 console you own is required. This repository does not and will not include BIOS files, games, keys or any other protected data.

## Current status

Windows x64 only, **Direct3D 12** renderer with hardware rendering. Everything is **experimental**: it was tested on only a few games, on one PC with an i7 12700k, RTX 3090 and a 180 Hz G-Sync Compatible monitor. Results depend on each game.

The goal is a safe "set and forget" setup: turn it on and play. Everything else keeps PCSX2's standard configuration, and community patches work as usual.

| Feature | Where |
| --- | --- |
| Intel XeFG frame generation (2x) | Graphics → Post-Processing |
| Multi frame generation 3x-6x on NVIDIA/AMD. Uses an unofficial unlock of the XeFG library; see *Licenses* | Same |
| Automatic multiplier (default), and optional dynamic multiplier with a target rate | Same |
| Motion vectors rebuilt from the GS draws, with a light mode when the GS thread can't keep up | Same |
| Skip Game Motion Blur (off by default) | Same |
| Statistics overlay (fps, VRR, latency), off by default, and debug views | Same |
| Multiplier and displayed frame rate shown live in the on-screen display and the status bar | Settings → On-Screen Display |
| Vsync, VRR and frame pacing chosen automatically | — |
| Right-click menu on the game with every frame generation option (pauses the game while it is open) | Game window |
| Hotkeys | Settings → Hotkeys |
| Interface texts of the fork translated to 37 languages. Machine translated, needs proper testing; the statistics overlay is in English only | — |
| Improvements from the [PCSX2 Performance Fork](https://github.com/LWTS-Dev/pcsx2-performance): EE/VU/IOP overclocks, faster disc reads, Ordered Alpha Test, adaptive texture cache, Vulkan changes and more. Every option is off by default; see *Changelog* | Settings → Advanced, Graphics |
| Local build with `build.bat` (GitHub workflows removed) | Repository root |

Known issues:

- Frame generation holds back one rendered frame, which adds input lag.
- Menus and videos have no motion vectors: XeFG only does its own basic blending there.
- Geometry that can't be matched with the previous frame only gets an estimated motion. Fast objects can smear.
- Games that keep missing frames stay uneven: the generated frames follow the game's own rhythm.
- Motion blur drawn by the game shows as a double image in the generated frames. Skip Game Motion Blur removes most of it, but also skips a crossfade between two scenes.
- A multiplier whose displayed rate is above the monitor's refresh rate can't be shown in full. Use Auto.
- Needs proper testing on AMD and Intel GPUs, FreeSync, several monitors, 240 and 360 Hz displays, and CPUs with few cores.

## How to use it

1. Choose the **Direct3D 12** renderer in Graphics settings.
2. Turn on **Enable Xe Frame Generation** in Graphics → Post-Processing, or in the right-click menu.
3. Leave the multiplier and the motion vectors on **Auto**.
4. With a VRR display (G-Sync/FreeSync) play in **fullscreen**. In a window the desktop compositor always shows the frames on the fixed refresh grid.

The hotkeys change the running settings only, not the saved ones, like PCSX2's other graphics hotkeys:

| Hotkey | Action |
| --- | --- |
| Ctrl+F1 | Frame generation: off, on with geometry motion, lite (interpolation only, no motion data) |
| Ctrl+F2 | Automatic/manual multiplier (manual starts from the multiplier Auto was using) |
| Ctrl+F3 | Statistics overlay |
| Ctrl+F4 | Dynamic multiplier: on, on with alternating multipliers, off (from a fixed multiplier it goes straight to dynamic; off leaves Auto) |
| Ctrl+Page Up / Page Down | Multiplier up / down (switches to manual, 2x to 6x) |

Switching between 2x and 3x or more, or turning frame generation on or off, briefly restarts the renderer.

## How the idea came about

Frame generation tools that work outside the game, such as Lossless Scaling or NVIDIA Smooth Motion, only see finished images. They have to guess motion with optical flow, which breaks on HUDs, transparency and fast objects. Modern games feed DLSS-G, FSR or XeFG with the engine's own motion vectors and depth instead.

A PS2 game has no such vectors. Its engine never computes per-pixel velocity. But an emulator sees every triangle the game sends to the Graphics Synthesizer (GS), every frame. The theory behind this fork: **the emulator can rebuild real, geometry-based motion vectors from the GS draw stream**, and give a frame generator better input than any image-only tool.

![GTASA](assets/FGMVD.gif)
*XeFG X3: 50 fps > 150 fps | motion vectors debug views | Grand Theft Auto: San Andreas - Rockstar Games - All Rights Reserved.*

[A short gameplay video recorded at 180 fps](https://drive.google.com/file/d/1AuOfWIX0BB_wo5CXWJNKZq8bG1Un46br/view?usp=drive_link)* *a high-refresh rate monitor is required to display the video correctly after the download | captured with [OpenREC](https://github.com/Mixomo/OpenREC)*

**Intel Xe Frame Generation (XeFG)** was chosen because:

- **Its SDK is openly and publicly available.** It is published on GitHub ([intel/xess](https://github.com/intel/xess)), with headers, documentation and samples, and may be redistributed. The runtime DLLs themselves are binary-only, under the Intel Simplified Software License.
- **Nothing private is injected.** It is integrated the way the SDK documents. There are no NVIDIA DLLs and no code injected into other programs.
- **It is vendor-neutral.** It runs on any DirectX 12 GPU and takes application-provided motion vectors and depth.

## How it works

### 1. Recording the draws (`pcsx2/GS/GSMotionVectors.cpp`)

The PS2's vector unit VU1 transforms vertices with the game's matrices before they reach the GS. The GS only receives **screen-space vertices**: X/Y in pixels, a depth value Z, and Q = 1/w for perspective-correct texturing. There is no object ID, no matrix and no velocity.

For every draw, `GSState::FlushPrim` records the triangles, with positions, normalized depth and each vertex's texture coordinate.

- Only **depth-writing triangles** are used for motion: they are the stable, opaque surfaces. Sprites are mostly HUD and post-processing, and transparent effects rarely write Z.
- Draws are grouped **per framebuffer**. A 25/30 fps game spreads one frame over several vsyncs, so a frame is complete only when its buffer is displayed.
- **Off-screen rendering:** when the 3D is drawn elsewhere and copied to the display buffer with sprites, the buffer with the most 3D draws is used. If the copy stretches or moves the picture, motion vectors and depth follow it. The frame is set aside at the moment it is copied: most games copy it after the vsync, and by the next one the buffer already holds a newer frame than the one on screen. With double buffering, a buffer's frame waits until that buffer is displayed. Needs proper testing in games that compose the picture from several buffers.

The GS thread is the emulator's bottleneck, so it only copies each draw into an arena. A recording thread converts and matches the draws while the frame comes in, up to 8 worker threads (hardware threads minus 4) do the rest, and the GPU maps the vertices to the window.

### 2. Matching draws between frames

Each 3D draw is matched with "the same" draw of the previous displayed frame:

- **Signature:** texture, Z format, primitive type, texturing and blending. The framebuffer address is left out, because double-buffered games alternate it every frame. The texture is identified by its contents (a hash of samples of every upload), because games that stream textures put the same one somewhere else every frame.
- **Same vertex count**, and the **closest centroid**, measured both from the same place on screen and from where the last frame's camera motion predicts the draw.
- **Consistency:** every vertex's motion must stay close to the motion of the draw's centroid.

Draws that fail get a second pass **by texture coordinates**: a model vertex keeps its coordinate whatever the camera does, so vertices are paired through the coordinates that appear only once in each draw. The pairs must agree on one motion, and with the neighbouring matched draws. This pass is skipped for a while when the emulator can't keep full speed.

A matched draw gets **per-vertex motion vectors**: its position now minus its position in the previous frame. A draw that repeats the vertices of a matched one (reflection passes, for example) takes its motion. If almost nothing matches, the frame counts as a scene cut and XeFG is told to reset its history.

### 3. Geometry without a match

- **Camera estimate:** rotation and parallax are fitted on the matched vertices and applied, per pixel on the GPU, to unmatched geometry and the background. A match that contradicts the camera, when another candidate agrees with it, takes the camera's motion.
- **Hole filling:** pixels that still have no motion take the surrounding one (a push-pull pyramid on the GPU). Without it they would stand still in the generated frames and jump in the real ones, which looks like a double image. The black side bars are left alone.

### 4. Skip Game Motion Blur (off by default)

Zoom, radial and shake blurs, and motion blur trails, blend a copy of the scene over itself. That already is a double image, and the generated frames multiply it. The GS follows where every buffer's content comes from, and with this option on, while frame generation runs, it skips blended draws that cover almost the whole screen with the same scene zoomed or moved, or with an older scene. Aligned effects (bloom, depth of field, colour grading) stay.

### 5. Motion vector modes

| Setting | What XeFG gets |
| --- | --- |
| Auto (default) | Game geometry. If the speed stays under 98% with the GS thread above 70% for about 3 seconds, it switches to light, with an on-screen message. It goes back after 8 seconds in a row at 98% speed or more with the GS thread under 60%. If it overloads again within 30 seconds, the next wait is twice as long (up to 64 seconds). |
| Game Geometry | Always the motion rebuilt from the draws. |
| Light (No Geometry) | Zero motion and depth, with no draw recorded or matched. XeFG interpolates on its own, at almost no GS thread cost. |

In menus and videos (no new 3D frame for half a second) XeFG gets zero motion and interpolates with its own blending.

### 6. Feeding XeFG (`pcsx2/GS/Renderers/DX12/GSDevice12FrameGen.cpp`)

Every frame, the device:

1. Rasterizes the motion vectors into a window-sized RGBA16F target with `motionvectors.fx`, with depth and a coverage tag per pixel (matched, unmatched or HUD).
2. Copies the depth buffer to R32F.
3. Tags these resources on the XeFG proxy swap chain, with identity camera matrices: the vectors are already full screen-space velocities.

XeFG then inserts the generated frames and handles the HUD with its default interpolation mode. Only the game area of the window is interpolated.

- XeFG runs under the classic "C" locale: its initialization fails where the decimal separator is a comma.
- XeFG requires Intel's low-latency library XeLL to be enabled. Its sleep call is not used, because PCSX2 paces frames itself.
- **3x-6x on NVIDIA/AMD:** the SDK limits other vendors' GPUs to 2x. Patches ported from an OptiScaler fork lift the limit in the loaded DLL, in memory and never on disk. Every byte is verified first, and any other DLL version stays at 2x.
- With frame generation on, a 25/30 fps game presents each frame only once, so XeFG never interpolates between two identical frames.

### 7. Vsync, VRR and pacing

The sync mode is chosen every frame, whatever PCSX2's own VSync setting says while frame generation is on:

| Situation | Present |
|---|---|
| Fullscreen with G-Sync, below the top of the range | Sync interval 0 with tearing allowed: the display follows the frames |
| Fullscreen with G-Sync, at the top of the range (60 fps × 3 on 180 Hz) | Fixed grid, with the emulator 0.3% slower so the present queue doesn't fill up |
| Window, or fullscreen without VRR, 2x below the refresh rate | PCSX2's normal vsync |
| Window, or fullscreen without VRR, 3x to 6x | Sync interval 0 without tearing, locked to the vblank through the frame limiter when a game frame lasts a whole number of refreshes |

- **Pacing (`XeFGPacing.h`):** above 2x the generated frames are spaced evenly on the wall clock, corrected with the time the GPU really finishes each one. Nothing waits on the present: where the vblank lock applies, the emulator's frame limiter is nudged a fraction of the error each frame, and the emulation speed stays at 100%.
- **Uneven rates** (50 fps × 3 = 150 on a fixed 180 Hz, 1.2 refreshes per frame): no vsync can space them evenly, only VRR in fullscreen can. The frames are still paced evenly up to the compositor, without the vblank lock: a game frame that isn't a whole number of refreshes has no fixed phase to lock to.
- **Games that change rate** (30 to 60 fps, for example): the pacer detects it and takes the new spacing in about 0.15 s.
- **Games that mix frame times:** bursts that keep coming late are moved earlier for a while; with alternating multipliers by less, and spread over the burst. The wait for the burst comes before the next frame is submitted, so a burst can't end with a frame from the future.
- **Thread pinning (Windows):** PCSX2's option now acts on the right threads, as a preferred processor plus a higher priority instead of a hard lock to one core, which made the EE thread wake up late.
- **VRR detection:** on NVIDIA the driver is asked (NVAPI, loaded at run time). On other GPUs it is deduced from the DXGI frame statistics.

### 8. Multiplier

- **Automatic (default):** with a fixed refresh rate, the multiplier that divides it evenly (60 fps × 3 = 180 Hz), or the largest one that fits. With VRR, the largest one under 95% of the maximum refresh rate.
- **Dynamic (off by default, with Auto):** follows the rate the game really runs at and aims at the refresh rate, or at a target chosen by hand. Turning it on sets the multiplier to Auto, and choosing a fixed multiplier turns it off. By default it uses whole multipliers, checks every raise and undoes the ones that show no more frames. Optionally it alternates two multipliers to land on the target, with less even motion (50 fps on 180 Hz: steps of 6.7 and 5 ms). With VRR the target stays under the top of the range.
- **Manual:** 2x-6x. In fullscreen with VRR, one that goes over the refresh rate is lowered to the largest that fits. Elsewhere it makes Present wait and slows the game down.

Once XeFG is set up for 3x or more it can't go back to 2x without recreating the swap chain, so Auto stays at 3x or more in that case.

### 9. Statistics and log

- **Statistics overlay:** XeFG status, multiplier, rendered and displayed frame rates, VRR, matching and input latency. When the frames come out uneven for more than two seconds it recommends VRR in fullscreen or, if it can reach the refresh rate, the dynamic multiplier with Alternate Multipliers. The latency goes from the emulator polling the host pad to presenting the frame emulated after it. It excludes the game's own latency, the GPU and the display; frame generation adds about one rendered frame on top.
- **Debug views:** motion vectors, depth, motion source and XeFG tags.
- **`Documents/PCSX2/logs/framegen.log`:** a summary every second while frame generation or the statistics overlay is on, overwritten every session: speed and thread loads (`[perf]`), rendered and displayed frames (`[xefg]`), spacing (`[pacing]`), display and VRR (`[present]`, `[display]`), latency (`[latency]`) and matching (`[mv N]`).

## Changelog

### 2026-12-16

- **Three later fixes from the [PCSX2 Performance Fork](https://github.com/LWTS-Dev/pcsx2-performance):**
  - The x86 code emitter encodes multiplies by a constant and some register moves correctly.
  - With *Precache disc into RAM*, sectors are copied straight from memory. SPU2 audio transfers are streamlined. Save states from earlier builds still load.
  - The debugger includes the elapsed CPU counter ticks when it reads or writes that counter.
- The fork's other new commits were left out:
  - Its large CPU, VU and GS rewrites clash with the motion vector code, and the fork itself measured no clear speed gain from them.
  - Its frame generation is an earlier copy of this fork's.
  - Its presentation changes would interfere with frame pacing.
  - Its extra GS memory only works with patched games.
- `framegen.log` also gets the per-second speed and thread loads (`[perf]`) when only the statistics overlay is on, so runs without frame generation can be measured.
- Tested on the 11-game battery with Direct3D 12 and frame generation, and on Vulkan without it (all games at full speed).

### 2026-12-13

- **[PCSX2 Performance Fork](https://github.com/LWTS-Dev/pcsx2-performance) integrated.** Its changes were merged on top of this fork and the newer official PCSX2 code:
  - **CPU and memory:** Enhanced Hardware profile, with EE cycle rate up to 600%, and VU0, VU1 and IOP clocks up to 500%. Also Double Graphics DMA Bandwidth, Extra Memory, and recompiler, VIF, DMA and IOP fixes.
  - **Disc:** faster read and seek rates (up to uncapped), and an optional background disc cache. The normal *Precache disc into RAM* option still works and has priority.
  - **Graphics:** Ordered Alpha Test (ROV, also on Direct3D 12), adaptive texture cache, and a readback fix.
  - **Vulkan:** all the fork's changes. Draws that use ROV share one render pass while their areas don't overlap, ROV shaders that don't read their own target run outside the pixel interlock, and the interlaced display writes its field directly. There are also present timing, upload heap, spin queue and swap chain changes. Frame generation is still Direct3D 12 only; the Vulkan changes need proper testing.
  - Kept from the official code instead of the performance fork: the FPU recompiler and the Big Picture interface, where the fork only had cosmetic changes.
- **All these options are off by default and should be chosen per game.** Measured on the 11 test games with everything on except Extra Memory:
  - Games limited by the emulated hardware gain a lot (one went from 46 to 60 fps, another from 30 to 60 fps).
  - **Without frame generation** (Vulkan), all 11 games ran at about 100% speed with every option on, Black included (60 fps).
  - **With frame generation, in some heavy games such as Black, they are counterproductive.** Black already runs at 60 fps without them (100% speed). With all of them on plus frame generation it drops to 81-95%, depending on the EE clock. There is no single culprit: the costs of the VU1 overclock, the adaptive texture cache and the Enhanced Hardware profile add up on the CPU threads with the motion vector work. Turning off any one of them brings it back to about 100%. For these games, leave the options off with per-game settings when using frame generation.
- **Extra Memory** makes save states from builds without it fail to load (32 MB against 128 MB).

## Building and updating

Requirements: Visual Studio 2022 17.10 or later (or 2026) with MSVC x64, and Git for Windows. The script downloads everything else (CMake, Ninja, dependencies, Intel XeSS SDK).

```bat
build.bat                    :: Release build (double-click works too)
build.bat devel -Run         :: Devel build, then start pcsx2-qt
build.bat -Help              :: all options
```

To bring in the latest official PCSX2 changes while keeping the fork's changes:

```bat
update.bat -DryRun           :: show incoming commits and files that could conflict (changes nothing)
update.bat                   :: merge upstream/master into the current branch
update.bat -Build            :: merge and build (add -UpdateDeps to download the dependencies again)
```

`update.bat` does the following:

1. Adds the `upstream` remote (official PCSX2) as read-only.
2. Creates a backup branch `backup/<branch>-<date>`.
3. Merges `upstream/master`.
4. Deletes again any GitHub workflows the fork removed and upstream changed.

If there are uncommitted changes, it offers to commit them or stash them. Any remaining conflicts are listed, with how to resolve them or undo the merge (`git merge --abort`). It never pushes.

More details are in [tools/build/README.md](tools/build/README.md) (in Spanish).

## Licenses

Follow the license of each part:

- **PCSX2** and this fork: [GNU GPL v3 or later](COPYING.GPLv3). The fork's changes are distributed under the same license. If you redistribute binaries, you must offer the corresponding source code.
- **Dependencies in `3rdparty/`** and the Windows dependency package: each keeps its own license (see their folders and license files).
- **Intel XeSS SDK** (XeFG, and XeLL, which XeFG uses internally): *Intel Simplified Software License*. It is not in the repository: `build.bat` downloads it to `.local/sdk/`, where its `LICENSE.txt` and `third-party-programs.txt` are. That license only allows redistributing the binaries **unmodified**. The 3x-6x unlock is experimental and for personal use: do not distribute modified Intel DLLs.
- Games, BIOS and trademarks (PlayStation, game titles) belong to their owners.

## Credits

- **The [PCSX2 team](https://pcsx2.net) and [contributors](https://github.com/PCSX2/pcsx2/graphs/contributors)**, authors of [the emulator](https://github.com/PCSX2/pcsx2) all of this is built on.
- **[LWTS-Dev](https://github.com/LWTS-Dev)'s [PCSX2 Performance Fork](https://github.com/LWTS-Dev/pcsx2-performance)** (GPL v3), for the CPU, disc, graphics and Vulkan improvements integrated into this fork.
- **Intel**, for XeSS Frame Generation and XeLL ([Intel XeSS SDK](https://github.com/intel/xess)).
- **[Coldwood1026](https://github.com/Coldwood1026)'s [OptiScaler fork](https://github.com/Coldwood1026/OptiScalerDp4aUnlock)** ([source pull request](https://github.com/Dedushque/OptiScaler/pull/1)), for the XeFG multi frame generation unlock and pacing method, and the original [OptiScaler](https://github.com/optiscaler/OptiScaler) project.
- **PCSX2's [Crowdin translators](https://crowdin.com/project/pcsx2-emulator)**, for the original UI translations.
- **Third-party libraries**: [Qt](https://www.qt.io), [SDL](https://www.libsdl.org) and the others in [`3rdparty/`](3rdparty).
- **fg-exp fork**: [Mixomo](https://github.com/Mixomo) (idea, testing and direction), with code and documentation written with AI assistance ([Claude Code](https://claude.com/claude-code), by [Anthropic](https://www.anthropic.com)).

- **Illustrative Example:** Grand Theft Auto: San Andreas - Rockstar Games - All Rights Reserved.

---

Original project: [PCSX2](https://github.com/PCSX2/pcsx2) · [website](https://pcsx2.net) · [contribution guide](https://pcsx2.net/docs/contributing/)
