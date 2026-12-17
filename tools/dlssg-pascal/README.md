# GTX 10 DLSS-G qualification probe

Manual, off-screen D3D11/D3D12 probe using the same evaluator as the
Universal renderer. No GPU work is registered with CTest or launched by builds.
No vendor binaries, kernels, weights or packs are supplied here.

Configure with VS2022 and `TRP_DEPENDENCY_ROOT` set:

```
cmake -S tools/dlssg-pascal -B D:/trp-build/dlssg-pascal-probe
cmake --build D:/trp-build/dlssg-pascal-probe --config Release
```

On the designated GTX 1070 Ti test PC, run through its GPU lock:

```
TRPDlssgPascalProbe.exe <absolute-original-provider> <absolute-c15.trpk> 1920 1080
```

The probe requires the pinned provider and translated c15 pack. The probe exercises a larger
guide allocation with a 1280x720 active rectangle, twelve nonzero synthetic pan
frames, reset/history, synchronous retirement, GPU timestamps and output readback.
Completion does not establish image correctness against the native SM89 reference.

The Universal renderer uses the package locations and digests in
[the asset manifest](../../package/DLSSG-CompatibilityAssets.json).
Stage the private inputs with `stage_pack.py --edition Universal --pack <c15.trpk>
--provider <310.9.1-dll> --notice <NVIDIA-LICENSES.txt> --output <new-directory>`.
Include all three files in the Universal archive. Distribute player packages through Nexus.

The game only starts the evaluator for an explicit GTX 10 DLSS-G provider
choice. To collect detailed qualification logs, enable `Trace=1` under
`[DlssgPascal]` in the diagnostics INI. This also enables the optional
`CaptureDirectory`, `SwitchRequests` and `RefuseSlotAllocation` test controls.

Candidate admission (round 2)
-----------------------------

`translate_pack.py <HC1 pack.json> --baseline <c0/pack.json> --schedule
<production result.json> [--schedule ...] --out <private candidate.trpk>` creates
TRPDG2, a little-endian container of 71 SHA-256-pinned SM61 cubins and exact
production launch descriptors. Keep its output under the private hill-climb root
or C:/trp-work. The tool pins c0's manifest for declaration comparison and emits
source/descriptor/translated-pack fingerprints in a sidecar receipt. It copies
compiled cubins unchanged; no PTX, arguments or weights are rewritten.

Use frame-lane result.json captures of both reset and steady evaluations at each
supported resolution. Translation retains each captured original grid/block and
selects at most one HC1 program/network/resolution/original-geometry rule. It
materializes unchanged launches as explicit identity rules. HC1 rules that do not
occur in those captures are omitted (including harness-only pooling aliases).
Unknown production geometry, shared bytes or parameter bytes fails closed.

Each cubin
hash is verified; the loader independently inspects ELF SM61, entry set, parameter
offsets/sizes, total parameter bytes, reqntid, maxntid and shared bounds before
provider loading. Every translated rule is checked against compiled bounds, and
selected bounds are checked again during recording. Any failure discards the
whole evaluation list and latches the evaluator off until restart.

`TRPDlssgPascalProbe --validate-only candidate.trpk` runs the compiled validator
without creating a GPU context. GPU probe syntax additionally accepts an optional
sequence count (1-10) after width/height for clock-residency checks; each sequence
resets the identical twelve-frame fixture. NVML clocks are read only.

## c15 off-screen multi-frame evaluation

Translate the qualified manifest with `translate_pack.py combined/c15/pack.json
--baseline combined/c0/pack.json --out <private-directory>/c15.trpk`. Keep the
original `combined/c15-rules.json` alongside the c15 directory. The checked-in
inventory records program, output size, original grid and block, original shared
bytes and argument bytes. The deterministic 130-descriptor translation has
SHA-256 `621da600de2421ba6a23c7f5365346768599a8d37992105e78a2cdd8741506f3`.
Supply that digest as the candidate pin.

The optional probe arguments after height are sequence count, output multiplier
(2, 3 or 4), and mode. With no mode, it reads every warmed index of the last
sequence into `trp-output-<base>-i<index>.rgba`. Use a separate working
directory per run. With `6 4 timing` it timestamps six twelve-base sequences
without pixel readbacks. With `4 4 switch` it cycles x2, x3, x4 and x2 on
one feature and saves each sequence's warmed indices. Count changes prime
history. The native game presenter releases one to three generated frames in order before the real frame at qualified RGBA8 SDR sizes.

The frame tool also records per-index GPU timestamps inside the whole-group span, matching the comparison fixture. The game build records the two whole-group endpoints.
