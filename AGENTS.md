# AGENTS.md

Instructions for AI agents and contributors working in this repository.

OpenSlinky is a from-scratch C++20 reimplementation of a Minecraft 1.7.10 / 1.8.9 client,
built as a Windows x64 DLL (`libslinky.dll`) that attaches over JVMTI and injects into the
running JVM. It contains 67 modules, a NanoVG-based ClickGUI, a JNI hook layer, a bytecode
rewriter and a packet bridge. Every struct that was recovered from the original binary is
pinned by a `static_assert` on its size; breaking those sizes breaks the reconstruction.

Read this file before changing code. The visual-effects section is mandatory for any UI,
rendering or shader work.

---

## 1. Ground rules

1. **Do not replace the graphics engine.** The UI is NanoVG on OpenGL 3 through GLAD, drawn
   into an offscreen FBO and composited over the game. Do not introduce SDL, GLFW, ImGui,
   Skia, Vulkan, bgfx, Dear ImGui or any new rendering dependency.
2. **Do not add dependencies.** Everything is vendored in `third_party/` or embedded at
   build time. A new library needs an explicit instruction from the maintainer.
3. **Respect the ABI pins.** `static_assert(sizeof(...))` in `src/gui/gui_renderer.hpp`,
   `src/gui/click_gui.hpp`, `src/events/`, `src/config/` and the module descriptors mirror
   the reversed binary. Do not add, remove or reorder data members. Adding member
   *functions* is safe for `sizeof` but prefer free functions or a separate owner object.
4. **Never crash the host.** This code runs inside the player's game process. Every hook
   must be re-entrancy safe, must restore GL/VM state it changes, and must not throw across
   a JNI boundary.
5. **Only implement what was asked.** Do not refactor unrelated files, do not rename
   existing symbols for taste, and do not reformat files you touch.
6. **No vendor code changes.** `src/vendor/` is an isolated reference reconstruction. It is
   never linked into `libslinky.dll` and must stay disconnected.

---

## 2. Build and verification

Toolchain: MinGW-w64 GCC with C++20, CMake 3.20+, Ninja, JDK 9+ (`javac --release 8`),
Python 3.8+.

```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

`javac` on `PATH` must be JDK 9 or newer: the build compiles the embedded hook classes with
`--release 8`, which JDK 8's `javac` rejects. If the default `javac` is 8, point CMake at a
newer one:

```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DJAVAC_EXECUTABLE="C:/Program Files/Java/jdk-21.0.11/bin/javac.exe"
```

Outputs: `build/libslinky.dll` (the client), `build/Slinky Rework.exe` (windowed loader;
embeds the DLL, so it is a single file) and `build/slinky_injector.exe` (CLI loader, see
`tools/injector/README.md`) and `build/libslinky_vendor.a` (compile check for the isolated
reference code).

- A change is not done until the build succeeds with no new warnings.
- There is no test suite. Verify behaviour by reasoning about the hook path and, for visual
  work, by the acceptance checklist in `docs/visual-references/LIQUID_GLASS.md` §9.
- Do not commit `build/`, generated assets, logs or captured frames.

---

## 3. Repository map

| Path | Responsibility |
|---|---|
| `src/main.cpp` | `DllMain` and `slinky_init`; clean entry point, no vendor calls |
| `src/core/` | JVM attach, JVMTI, window hook lifecycle, keybind and command dispatch |
| `src/bytecode/` | Classfile constant-pool/method rewriter and the `ClassFileLoadHook` |
| `src/hooks/` | JNI hook callbacks, Netty packet bridge, OpenGL 2D/3D passes, raycast |
| `src/minecraft/` | 419-slot cross-version mappings, JNI wrappers, helpers |
| `src/events/` | Priority-sorted event bus and module base structures |
| `src/config/` | cJSON settings and the `.slinky/` profile manager |
| `src/commands/` | Chat command processor |
| `src/gui/` | OpenGL 3 FBO + NanoVG ClickGUI, widgets, modals, HUD, notifications |
| `src/modules/` | All 67 modules: combat, movement, visual, world, utility |
| `src/util/` | Math/AABB, RNG, timers, Win32 WndProc/GLFW input, filesystem |
| `src/vendor/` | Isolated DRM/auth/telemetry reconstruction, unreferenced |
| `tools/injector/` | `Slinky Rework.exe` + `slinky_injector.exe` loaders sharing `injector_core.cpp`; never linked into the DLL |
| `docs/visual-references/` | Permanent visual reference library (see §5) |

---

## 4. Code conventions

- Namespace is `slinky::<area>`; `detail` for file-local helpers.
- Headers are `.hpp`, implementation `.cpp`. One concern per file.
- Functions that the original binary contained keep the comment
  `// Matches sub_<address>` so the reconstruction stays traceable.
