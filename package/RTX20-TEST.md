# Experimental Turing RTX frame generation in Universal 0.8.2

The Turing path accepts GeForce RTX 2060, 2070 and 2080 variants, Quadro
RTX 3000, 4000, 5000, 6000 and 8000, and TITAN RTX. The GPU must match the
physical rendering adapter and report Turing through CUDA and NVAPI.
GTX 16 and other non-RTX cards remain excluded.

An earlier RTX 2060 test reached x2, x3, x4 and x6 with ENB and ReShade.
The Quadro and TITAN models still need in-game testing. Results on one GPU
do not establish image quality or display cadence on another.

## Set up

Install Standard 0.8.2 and enable Universal 0.8.2 below it in MO2.
Disable older TRP packages. Keep `SourceDLSSGMFGUnlock=true` under
`[Experimental]` in the active settings. Standard supplies the NVIDIA
runtimes. Keep its bundled Streamline-RTX20-30 folder intact.

Start with windowed or borderless SDR, hardware-accelerated GPU scheduling
enabled, Neural Rendering off and Frame Warp off. Disable competing frame
generation and upscaling injectors. If using Community Shaders, enable
Theo's Render Pipeline under Presets > Baseline and verify CS frame
generation and Reflex are off.

## Check output

1. Compare frame generation off, x2 and x4 on the same route. Use the End
   menu to check the active provider and runtime output. Watch for camera
   jitter and HUD movement.
2. Go through a loading screen, open and close a menu, and toggle frame
   generation off and back on.
3. Save settings and restart once. Test Neural Rendering separately.

The log should show `route=Turing` and `stage=network-selection` with
`target=SM75 networks=2 kernelLoads=39 source=prepared-PTX`. Those lines
confirm preparation. Check `actuallyPresented` in active gameplay to see
how many outputs the runtime reports.

For a report, save `TheosRenderPipeline.log` from
`Documents/My Games/Skyrim Special Edition/SKSE` before the next launch.
Include the GPU, driver, graphics mods, settings, and a screenshot of the
End menu or any startup error. If the test fails, disable both 0.8.2
packages and restore your previous matched pair and settings.
