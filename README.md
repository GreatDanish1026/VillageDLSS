# VillageDLSS 2.1.0

REFramework plugin for **Resident Evil Village** (DirectX 12) that replaces the game's TAA
with **NVIDIA DLSS** or **AMD FSR 3.1 / FSR 4**, and adds **DLSS or FSR frame generation** and
**DLSS Ray Reconstruction** for the ray-traced lighting and reflections. The game
only has FSR 1 (a spatial upscaler); this gives it native anti-aliasing (DLAA) and upscaling from
Quality to Performance, with the game's bloom, tonemapping (and RenoDX HDR) and sharpening on top of the upscaled
image.

DLSS: NVIDIA RTX graphics card (frame generation: RTX 40/50). FSR 3.1: any DirectX 12 graphics
card; FSR 4: Radeon cards that support it (AMD's runtime picks). Needs **REFramework**, which comes with it (a nightly build: the stable
release v1.5.9.1 crashes with frame generation). **ReShade isn't needed any more** (2.0): VillageDLSS hooks the game's DirectX 12
calls itself. ReShade can stay installed for other add-ons such as RenoDX HDR, which still work
with it.

## What's new in 2.0

- **2.1.0**: the render resolution no longer flips back and forth when something else changes the game's render scale (thanks colardocookie); Ray Reconstruction logs when and why it stops. (RE2DLSS, RE3DLSS and RE4DLSS 2.1 add path tracing; Village's engine
  doesn't have the path tracer, so VillageDLSS doesn't offer it.)
- **2.0.3**: works with REFramework's stable release v1.5.9.1 too, and REFramework now comes
  with VillageDLSS.
  - **REFramework included** (nightly build 01467, `dinput8.dll`): the stable release v1.5.9.1
    crashes the game as soon as frame generation starts (its own overlay keeps room for only
    three back buffers, frame generation's swapchain has six; fixed in REFramework's nightly
    builds). If an older REFramework is installed later, VillageDLSS keeps frame generation off and
    says why in its menu instead of crashing.
  - **VillageDLSS's settings show in REFramework's menu with the stable release**: they were only shown
    with REFramework's newer plugin API, though v1.5.9.1 has everything they need.
  - **Stuck on "waiting for TAA" with ReShade installed**: when REFramework loaded VillageDLSS at the
    same moment ReShade hooked DirectX 12, ReShade could overwrite VillageDLSS's hook and the game's
    graphics device went unseen. VillageDLSS now checks its hook before the game creates the device
    and hooks again on top of ReShade's.
- **2.0.2**: crash fixes, tested in every combination of ReShade on/off, DLSS / Ray
  Reconstruction / DLSS frame generation and FSR / FSR frame generation, with resolution changes.
  - **Crash right after starting without ReShade and with frame generation off** (any graphics
    card): VillageDLSS's hooks on the game's swapchain, REFramework's and Steam's overlay's called each
    other in a loop. The game's own swapchain is now left alone and REFramework hands VillageDLSS its
    frames.
  - **Crash creating Ray Reconstruction with ReShade and DLSS frame generation**: NVIDIA's runtime
    now always gets the same kind of DirectX 12 objects from DLSS as from frame generation.
  - **Crash changing the resolution with FSR frame generation**: it reused the previous
    frame's textures, which the resize had freed.
  - Two fixes found in RE4DLSS 2.0.0: buffers that other code (such as a driver library)
    creates are found, and with ReShade installed DLSS no longer mixes ReShade's objects
    with the ones underneath.
  - Crashes are logged in `VillageDLSS.log` with where they happened, also outside VillageDLSS, and
    `VillageDLSS-crash.dmp` is now written properly (it was empty before).
- **No ReShade needed.** VillageDLSS is now one REFramework plugin (`reframework\plugins\VillageDLSS.dll`)
  with its own DirectX 12 hooks; everything it does is unchanged. With ReShade installed (for
  RenoDX HDR, for example), the two work together.
