# Theo's Render Pipeline — Standard, 0.8.0

Version 0.8.0 adds experimental Frame Warp. It works with frame generation
on or off and starts disabled. In **Frame generation > Reflex 2**, choose
**TRP** for the built-in shader or **NVIDIA** if you have a compatible runtime.
Neither edition includes `nvngx_latewarp.dll`.

Version 0.7.9 fixes invisible third-party D3D11/ImGui overlays (such as
Resonance Hub v2.1.1) that obtain their device via `IDXGISwapChain::GetDevice()`
under ENB, routing `IID_ID3D11Device` to the registered game-facing device so
draws reach TRP's native UI hooks instead of the unhooked inner host context.
See CHANGELOG.md.

Version 0.7.8 fixes floating quest marker visibility and 1-frame camera lag
under `WorldAttachedUI` (now opt-in by default via `[FrameGeneration]
WorldAttachedUI=false`) by reprojecting captured 3D marker positions to the
current frame's camera in `HUDMenu::PostDisplay`, and suspends frame generation
across alt-tab, focus loss, window occlusion, and long `Present` gaps with a
host queue drain and 6-present warm-up on resume. See CHANGELOG.md.

Version 0.7.7 adds world-attached HUD icon interpolation under frame generation
(BTPS, Floating Damage, FloatingQuestMarker / Status Indicator Framework, and
BTPS-positioned moreHUD widgets routed into HUD-less post-NR with per-icon
motion vectors and every-frame marker sync; `[FrameGeneration] WorldAttachedUI=true`).
AMD HIP/ZLUDA NR + FSR 3.1/4 and Vulkan NR probe diagnostics are in Universal.
See CHANGELOG.md.

Version 0.7.6 adds Native AA (`100% | Native`, `QualityLevel=5`) for XeSS,
FSR 3.1, and FSR 4, and fixes compatibility with Community Shaders Video Fix
(`CSVideoFix.dll`) and other MinHook-based DXGI hooks by preserving DXGI vtable
slots via inline entry detours. See CHANGELOG.md.

Version 0.7.5 adds experimental ANR frame generation (bring your own runtime),
unified `[FrameGeneration]` settings, experimental GOG Skyrim 1.6.1179 support,
non-ASCII path handling fixes, and internal refactoring on top of 0.7.4. The
Radeon NR and FSR 4 backends are in Universal; Standard lists them greyed out.
See CHANGELOG.md and the ANR section at the end of this file.

Version 0.6.4 adds experimental FSR 3.1 upscaling with AMD's runtime included,
keeps NR's Every other frame working at low frame rates and stops the
first-menu freeze on GTX 10. See CHANGELOG.md.

Version 0.6.3 runs NR during the fade-in after a load and keeps NR's change on
its side of edges below 100% NR Input. See CHANGELOG.md.

Version 0.6.2 adds a clearer NR runtime list and NR Input above 100%. TRP
Fast, faster NR kernels for RTX 30, is in Universal. See CHANGELOG.md.

Version 0.6.1 fixes the Steady frame limit lowering its cap without end, keeps
DLSS and DLSS-G available on RTX cards whose driver does not report the GPU
architecture, and warns when video memory is full. See CHANGELOG.md.

Version 0.6.0 adds experimental GTX 10 NR in Universal, NR failure recovery
with Apply retry, the CS / Bottled Shaders Baseline pack, loading/menu fixes and
Even NR pacing under Lab (off by default). See CHANGELOG.md and the setup notes
below.

Universal adds experimental Neural Rendering on GTX 10 (Pascal, sm_61), using
NVIDIA NR 310.9.16 and Universal's compatibility pack. Tested on a GTX 1070 Ti;
other GTX 10 cards are untested, please report your results. Use driver 582.78 or
a newer compatible Pascal (R580) driver. NR stays off by default: select Runtime
Automatic, enable NR and Apply. Start with one pass before upscaling. There is no
fixed VRAM minimum, but a live memory check may refuse NR on smaller cards and
explain why. In Standard, DLSS, DLAA and DLSS-G require RTX hardware.
GTX 10 defaults to XeFG. Universal also offers experimental DLSS-G x2,
x3 and x4 on GTX 10 with 8-bit SDR output.

