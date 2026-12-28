# FC27 Daylight Probe

Diagnostic-only ReShade add-on. It does **not** change game settings, resources,
shaders, or memory. It records the active graphics API, unique pixel/compute
shader bytecode (bounded to 180 files / 96 MiB), pipeline creation totals, and
per-second draw/dispatch activity for the first 30 minutes.

## Build

Build as a 64-bit Windows ReShade add-on against the same ReShade add-on SDK
version used by the installed ReShade. Compile `FC27-Daylight-Probe.cpp` as a
DLL and name the output `00-FC27-Daylight-Probe.addon64`. The leading `00-`
helps it load early. The source uses the ReShade add-on API and Windows SDK.

## Capture procedure

1. Back up the current FC27-Enhanced files and close the game.
2. Install the probe next to the game executable, where ReShade loads add-ons.
   Keep the existing Enhanced add-on installed; do not install multiple probe
   builds at once.
3. Launch FC27 offline. Load into a **daylight match**, play normally for about
   2–3 minutes, then exit the game cleanly.
4. Save the generated `.log` and matching `-shaders` folder.
5. Repeat with a **replay** under similar lighting/camera conditions. Keep the
   two captures separate and label them DAYLIGHT and REPLAY.

Send both logs. If the shader folder is large, zip it. The comparison helps
identify whether gameplay and replay create different shader pipelines or
rendering workloads. Shader dumps are diagnostic binaries; do not redistribute
them publicly.

## Notes

- This first pass deliberately captures pipeline/shader activity rather than
  guessing at Frostbite-specific render-target offsets.
- It does not prove which shader is responsible for a visible effect by itself;
  the daylight/replay comparison plus the existing ReShade log is needed.
- Use only in offline modes and remove the probe after capture.