- **Settings in REFramework's menu** (Insert), saved in `VillageDLSS.ini`; 1.x's settings come over.
- The separate `VillageDLSS_Reflex.dll` plugin is gone (it's part of `VillageDLSS.dll`).

## What it does

- **DLSS or FSR 3/4 in place of TAA** (F9 to switch on and off): DLSS Super Resolution 310.9.16,
  or AMD FSR (SDK 2.4.0: FSR 4 where the GPU supports it, FSR 3.1 elsewhere), takes the game's own
  colour, depth, motion vectors and camera jitter.
- **Upscaler**: Auto (default: DLSS on RTX cards, FSR otherwise), DLSS, or FSR 3.1 / FSR 4.
- **Render resolution**: Native (100%: DLAA, or FSR's native anti-aliasing), Quality (67%),
  Balanced (58%), Performance (50%) or Ultra Performance (33%) set the game's render scale (its Image Quality setting) while
  upscaling is on, and keep it there if the in-game slider moves. "Game's Image Quality slider"
  leaves it to the menu. This needs REFramework: the bundled script
  `reframework\autorun\VillageDLSS.lua` sets the render scale.
- **Upscaling**: below 100%, DLSS/FSR render the full output resolution, and the game's
  bloom, tonemapping/colour grading (and RenoDX's HDR, if installed) and sharpening run on it at full resolution. The HUD is drawn as usual. The game's sharpening (its Sharpness setting) runs on the upscaled image; the Advanced tab
  can switch that off.
- **Frame generation**: Off (default), DLSS 2x / 3x / 4x / Dynamic (NVIDIA Streamline 2.14.16,
  RTX 40/50; 3x and 4x need an RTX 50; with NVIDIA Reflex), or FSR 2x (any DirectX 12 card). It
  uses the game's depth, motion vectors and camera, works with either upscaler (and with the
  game's own TAA), and gets the picture without the HUD so the HUD doesn't warp. Exclusive full
  screen works. Switching it on, or between DLSS and FSR, takes a game
  restart.
- **Lower latency with DLSS frame generation** (1.3.5): Reflex's wait now happens right before
  the game reads input (keyboard and mouse, controllers), through REFramework (since 2.0 inside
  VillageDLSS.dll itself), instead of after the game had already read the frame's input. In testing it
  cut the time from input to the finished frame from about 25 ms to about 15 ms (frame generation 2x)
  at the same frame rate. **NVIDIA Reflex**: On, or On + Boost (keeps the GPU's clocks up).
- **Sharper textures at lower render sizes** (on by default): a mip bias of log2(render scale) on
  the game's material textures, as NVIDIA recommends. It follows the render resolution as it changes, without a restart.
- **DLSS model**: Automatic (default: K, M at Performance, L at Ultra Performance, as NVIDIA recommends), or K, J, L or M (DLSS 4.5) at every resolution, or NVIDIA's default.
- **Game exposure** (on by default, Advanced tab): DLSS and FSR 3.1 get the picture's real exposure (the game's colour is already exposed) instead of
  estimating it themselves: steadier brightness and less ghosting when the lighting changes. FSR 4 measures its own
  (1.3.0 gave it the game's too, which crashed games on Radeon cards).
- **Effect mask** (on by default, Advanced tab; 1.3.3): the game's anti-aliasing has no mask for
  particles, fire, smoke and other effects, so the add-on makes one: it compares the picture just
  before the game draws its effects with the picture after. DLSS, Ray Reconstruction and
  FSR then trust the current frame more there, against ghosting and smearing on effects. The
  Advanced tab can show the mask, for testing.
- **Motion vectors without the camera jitter** (on by default, Advanced tab; 1.3.3): the game's motion
  vectors include each frame's camera jitter; DLSS, Ray Reconstruction, FSR and frame generation now
  get them without it.
  With the jitter, DLSS left soft blocky patches on still faces at Performance, and Ray Reconstruction
  made Ethan's head and hands flicker.
  A second switch keeps frame generation on the game's own motion vectors.
- **Full-resolution reflections** (off by default, Settings tab): the bundled REFramework script
  makes the game ray trace its reflections at the full render resolution instead of a reduced one:
  sharper reflections, especially with Ray Reconstruction, at a GPU cost. (Resident Evil Village may ignore this setting.)
- **Sharpening** (Settings tab, off by default): extra contrast-adaptive sharpening of the upscaled
  image (AMD's RCAS): after DLSS and Ray Reconstruction, or FSR's own for FSR.
- **Ray Reconstruction** (DLSS only, off by default): with the game's ray tracing on,
  NVIDIA's DLSS Ray Reconstruction 310.9.16 replaces DLSS Super Resolution. It upscales and cleans up
  the noise in the ray-traced lighting and reflections, with guides built from the game's
  G-buffer and camera. **Ray Reconstruction model**:
  NVIDIA's default, D, E or F; an override in the NVIDIA App takes precedence. Ray Reconstruction works on
  top of the game's own ray tracing denoiser; the Advanced tab can skip the game's frame-to-frame
  denoising (noisier in this game) or all of it. Advanced also shows the surface pictures Ray
  Reconstruction gets (colour, reflectivity, normals, roughness). Without ray tracing (menus,
  some scene changes, or ray tracing off) it uses Super Resolution.

Settings are in REFramework's menu (Insert key) under **VillageDLSS**: what's running at the top,
then Settings, Status and Advanced tabs. They're saved in `VillageDLSS.ini` next to `re8.exe` (2.0
copies 1.x's settings from `ReShade.ini`'s `[VillageDLSS]` section the first time).

## Install

**Updating from 1.x**: uninstall VillageDLSS 1.x first (in Fluffy Mod Manager, or delete
`VillageDLSS.addon64` and `reframework\plugins\VillageDLSS_Reflex.dll`). While `VillageDLSS.addon64`
is still there, 2.0 stays off and says so in its menu section, so the two never run together.

**With Fluffy Mod Manager**: put `VillageDLSS-2.1.0.zip` in Fluffy Mod Manager's `Games\RE8\Mods`
folder (or drag it onto the manager) and enable it. It installs into the game folder:

- `reframework\plugins\VillageDLSS.dll` (the plugin: everything VillageDLSS does, including Reflex's
  lower-latency timing)
- `dinput8.dll` (REFramework, nightly build 01467: see step 1 below)
- `nvngx_dlss.dll` and `nvngx_dlssd.dll` (NVIDIA's DLSS and Ray Reconstruction runtimes, 310.9.16)
- `streamline\` (NVIDIA's frame generation runtime, Streamline 2.14.16, with copies of
  `nvngx_dlss.dll` and `nvngx_dlssd.dll`)
- `amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll` and
  `amd_fidelityfx_framegeneration_dx12.dll` (AMD's FSR runtime, SDK 2.4.0)
- `reframework\autorun\VillageDLSS.lua` (sets the render scale for the render resolution dropdown)
- `VillageDLSS-README.md`, `VillageDLSS-THIRD_PARTY_NOTICES.txt`, `VillageDLSS-licenses\`

**By hand**: copy the contents of the zip's `VillageDLSS` folder into the game folder (where
`re8.exe` is), leaving out `modinfo.ini`.

Then:

1. REFramework comes with VillageDLSS (`dinput8.dll` next to `re8.exe`, nightly build 01467; it
   replaces a REFramework already installed there). VillageDLSS loads as its plugin. Any REFramework with
   plugin API 1.10 or later runs VillageDLSS, but frame generation needs one built on 2025-03-08 or
   later: the stable release v1.5.9.1 keeps room for only three back buffers while frame
   generation's swapchain has six, so its own overlay crashes the game ("Fatal D3D error (7)").
   With such a REFramework VillageDLSS keeps frame generation off and says why in its menu.
2. In the game, keep Anti-Aliasing on TAA (DLSS/FSR replace that pass) and FidelityFX Super
   Resolution off.
3. Open REFramework's menu (Insert), VillageDLSS: upscaling is on by default (DLSS on RTX cards, FSR
   otherwise); pick a render resolution and, if you like, frame generation.

If the NVIDIA App has a DLSS model override for the game, it takes precedence over the model here.

## Notes

- 2.0 tested at 3840x2160 in exclusive full screen on an NVIDIA RTX card, with ReShade + RenoDX HDR
  still installed: DLSS at DLAA, Quality and Performance, Ray Reconstruction, FSR 3.1 upscaling, the
  effect mask, DLSS frame generation 2x, Reflex at input, the settings in REFramework's menu, and the
  game's switches into exclusive full screen (swapchain resizes). The hook layer is the same as the
  other 2.0 RE add-ons' (RE2DLSS's also tested without ReShade). 2.0.2 also tested (NVIDIA card) in every combination of ReShade on/off with DLSS, DLSS
  frame generation, FSR and FSR frame generation, with resolution changes.
- 2.0 is new code under the hood (its own DirectX 12 hooks in place of ReShade's): if something
  that worked in 1.3.5 doesn't, `VillageDLSS.log` next to `re8.exe` is the place to look, and 1.3.5
  can still be installed instead.
- Works with REFramework: REFramework hooks NVIDIA's frame generation DLL in a way that would hang
  the game at launch; the add-on steps around that hook while the game's swapchain is created.
- FSR 3.1/4 and FSR frame generation through this add-on are untested on Radeon cards so far.
- AMD Radeon (DirectX 12): 1.3.4 finds the camera constants on Radeon systems too (fix contributed by a Radeon user, RE7DLSS pull request #3); before, some Radeon systems reported "camera constants (SceneInfo) not found" and the add-on stayed off. Not tested on Radeon here.
- A few frames during loading may show the game's own upscaling; that's expected.
- The render scale the dropdown sets is the game's Image Quality setting, so the game saves it in
  `config.ini`. With upscaling off (F9) or the dropdown on "Game's Image Quality slider", the
  script puts the game's previous value back.
- `VillageDLSS.log` next to `re8.exe` records what the add-on did and why it fell back, if it did;
  `streamline\sl.log` is NVIDIA's frame generation log.

## Building

`build.ps1` builds `bin\VillageDLSS.dll` (the REFramework plugin) with Visual Studio 2022's C++ tools
(MSVC): `-Install` copies it, the NVIDIA and AMD runtimes and the REFramework script into the game
folder (switching off a 1.x install there);
`-Package` makes the Fluffy Mod Manager zip in `bin\release`. The runtimes aren't in the
repository: put NVIDIA's signed `nvngx_dlss.dll` and `nvngx_dlssd.dll` 310.9.16 in `third_party\bin`, the Streamline
2.14.16 release's `bin\x64` in `third_party\streamline\bin\x64`, and AMD's signed FSR SDK 2.4.0 DLLs
(`Kits\FidelityFX\signedbin`) in `third_party\fidelityfx\bin`. `src\rdx` is the DirectX 12 hook
layer that serves ReShade's add-on API in place of ReShade (from RE2DLSS 2.0.0, whose
`probe\FINDINGS.md` explains why a REFramework plugin can do this; Village needed `D3D12CreateDevice`
hooked in its code, as it holds the function's address from before plugins load). `docs\FINDINGS.md` describes how the
game renders and what the add-on changes (RE2DLSS, RE3DLSS and RE7DLSS are forks of it); `docs\FRAMEGEN.md` covers FSR and frame
generation.

## Licence

MIT (see `LICENSE`). Third-party code and NVIDIA's and AMD's runtimes: `THIRD_PARTY_NOTICES.txt`.