- Prefer `noexcept` on hook entry points and on anything called from them.
- Numeric literals carry a comment when they come from the reversed binary or a reference
  shader, for example `0.1964825501511404f // 13-tap Gaussian center weight`.
- No `printf`/`std::cout` in hot paths; use the existing logging utility.
- No exceptions across JNI, no `new`/`delete` per frame, no hidden allocations in render
  code. Panel lists and scratch buffers are frame-arena or fixed-capacity.
- GL work: save and restore everything you touch (`GL_FRAMEBUFFER_BINDING`,
  `GL_VIEWPORT`, program, VAO, active texture, texture binding, blend state). `glPushAttrib`
  does not cover FBO/VAO/program bindings in a core context.

---

## 5. Visual effects reference library — mandatory

**Before implementing, restyling, tuning or reviewing any visual effect, you must read
[`docs/visual-references/README.md`](docs/visual-references/README.md) and start from
[`docs/visual-references/LiquidGlassShader/`](docs/visual-references/LiquidGlassShader/).**

This is not optional background reading. The library is the permanent visual direction for
OpenSlinky, and the primary reference is the only one written for the exact runtime we
target: Minecraft 1.8.9, LWJGL2, GLSL 1.20, fixed-function varyings, 8-bit SDR framebuffer.

### 5.1 Priority order

When references disagree, the higher-priority one wins.

| # | Reference | What it is for |
|---|---|---|
| **0** | `LiquidGlassShader/` — [Jacquesqwq](https://github.com/Jacquesqwq/LiquidGlassShader) | **Canonical.** Superellipse SDF, radial edge refraction, angular rim glow, tinted/chroma variant. Start here for every glass question. |
| 1 | `LiquidGlass/` — OverShifted | Host pipeline: capture FBO, half-res separable blur, aspect-correct screen-space refraction, batched renderer flag |
| 2 | `ybouane-liquidglass/` | Full material model: bevel height field, biconvex/dome refraction, four-light specular, SDF shadow, parameter schema |
| 3 | `GlassUI/` | Kawase blur, edge-only displacement, theme tokens, 14-ring specular that works without a shader |
| 4 | `Liquid-flow-UI-Library/` | Interaction energy: distortion driven by drag velocity, cursor-tracked specular |
| 5 | `ofxPostProcessing/` | Bloom pass chain, Gaussian kernel construction, radial god rays, GLSL 1.20 post-processing |
| 6 | `Real-Time-Glow-Effect/` | Threshold glow mask and separable glow blur |
| 7 | `shaders/` (lostjared) | 2,700+ snippet catalogue: particles, gradients, prism dispersion, glass distortion |

Licences: `LiquidGlassShader`, `LiquidGlass`, `Liquid-flow-UI-Library` and `shaders` are MIT.
`GlassUI`, `ybouane-liquidglass` and `Real-Time-Glow-Effect` have **no licence file**: read
them to learn the technique and **re-derive the implementation, never paste their code**.
Exact commits, dates and retained files are in `docs/visual-references/manifest.json`.

### 5.2 Required documents

| Document | When to read it |
|---|---|
| [`docs/visual-references/README.md`](docs/visual-references/README.md) | Entry point: inventory, "where to look for what", maintenance rules |
| [`docs/visual-references/LIQUID_GLASS.md`](docs/visual-references/LIQUID_GLASS.md) | **Normative spec.** Panel taxonomy, parameter tables with ranges, tiers, integration map, performance budget, acceptance checklist |
| [`docs/visual-references/TECHNIQUES.md`](docs/visual-references/TECHNIQUES.md) | Extracted formulas and porting notes for every technique |
| [`docs/visual-references/porting/`](docs/visual-references/porting/) | GLSL 1.20 reference shaders. Documentation only, not compiled |

### 5.3 Non-negotiable visual rules

- **NanoVG has no custom fragment shaders.** Real refraction requires a raw GL pass writing
  to an FBO, then `nvglCreateImageFromHandleGL3` + `nvgImagePattern` to draw the result.
  Do not try to call raw GL between NanoVG draw commands; it breaks batching and state.
- **Blur once per frame, not once per panel.** One capture, one blur chain, reused by every
  panel. Panels vary how much blurred result they mix in, not how much blur is computed.
- **Text is never refracted, blurred or tinted.** Content is drawn above the glass pass,
  always sharp.
- **One light direction.** Rim glow is angular (`sin(atan(y, x))`), not a uniform border.
  One edge brighter, the opposite darker.
- **One accent color.** The accent comes from settings (`src/modules/visual/gui.cpp`,
  default `(0.953, 0.365, 0.071)`). Chrome stays cool neutral. No rainbow gradients on
  panels, no hue animation, no glow on body text.
- **Readability wins.** If a treatment lowers text contrast, darken the glass; do not
  brighten the text. Target ≥ 4.5:1 over bright sky, dark cave and colorful terrain.
- **No `glReadPixels`.** Capture with `glBlitFramebuffer` into an FBO.
- **Clamp every parameter.** Settings ranges are defined in `LIQUID_GLASS.md` §4. Never
  expose a range that can look broken (`glass_power == 1.0` blows up the SDF gradient).
- **Glass alpha and image ownership must be explicit.** The blurred texture must outlive the
  NanoVG frame; settle `NVG_IMAGE_NODELETE` vs `nvgDeleteImage` ownership in code.

### 5.4 Where the glass pipeline touches code

| Stage | File |
|---|---|
| Frame lifecycle, capture point | `src/hooks/jni_hooks.cpp` (`hook_update_display`, lines 119-240) |
| Offscreen FBO, scale, composite | `src/gui/gui_renderer.cpp` / `.hpp` |
| Theme tokens | `src/gui/gui_internal.hpp` |
| Panels, cards, modals | `src/gui/click_gui.cpp` |
| Widgets, toggles, sliders | `src/gui/widgets.cpp` |
| Modals, color picker | `src/gui/modals_and_color_picker.cpp` |
| Accent and quality settings | `src/modules/visual/gui.cpp` |

Put new glass state (shaders, textures, panel records, settings) in a separate owner
object. **Do not add data members to `GuiRenderer` (0x58) or `ClickGui` (0x4D0).**

### 5.5 Visual work is done when

- The build is clean.
- The relevant items in `LIQUID_GLASS.md` §9 pass at 100 %, 150 % and 200 % UI scale.
- The lowest supported tier (`Tier 0`, flat fallback) still looks intentional, not broken.
- No GL state leaks: opening/closing the GUI, resizing, alt-tabbing and unloading the DLL
  leave the game rendering correctly.
- Any technique taken from a reference is attributed in the file header, and the
  corresponding note in `docs/visual-references/` is updated if the implementation deviates.

### 5.6 Local clone library — `references/` (mandatory lookup)

`references/` holds read-only `--depth 1` clones of external effect repos (glow/bloom/blur/
glass/acrylic) and their analysis in [`references/INDEX.md`](references/INDEX.md). The folder is
git-ignored. It is **complementary** to §5: `LiquidGlassShader/` stays canonical for glass shape/
refraction; `references/` is the lookup for blur, bloom and acrylic recipes. Consult the index to
see which repo covers which effect, its exact files, technique, licence and tuning parameters.

These rules are permanent and apply in every session:

1. **Look it up first.** Before implementing any glow, blur, glass or acrylic effect, consult
   [`references/INDEX.md`](references/INDEX.md) and read the relevant code in the repo it points to.
2. **Always cite.** State the repo and file you took the idea from (in the reply and in the file
   header of the implementation).
3. **Respect the licences.** Do not copy code literally from repos whose licence is incompatible
   with ours — especially **AGPL-3.0** (`realbloom`) and **GPL-3.0** (`AcrylicEverywhere`), and repos
   **without any licence file** (`GlassUI`, `Real-Time-Glow-Effect`, `ZzRenderer`). For those, explain
   the technique and rewrite the implementation as our own code. Only `qtacrylicmaterial` is MIT,
   and it does not fit our stack anyway.
4. **Fit our stack.** Prefer implementations adapted to NanoVG + OpenGL 3 + GLSL 1.20 (Minecraft
   1.8.9 / LWJGL2). If a reference's technique cannot be ported (SSBO, geometry shaders, D3D/Qt/DComp
   dependencies), say so instead of forcing it.
