# Luma for BLUE REFLECTION

A free fan-made graphics, HDR, performance, and quality-of-life mod for **BLUE REFLECTION** (2017 PC / Steam `658260`, Direct3D 11), built on the [Luma Framework](https://github.com/Filoppi/Luma-Framework) and ReShade.

> **Compatibility:** Targets the original 2017 Steam release (`BLUE_REFLECTION.exe`, 64-bit). Not compatible with *BLUE REFLECTION: Second Light* or *BLUE REFLECTION Quartet*.
>
> **Zero game-file edits:** This mod operates purely via ReShade/Luma runtime hooks and does not modify `BLUE_REFLECTION.exe` or any `.PAK` archives.

---

## Installation

1. Extract the **entire contents** of `Luma-Blue_Reflection.zip` into your game folder (next to `BLUE_REFLECTION.exe`, typically `...\Steam\steamapps\common\BLUE REFLECTION\`).
   - Your game folder should contain `dxgi.dll`, `Luma-Blue Reflection.addon`, the `Luma\`, `DXR\`, `ControllerPrompts\`, and `Licenses\` folders, and the bundled upscaler DLLs.
2. In your game settings (`Documents\KoeiTecmo\BLUE REFLECTION\BRsetting.ini`), keep `AntiQuality=0` so Super Resolution / DLAA runs cleanly without double anti-aliasing.
3. Launch the game normally.
4. Open the in-game **Settings** menu and switch to the **LUMA** tab for primary graphics, HDR, and gameplay options, or press **Home** to open the ReShade / Luma overlay for all detailed controls.

### Uninstallation

Delete the extracted files from the game folder:
- `dxgi.dll`, `Luma-Blue Reflection.addon`, `Luma-BlueReflection-CutsceneDoF.txt`, `README.md`
- Folders: `Luma\`, `DXR\`, `ControllerPrompts\`, `Licenses\`
- Upscaler DLLs: `nvngx_dlss.dll`, `nvngx_dlssg.dll`, `amd_fidelityfx_*.dll`, `libxess*.dll`, `libxell.dll`
- *(Optional)* `ReShade.ini` and `ReShade.log`

---

## Highlights

### Display, HDR & Precision
- **Native scRGB HDR:** Extends the game's original analytic tone curve directly from linear scene lighting (no fake inverse tonemapping on 3D scenes), preserving Mel Kishida's pastel palette while adding bright sunlit highlights, glowing effects, and optional **Video HDR** for pre-rendered movies.
- **16-Bit Precision Pipeline:** Upgrades `R11G11B10F` and 8-bit post-processing targets to `RGBA16F` and rebuilds character shading ramps at 16-bit precision to eliminate banding.
- **Display & Pacing:** Clean Borderless Fullscreen / Windowed switching, no auto-minimize on Alt+Tab, Low-Latency VSync and VRR / Unlocked pacing modes with FPS limiter, and hair, cloth and swing physics that run at the right speed at any frame rate.

### Super Resolution & Frame Generation
- **Native DLAA & Upscaling:** Supports **NVIDIA DLSS** (Transformer Preset K), **AMD FSR 3**, **AMD FSR 4**, and **Intel XeSS** with full motion vectors (characters, hair, cloth, and outlines).
- **Multi-Vendor Frame Generation:** Supports **Auto**, **NVIDIA DLSS-G** (RTX 40/50 + Windows HAGS), **AMD FidelityFX FG** (FSR 4 ML on RDNA 4, FSR 3.1 DX12/DX11 elsewhere), and **Intel XeSS-FG** with clean UI compositing and automatic bypass on menus, loading screens, and movies.

### Visual Upgrades & Hardware Ray Tracing
- **Hardware Ray Tracing (DXR 1.1):** **Ray Traced Reflections** and **Ray Traced GI & AO** are enabled by default on DXR 1.1 GPUs (and fall back automatically on non-RT hardware). Toggle either option or adjust Upscale Mode in the **LUMA** Settings tab.
- **Shadows & Lighting:** World-locked high-resolution shadows with distance blur and close-up cascade, improved ambient occlusion with pastel bounce light and contact shadows, volumetric fog & sunbeams, dynamic VFX & world lights, and smoother light shafts.
- **Characters, Water & Post-Processing:** Smooth skin subsurface scattering and soft skin/toon shadow edges, tapered & steady cel outlines with fog blending, upgraded animated water and screen-space reflections, smoother clouds and bloom, full-resolution optical Depth of Field (plus custom focus for over 1,100 cutscene shots, and automatic focus for the rest), 16x anisotropic filtering, full-res freeze frames, extended view distance, crisp 4K vector fonts, and 4K UI layout polish.

### Quality of Life, Controls & Camera
- **Native `LUMA` Settings Tab:** Integrated directly into the game's own Settings menu.
- **Dynamic Controller Prompts:** Automatic or manual **Xbox**, **PlayStation**, and **Switch** button icons throughout the UI.
- **Movement & Exploration:** **Sprint** (up to 4x speed with synchronized run animations), true 360-degree circular analog deadzones on both sticks, extended NPC/prop/effect draw distance, faster multi-threaded room loading, and optional startup logo skip.
- **Cutscenes & Battles:** Voice-aware **Cutscene Autoplay** (pauses on choices), **Faster Battles** toggle/hold, and **Skip Any FMV**.
- **Camera & Photo Mode:** Full 6-DOF **Free Cam**, **Hide HUD**, critically-damped follow smoothing, low-angle camera unlock, cutscene right-stick look-around, zoom/height/FOV sliders, and mute in background.

---

## Controls & Hotkeys

| Action | Keyboard | Gamepad (Xbox / PS / Switch) |
|---|---|---|
| Open ReShade / Luma Overlay | `Home` | — |
| Sprint | Hold `Shift` | Hold `RT` / `R2` / `ZR`, or tap `L3` |
| Toggle Cutscene Autoplay | `F7` | `RB` / `R1` / `R` *(during cutscenes)* |
| Toggle Faster Battles | `F6` | `RB` / `R1` / `R` *(in battle)* |
| Temporary Battle Fast-Forward | — | Hold `RT` / `R2` / `ZR` *(in battle)* |
| Toggle Free Cam | `F9` | Click `L3` + `R3` |
| Hide / Show HUD | `F10` | — |
| Skip FMV | `Esc` or `Space` | `Start` or `B` / `Circle` / `A` |

**Free Cam controls:**
- **Keyboard:** `I/K/J/L` or Numpad `8/5/4/6` (move), `U/O` or Numpad `7/9` (down/up), `Arrow Keys` (look), `Shift` (fast), `Ctrl` (slow).
- **Gamepad:** `Left Stick` (move), `Right Stick` (look), `RT/LT` (up/down), `RB/LB` (zoom in/out), `D-Pad Left/Right` (tilt), `D-Pad Up/Down` (FOV), `R3` (reset zoom/FOV/tilt).

---

## Notes & Troubleshooting

- **First run with FSR 4:** The graphics driver compiles FSR 4 shaders on first activation, which can pause the game for ~30 seconds once; subsequent launches load from cache.
- **Frame Generation unavailable:** Requires **Super Resolution** enabled. NVIDIA DLSS-G requires an RTX 40/50 GPU with Windows *Hardware-Accelerated GPU Scheduling (HAGS)* enabled.
- **Frame Generation on slower displays:** It works at any refresh rate, but is best with 100 Hz or more. On a 60 Hz display the game itself runs at 30 FPS while it is on.
- **Ray Tracing performance:** DXR Reflections and DXR GI are enabled by default on DXR 1.1 GPUs and have a high GPU cost at native 4K. On mid-range GPUs, switch **Upscale Mode** to **Quality** / **Balanced** or toggle either RT option off in **Settings → LUMA → Graphics**.
- **Using `.PAK` mods (such as the companion SoundPack):** Fully compatible — this mod uses zero `.PAK` edits.
- **Safe-mode / disabling graphics upgrades:** Create an empty file named `luma-upgrades.off` next to `Luma-Blue Reflection.addon` to disable buffer/shader upgrades while keeping window, controller, and QoL fixes active.

---

## Credits & Licenses

Built with the **Luma Framework** and **ReShade**. Free for non-commercial use only.

Third-party libraries and redistributables (NVIDIA DLSS / DLSS-G, AMD FidelityFX SDK, Intel XeSS / XeSS-FG / XeLL, ReShade, Dear ImGui, MinHook, SafetyHook, Zydis, Zycore, Microsoft `d3dcompiler_47.dll`) remain under their respective owners' licenses. See `Licenses\THIRD_PARTY_NOTICES.txt` and the `Licenses\` folder in this download for full details.