Version 0.5.7 adds an experimental option, `ReShadeGameDevice`, that runs
ReShade on the game's own device, so add-ons work the way they do without TRP
(see **ReShade on the game's device**). It also fixes a freeze when XeFG's
presenter was rebuilt during play, for example after changing its tensor model
or depth. See CHANGELOG.md.

Version 0.5.6 resets DLSS, NR and frame generation history when the world
map opens or closes and on the first frame of the world after a load, and
resets DLSS on a camera cut even with NR off. Motion vectors and depth now come
from the game's own targets, so another mod's texture of the same shape can no
longer become their input. It also fixes NR switching on and off in near-black
scenes, accepts key names for ToggleOverlay and gives a second Skyrim running
at the same time its own log. See CHANGELOG.md.

Version 0.5.5 lets the mouse wheel scroll the menu, changes one NR pass's
network without restarting the others, and starts the game with normal
presentation instead of failing when NVIDIA's Streamline cannot start. VSync
Auto now follows DLSS-G's own VSync requirement. It fixes Every third frame
(Lab) smearing moving detail, Save as default turning NR off while its runtime
was missing, a crash with mods that check textures through the game's device,
and XeFG refusing to start in very large load orders. See CHANGELOG.md.

Version 0.5.4 fixes saves waiting until a menu opened when Skyrim's depth of
field is off, saves Photo Mode photos with TRP's finished frame at the output
resolution, lets about 70 more menu texts be translated and fixes the menu
cursor disappearing at 75% zoom. Lab mode adds an Every third frame switch to
NR's Model rate. See CHANGELOG.md.

Version 0.5.3 adds menu languages: the menu's text now comes from a language
file, and Simplified Chinese is included (pick it with the button next to Zoom).
PrintScreen screenshots now save TRP's finished frame at the output resolution.
The Steady frame limit no longer drifts, and NR Model rate no longer recommends
it. See CHANGELOG.md.

Version 0.5.2 adds up to five NR passes, an NR Model rate that runs the model on
every other frame for roughly half NR's GPU cost (best with 2x frame generation),
and Frame generation > Frame limit with a Steady mode that evens out frame times.
It also fixes the vanilla main menu disappearing, NR stopping while the interface
is hidden, and a possible XeFG freeze when gameplay starts. See CHANGELOG.md.

Experimental **Image > Mode > FSR 3.1** (`UpscaleType=5`) and **FSR 4** (`UpscaleType=6`) use AMD's
official FSR SDK 2.4 runtime. FSR 4 is official on Radeon RX 6000 or newer; Universal can also run it,
experimentally, on RTX and Intel Arc (restart, about 4 to 5 times FSR 3.1's cost), but not on GTX 10.
The runtime is included here as
`SKSE/Plugins/TheosRenderPipeline/AMD/amd_fidelityfx_loader_dx12.dll` and `amd_fidelityfx_upscaler_dx12.dll`
beside AMD's MIT notice `FSR-LICENSE.txt`. FSR 3.1 needs no tensor cores. XeSS/FSR can
switch with Apply at the current render size; render-scale changes require save
and restart. NR and native UI composition remain available. Defaults are
unchanged: DLSS on RTX, XeSS elsewhere. FSR has no reactive mask yet, so fire,
particles and spell effects may smear. See THIRD-PARTY.md for attribution.

Version 0.5.1 adds NR comparison and tuning. Neural Rendering > Compare shows
NR on and off side by side (Split) and can hold one frame (Freeze frame) while
you change settings. Ratio reconstruction gains Exposure (Fixed or Adaptive),
Broad and Detail, a steady grid before upscaling, a guard that keeps grey
shading grey, and black NR shadows without bright specks. NR settings that
rebuild the model now pause for about half a second instead of several. In
Universal on NVIDIA, the XeFG tensor model now switches with Apply. See
CHANGELOG.md.

Version 0.5.0 redesigns the settings menu. Neural Rendering passes are folder
tabs with object rules inside each pass, short choices are segmented controls,
and presets are now called weather overrides (their files and settings are
unchanged). Object rules give each group its own strength, tone and structure in
each pass; object settings from 0.4.5 are not carried over. Frame generation adds
VSync Auto/Off/On and XeFG scene change sensitivity; Universal adds an optional
XeFG tensor model on NVIDIA. See CHANGELOG.md.

Version 0.4.5 fixes NR before upscaling when the interface is hidden, checks
RTX 20/30 driver prerequisites, stops repeated failed FG creation attempts,
and lets Automatic NR use an available compatible runtime when legacy 310.8
is missing. Both editions keep their runtime bundle, settings defaults and NR
controls. It also reduces repeated NR recording setup and avoids an
intermediate copy in applicable two-pass paths. Model inference is unchanged.
New gameplay acceptance is pending; see CHANGELOG.md.

Version 0.4.4 adds Automatic NR runtime selection and NVIDIA NR 310.9.16 on
RTX 20/30/40 through Universal's in-memory kernel pack. Install matching
Standard first, then Universal after it in MO2. Standard retains legacy NR
310.8 and the original NVIDIA 310.9.16 DLL. Universal adds the compatibility
pack and retains legacy INT8 for RTX 20/30. NR remains available in both
editions and defaults off. See CHANGELOG.md and the NR runtime notes below.

Version 0.4.3 adds a frame generation preset dropdown (NVIDIA Presets A, B and
C), bundles DLSS Frame Generation 310.9.16 for Preset C, adds an NR runtime
selector, and fixes flickering in dialogue with NR on. See CHANGELOG.md.

Version 0.4.2 fixes an offset copy and ghosting in generated frames while the
camera is underwater, most visible in first person near lights. It applies to
the vanilla and ENB routes; Community Shaders is unchanged.

Version 0.4.1 saves user settings separately so updates preserve them, corrects
UI alpha coverage, and adds startup troubleshooting hints. Standard keeps
official XeFG x2; experimental x3-x6 requires Universal.

Version 0.4.0 adds experimental Intel XeSS upscaling and XeFG frame generation
(official x2, with experimental x3-x6 supplied by Universal), selected automatically on AMD and other
non-NVIDIA GPUs. Standard includes Intel's runtimes. Both editions include a
Community Shaders override that keeps CS frame generation and Reflex off. NVIDIA
runtimes and defaults are unchanged; NR still requires NVIDIA RTX hardware.

Version 0.3.7 adds menu-key rebinding under Advanced > Menu key and live
experimental HDR output switching with Apply. The first HDR activation briefly
pauses frame generation; later switches are immediate. Save as default remembers
the menu key and HDR setting. Both editions retain NR and their existing
frame-generation routes, with unchanged NVIDIA runtime DLLs and feature defaults.

Version 0.3.6 adds automatic menu scaling and title-bar Zoom controls, with
an embedded font; no separate font installation is required. Save as default
remembers zoom, window geometry and the divider. GPU failure diagnostics retain
the first fault and support optional DRED evidence (off by default). Both editions
retain NR and existing compatibility routes; NVIDIA runtime DLLs are unchanged.

Version 0.3.5 enables DLSS-G UI recomposition by default to reduce HUD
ghosting; toggle it live under Frame generation. GPU retirement waits now
continue while the fence progresses, avoiding permanent black screens from
recoverable multi-second stalls, and log extended waits. A fence with no
progress still fails after 20 seconds. ReShade regression tests are expanded.
Both editions retain NR, existing compatibility routes and unchanged NVIDIA
runtimes. HDR remains experimental and defaults off.

RTX 20 users need Universal's compatibility path installed after Standard.
This edition supplies the retained runtime bundle and all 0.2.5 fixes.

DLSS/DLAA, native NVIDIA frame generation, Neural Rendering, NVIDIA Reflex and
native-resolution menus for Skyrim. The complete NVIDIA runtime bundle is included,
with Intel's XeSS, XeFG and XeLL runtimes and Intel's license.

Version 0.2.5 improves startup compatibility with existing renderer hooks,
including SSE Display Tweaks BorderlessUpscale and Community Shaders. Rejected
Save/Apply actions now show their reason, hidden dependent settings no longer
block unrelated edits, and startup diagnostics explain observed NVIDIA App
frame-generation override conflicts. NVIDIA runtimes and defaults are unchanged.

Version 0.2.4 adds a reorganized menu with live measurements beside settings,
a saved resizable layout and independent NR pass controls. NR keyboard shortcuts
are now opt-in to avoid shared-key conflicts. Existing runtime DLLs, the Nolvus
input correction and the VRAM-budget warning fix are retained. Peripheral
compression and combined preparation remain optional and default to off.

Version 0.2.2 enables NR with native DLAA, before or after anti-aliasing, and
adds startup identification and configuration diagnostics. The 0.2.1 startup
fix for saved 78% Ultra Quality DLSS is retained.

## Install

1. Install and enable this ZIP in MO2. Disable competing upscaler/frame-generation mods.
   If using Community Shaders, keep CS enabled and follow the CS setup below.
2. Enable Hardware-Accelerated GPU Scheduling in Windows graphics settings and
   restart your PC if you changed it. Use windowed or borderless mode in Skyrim.
3. Launch SKSE through MO2. Press End to open settings.

Use matching SKSE64 and Address Library for Steam Skyrim 1.5.97, 1.6.640,
1.6.1170 or 1.7.104, the x64 Microsoft Visual C++ runtime and a compatible
NVIDIA GPU/driver. In DLSS/DLAA modes, Standard requires native DLSS-G hardware
support even with frame generation off. RTX 40-series uses x2; higher
multipliers require native hardware/runtime support. RTX 30 requires Universal
installed after Standard, even with frame generation off; Standard alone cannot
initialize its host there. AMD and other non-NVIDIA GPUs use experimental XeSS
with Intel XeFG, selected automatically (with Community Shaders, CS upscales
with FSR on AMD and TRP adds XeFG). Standard offers Intel's official XeFG x2;
the experimental x3-x6 need Universal installed after Standard. Keep AMD Fluid
Motion Frames, Anti-Lag and other frame-generation or upscaler mods off. NR
requires NVIDIA RTX hardware. ENB is optional. Community Shaders and optional
ReShade setup are described below.

## Settings

Defaults are DLSS at 67%, preset K, sharpening enabled, frame generation x2 and
NR off. Enable Neural Rendering in the End menu; no separate NR download is
needed. Before DLSS/one pass is the default placement. After DLSS, two passes,
input scaling and tuning remain available. NR and frame generation are independent.
Both NR placements now work with native DLAA. At 100% NR input scale, both
process the native resolution, so placement alone does not reduce inference cost.

Apply changes this session. Save as default also saves settings and window
layout. Discard drops unapplied edits. DLSS/DLAA mode and render scale need a restart.

Saved settings are written to `SKSE/Plugins/TheosRenderPipeline.User.ini`, which
holds only the values you changed. No TRP package contains it (MO2 puts it in
Overwrite), so installing an update keeps your settings; `TheosRenderPipeline.ini`
holds the packaged defaults and updates replace it. Delete a line from the user
file to return that setting to its default. On first start, any custom values in
the winning `TheosRenderPipeline.ini` are imported into the user file once.
Keep your existing INI for that first start; values already overwritten by an
update cannot be recovered. Then use the new packaged INI for future updates.

To change the menu key, open **Advanced**, click the **Menu key** button and
press a new key, then Apply or Save as default. Escape cancels; **Reset to End**
restores the default. Pick a key your other mods and Skyrim controls don't use.
End, function keys, Insert, Page Up/Down, Pause and Scroll Lock also close the
menu while you type in a field; with other keys, click outside the field first.

If the NR DLL is removed, its controls become unavailable until it is restored
and Skyrim restarted; DLSS/frame generation remain available.

Live FPS and related measurements stay beside the controls. Resize the window
and drag the column divider to change the layout. The pipeline bar above the
tabs shows the applied rendering order. Advanced contains Lab mode for detailed
runtime information and the information needed for problem reports.

The Neural Rendering tab contains **Base** and named weather overrides. Overrides
change only their edited settings; other settings follow Base. Sharpening is here
too. Passes are folder tabs: **+** adds Pass 2, which follows Pass 1 until you edit
one of its settings; **Reset all to Pass 1** on its tab relinks it. Both passes use
the same placement, and two passes can substantially increase inference cost. See
[weather overrides](APPEARANCE-PROFILES.md).

## Community Shaders

Keep CS upscaling enabled. CS controls upscaling, render scale, sharpening and
colour; TRP supplies frame generation, Reflex and NR.

Both editions include these Community Shaders files:

- CS 1.9.1: `SKSE/Plugins/CommunityShaders/Overrides/TheosRenderPipeline_Upscaling.json`.
  This override keeps CS frame generation and Reflex off at startup. If you disable
  it in CS's Overrides tab, turn Frame Generation and Reflex off under CS Upscaling.
- Newer CS / Bottled Shaders: `SKSE/Plugins/CommunityShaders/Presets/Theos Render Pipeline/Theos Render Pipeline.json`
  and `SKSE/Plugins/CommunityShaders/Presets/Theos Render Pipeline/Baseline/TheosRenderPipeline_Upscaling.json`.
  Enable **Theo's Render Pipeline** under **Presets > Baseline** once, then restart
  Skyrim. The pack keeps CS frame generation and Reflex off and leaves CS upscaling
  unchanged. You can instead turn Frame Generation and Reflex off under CS Upscaling
  and restart.

Newer CS ignores the old Overrides file and may report it as an incompatible
old-format override. Both formats are included until CS's next stable release so
CS 1.9.1 still works. On newer CS, installing the files alone does not enable the
Baseline pack. If CS frame generation stays on or is forced, TRP may be unable to
start rendering and Skyrim closes after an explanation. If that prevents you from
opening CS, temporarily disable TRP, start Skyrim and turn Frame Generation off
under CS Upscaling. Close Skyrim, re-enable TRP and restart. You can then enable
the Baseline pack on newer CS and restart again. TRP does not change CS's settings files.

Bottled Shaders' default post-processing preset turns on Depth of Field, lens flare and colour grading; if near objects look blurred, turn off Depth of Field under Post Processing. With Bottled's Camera FX and frame generation on, TRP has Bottled draw its lens effects (rain, frost, blood on the lens) into a layer under the HUD, so frame generation sees them the way it sees the HUD (not yet tested in game). This works on Bottled builds TRP recognises (checked: V2 2.0.1), changes nothing on disk, and Lab > Bottled lens effects turns it off.

Assign CS a separate menu key, such as F8, to avoid End conflicts with
TRP or KreatE, or change TRP's key under Advanced > Menu key. Do not use F8 if
it is already assigned to ReShade or a capture tool.

Standard 0.1.4 was tested with Bottle's CS build/Effects 11 on Skyrim 1.6.1170
and an RTX 4080 SUPER, with native x2 and both NR placements. Other CS builds
need confirmation.
With CS, HDR is experimental and works only through CS HDR Display (tested with CS 1.9.1,
HDR Display 1.2.2 and Universal on one RTX 4080 SUPER; Standard is untested).
Enable Windows HDR and use borderless windowed. In CS's HDR Display settings, set
peak brightness to your monitor's value and start paper white near the Windows SDR
content brightness. Weathers built for ENB, such as NAT.ENB, need CS Effects 11
with a preset; without one the image is much darker in both SDR and HDR. Prefer
one NR pass or NR before upscaling; two full-resolution passes after upscaling
are expensive.
Without CS (for example with ENB), the experimental **Image > HDR output** setting
expands TRP's finished SDR image to HDR10 with its own paper white, peak and UI
brightness. It needs Windows HDR, is off by default and applies after saving and
restarting. Clipped highlights cannot be recovered. It has one ENB game test
(Universal, RTX 4080 SUPER); see the [HDR guide](https://github.com/theosw/theosrenderpipeline#hdr-experimental)
for its scope. Standard HDR gameplay is still unverified. Recurring NVIDIA
flip-queue errors remain unresolved; physical frame cadence and other GPUs are
unverified.

Bottled's new experimental NR implementation is not yet validated alongside
TRP NR. Its runtime can remain loaded even with its NR checkbox off, preventing
TRP NR from starting. Do not switch between the two NR implementations in the
same launch; a restart and isolated runtime ownership are required. This release
does not resolve that conflict.

## ReShade (optional)

Keep your existing ReShade installation, preset and hotkeys. **Disable SSE
ReShade Helper.** TRP supplies the effects and overlay stages. Effects run after
upscaling by default; use **Advanced → ReShade** to change this.
Changing placement may reload shaders. Give ReShade, CS and TRP different menu keys.

Close the ReShade overlay before taking a corrected screenshot. ReShade's
screenshot key keeps its folder, naming and format; after ReShade saves its file,
TRP replaces it with a subsequent real frame containing DLSS, NR and the HUD.
Keep the view still until the replacement finishes: this is not an exact capture
of the moment the key was pressed. Screenshot post-save commands see the original
ReShade file before replacement.

With the ReShade overlay open, HDR output, an unsupported format or a capture
failure, TRP preserves ReShade's original file (which may contain only the HUD).
Optional before-effects and overlay copies are unchanged. ENB's screenshot key
sees the image before DLSS and NR; Steam or Windows capture can capture the
displayed image without this replacement delay.

### ReShade on the game's device (experimental)

Set `ReShadeGameDevice=true` under `[Compatibility]` in TheosRenderPipeline.ini
and restart. ReShade then starts the way it does without TRP, on the game's own
D3D11 device, so add-ons see the game's device, its draws and one ordinary
Present per frame. ReShade's back buffer is the whole frame, the world with the
HUD over it, so a screenshot that TRP keeps as ReShade saved it (for example
with the overlay open) shows the world as well. ReShade's own menu is still
drawn over the HUD.

This needs ReShade with add-on support. It was tested with the full add-on
build of ReShade 6.8.0.2155 with an add-on loaded, offline and in game on an
RTX 40 card; HDR, Community Shaders and other add-ons are untested with it. If
it cannot start, or its frames keep failing, ReShade's effects and menu turn
off for the session, and the TRP log and **Advanced** say why; set it back to
`false` to use TRP's usual ReShade route.

The shared ReShade integration passed offline checks in both editions.
ReShade 6.8 was tested with Universal on Skyrim 1.6.1170, Cabbage ENB and
an RTX 4080 SUPER: ordinary 6.8.0.2158 and full add-on 6.8.0.2155, with
early NR and x4. Sky Reflection Fix's ReShade registration was excluded;
Rumble passed a separate initial test. Combined third-party add-ons,
Standard gameplay and CS with ReShade remain unverified. These were earlier
development builds; the exact 0.8.0 package has not been tested with ReShade.

MartysMods ReGrade+ (ReShade 6.6 or newer) used to crash the game while TRP
started ReShade: it prepares itself only in a device event that ReShade does not
send to TRP's ReShade runtime. TRP now sends ReGrade+ that event itself. This was
checked offline with ReGrade+'s build of 2026-03-13 on ReShade 6.8; gameplay is
untested. ReGrade+ grades an 8-bit copy of the frame, so it is meant for SDR;
HDR output with ReGrade+ is untested. If TRP cannot cover ReGrade+, for example
when its add-on file is renamed, TRP leaves ReShade effects and its overlay off
instead of crashing and shows the entry to add under `[ADDON] DisabledAddons` in
ReShade.ini (Advanced → ReShade and the TRP log).

RTX 20/30 frame-generation compatibility requires NVIDIA driver 570.65 or
newer; 572.16 or newer is recommended. An older detected driver stops startup
with an update message. If vendor FG feature creation fails, TRP retains the
first error and requires a restart instead of retrying every frame. Include
`TheosRenderPipeline.log` when reporting it.

## NR runtime notes

Use **Neural Rendering > Runtime > Automatic** for the default selection.
Standard supplies two NR DLLs: legacy `nvngx_dlssnr.dll` (310.8) and original
NVIDIA `nvngx_dlssnr_310.9.16.dll`. Universal supplies the adjacent
`nvngx_dlssnr_310.9.16.trpk`, the experimental GTX 10 asset
`nvngx_dlssnr_310.9.16_pascal_v1.trpk`, and legacy `nvngx_dlssnr_int8.dll`.

On RTX 20/30/40, Universal first tries the original 310.9.16 DLL with the
pack. RTX 20/30 use the community FP16 compatibility kernels; RTX 40 uses
TRP's FP8 kernels. RTX 50 uses NVIDIA's original kernels without a patch.
The installer verifies the complete runtime and pack hashes, original memory
bytes and all changes before use. The original 310.9.16 file is unchanged on
disk. A safe refusal falls back to legacy INT8 then 310.8 on RTX 20/30, or
310.8 on RTX 40. The known incompatible INT8 path is blocked on RTX 40.
Standard never installs compatibility kernels and keeps 310.8 on older GPUs.

The separate community and standalone RTX 40 310.9.16 DLLs are no longer
included. Explicit custom runtime choices remain available, including older
files supplied separately. If an explicit choice names a file you removed,
choose Automatic. Older default-runtime settings migrate to Automatic.
Install the matching Standard and Universal versions when updating. A merged
update may retain older separately supplied DLLs; these remain selectable.
Automatic uses the bundled GPU policy, while an explicit old choice stays
selected. Select Automatic to move that choice to the current default. Do not
remove legacy 310.8 or INT8 merely to update; both remain supplied for compatibility.

Keep the pack in `SKSE/Plugins/TheosRenderPipeline/NVIDIA/` and use the matching
Standard/Universal pair. Runtime labels put the version and precision first;
hover an entry to see its filename.

An earlier RTX 40-only kernel pack passed a scoped RTX 4080 SUPER / driver
610.88 game smoke test with two NR passes before upscaling at 3413x960, x4
frame generation and a loading transition. That acceptance belongs to the
earlier binaries. The combined RTX 20/30/40 pack preserves the same RTX 40
cubins, but has separate build and validation evidence. Local RTX 20/30/50
hardware execution, Standard-only gameplay, other-placement visual acceptance
and physical display cadence remain unverified. A tiny 58x32 second-model
stress case times out with both standalone and in-memory paths; use normal
rendering dimensions.

## With the Universal edition

For the RTX 40 MFG unlock or experimental RTX 20/30 support, install the matching
0.8.0 Universal ZIP after Standard in MO2's left pane. Let Universal win file conflicts. Universal uses
the NVIDIA runtimes included here, including NR.

Both editions contain settings files; the later mod's files win. Switching
editions may change settings. On cards with native FG support, disable Universal
to return to Standard. RTX 20/30 still require Universal even with interpolation
off. Both editions support NR; Standard excludes Ada/Ampere/Turing compatibility code.

## Nolvus Awakening

Nolvus uses the same editions; RTX 30 and RTX 40 multipliers above x2 require
Universal after Standard. The keyboard fallback from PR #33 is included from
0.2.3 onward; a separate Input Test ZIP is not needed for this release.

Disable competing ENB Anti-Aliasing and ENB Frame Generation components,
including their dedicated settings overrides where installed. Keep the base
SSE Display Tweaks, ENB and ReShade preset; disable SSE ReShade Helper.
End can conflict with STB Active Effects. Change the menu key under
**Advanced > Menu key**, for example to F10 if free, then Save as default.

The candidate has positive F10 input, x5, both NR placements and Wheeler
feedback on Nolvus Awakening 6.0.20 / Skyrim 1.5.97 with Universal, RTX 4080
SUPER, ENB 0.504 and ReShade 6.3.1. Standard gameplay remains untested. Early
OAR/IED loading panels have a known resolution limitation; the test log retains
two Streamline RSYNC errors, and physical cadence remains unverified.
See [PR #33](https://github.com/theosw/theosrenderpipeline/pull/33) for the input fix.

## NR shortcuts

The NR menu checkbox works independently of keyboard shortcuts. Bracket
shortcuts are disabled by default, including for older INIs without the new key.
To opt in, add `EnableNRHotkeys=true` under `[Hotkeys]` in
`TheosRenderPipeline.User.ini` (create it if needed) and restart Skyrim. On a US keyboard, `[` turns NR
off and `]` turns it on for the session, even with the TRP menu closed.
They are suppressed while editing text in TRP's menu. Other mods can share
these keys. Use Save as default to retain an NR state for future launches.
The existing `ToggleOverlay` menu binding is independent.

## Compatibility and reports

Standard 0.1.4 has positive reports with Cabbage ENB and the CS setup above,
with native x2 and both NR placements and no recorded NR/host failure counters.
The ENB run retains two recurring Streamline RSYNC errors. Both shading setups
use the same renderer DLL; enable only the intended shading setup in each profile.
Skyrim 1.5.97, 1.6.640 and 1.7.104 remain experimental. The Universal Nolvus
candidate above has limited 1.5.97 gameplay evidence; Standard on 1.5.97,
and either edition on 1.6.640 or 1.7.104, remain untested in-game.
Universal 0.2.2 has positive ENB/RTX 4080 SUPER DLAA/NR feedback and an RTX 3060
Laptop/CS volunteer report confirming FG and NR execution. RTX 30 remains
experimental, with grass-edge artifacting and occasional hitches reported.
Standard's DLAA/NR correction passes offline checks; the local gameplay test
used Universal. Native RTX 50-series operation and physical cadence remain unverified.

For reports, include TRP-STANDARD-PACKAGE.txt, GPU/driver, game/mod versions,
settings and TheosRenderPipeline.log/skse64.log. Logs are normally under
Documents/My Games/Skyrim Special Edition/SKSE/.

## Included runtimes and notices

Unchanged production DLLs from Streamline 2.14.1 provide DLSS 310.9.1 and the
required Streamline components. `NVIDIA/Streamline/` contains NVIDIA's DLSS-G
310.9.16, which adds Frame Generation Preset C. `NVIDIA/Streamline-RTX20-30/`
retains the Streamline 2.14.1 set with DLSS-G 310.9.1 for experimental RTX 20
frame generation. RTX 30 uses 310.9.16 by default; `RTX30LegacyDLSSG=true`
under `[Experimental]` in the user INI selects the older set after restart.
Standard includes both legacy NR 310.8 (the retained DLSS5 reshade/Build16
binary) and original NVIDIA NR 310.9.16. Universal adds the matching kernel
pack and legacy INT8 alternative.
See LICENSE and THIRD-PARTY.md for renderer terms, source credits and NVIDIA
RTX SDK/DLSS terms. NVIDIA-LICENSES.txt retains the accompanying runtime notices.
NVIDIA components retain their own terms and are not relicensed under the
renderer's GPL license. This software contains source code provided by NVIDIA Corporation.

## Neural Rendering on AMD Radeon (beta)

0.7.0 adds Neural Rendering on AMD Radeon (HIP/ZLUDA by default, and an
experimental Vulkan engine) to Universal. Standard lists those choices greyed
out with the reason. To use them, install Universal below Standard in MO2's left
pane and let Universal win conflicts; Universal's README describes them.

## Frame Warp (experimental)

Open **End > Frame generation > Reflex 2**. Frame Warp adjusts the view using
recent mouse input. It works with frame generation on or off and pauses during dialogue.
It defaults to **Off**. Choose **TRP** for the built-in shader, then move
the mouse briefly in gameplay to calibrate. If quick turns reveal the edges
of the image, lower the lead time or angle under **Limits**. Third-person
support is opt-in. Use **Save as default** to keep your settings.

**NVIDIA** requires a compatible Reflex 2 runtime you supply. Place
your authorized copy of `nvngx_latewarp.dll` in
`Data/SKSE/Plugins/TheosRenderPipeline/Reflex2/` before starting Skyrim.
Neither edition includes this DLL or searches other games for it.

## ANR frame generation (experimental)

Both Standard and Universal support user-supplied ANR frame-generation runtimes
(x2-x6, UI layer + HUD-less composition, scene-cut guard, and optional NVIDIA
driver flip metering). TRP does not bundle any ANR binaries.

To use ANR, place your ANR `nvngx_dlssg.dll` in either:
- `Data\SKSE\Plugins\TheosRenderPipeline\ANR\nvngx_dlssg.dll`, or
- `Data\SKSE\Plugins\TheosRenderPipeline\ANR\Apex Neural Rendering FG\dlssg\nvngx_dlssg.dll`
(or set `RuntimePath` under `[ANR]` in `TheosRenderPipeline.User.ini`).

B19 (SDR only) and B20 (SDR + HDR10) are identified automatically; newer builds
that export the required NGX D3D12 entry points are admitted automatically with
HDR10 enabled. Select **Frame generation > Provider > ANR (experimental)** and
click **Apply** (or **Save as default**).