5. **Never invent.** If no repo covers what was asked, say so and propose hunting for more
   references, rather than fabricating a technique and attributing it to a reference.

---

## 6. Working with the reference library

- The reference directories are **read-only snapshots**. Do not edit vendored files, do not
  add nested `.git` directories, and do not "fix" upstream code.
- Put adaptations in `src/` (runtime) or `docs/visual-references/porting/` (GLSL study
  copies). Porting files are never added to `CMakeLists.txt`.
- When adding a reference: record URL, commit, date, licence and a one-line reason in
  `manifest.json`, give it a priority slot, and prune binary media.
- When a shipped implementation diverges from the spec, update `LIQUID_GLASS.md` in the same
  change and say why.

---

## 7. Safety checklist for hooks

Before submitting a change that touches `src/hooks/` or `src/minecraft/`:

- [ ] No assumption that a class, field or method exists; everything goes through the
      resolution tables and fails soft.
- [ ] Object references are local refs and are deleted; no global ref leaks.
- [ ] Exceptions are cleared (`ExceptionClear`) or checked; never propagate to the JVM.
- [ ] No blocking work on the render thread.
- [ ] Packet and event handlers respect the packet lock (`core::acquire_packet_lock`) and
      the event priority order.
- [ ] GL state saved and restored; no FBO left bound after the hook returns.
- [ ] Module toggle paths keep `module_manager.has_no_subscribers(...)` fast paths valid.
