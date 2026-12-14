# OpenSlinky loaders

Two front ends for the same job: make the target JVM call `LoadLibraryW` on
`libslinky.dll`. `libslinky.dll` starts itself from `DllMain` on `DLL_PROCESS_ATTACH`,
so no remote export call is needed.

| Tool | Use |
|---|---|
| `Slinky Rework.exe` | **Recommended.** Self-contained single file: embeds the DLL, rounds up the game by itself and injects, no list to read |
| `slinky_injector.exe` | Scriptable command-line version |

Both share `injector_core.cpp`. Neither is linked into the DLL, and neither implements
stealth, evasion, persistence or anti-cheat handling.

## Build

```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target slinky_injector_gui slinky_injector
```

Outputs: `build/Slinky Rework.exe` and `build/slinky_injector.exe`. Building the GUI also
produces `build/libslinky.dll` and embeds it (see the GUI section). The CLI injector still
loads a `libslinky.dll` next to itself, so keep one in `build/` when using the CLI.

Both loaders link the MinGW runtime statically (`-static`: libgcc, libstdc++ and
winpthread), so they are single files that start on a machine with no MinGW installed. If
you see "libwinpthread-1.dll was not found", the loader was built without that flag.

The tools must match the architecture of the target JVM. `libslinky.dll` is x64, so
Minecraft has to run on 64-bit Java. A 32-bit process is rejected with an explicit error.

### Fallback build without CMake

Both loaders are plain Win32 and build with any C++20 compiler. With an MSVC developer
prompt:

```bat
cl /nologo /std:c++20 /EHsc /W4 /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
   /D_CRT_SECURE_NO_WARNINGS /Fe:slinky_injector.exe ^
   tools\injector\main.cpp tools\injector\injector_core.cpp ^
   /link shell32.lib user32.lib

rc /nologo /fo injector_gui.res tools\injector\injector_gui.rc
cl /nologo /std:c++20 /EHsc /W4 /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
   /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Fe:"Slinky Rework.exe" ^
   tools\injector\gui_main.cpp tools\injector\injector_core.cpp injector_gui.res ^
   /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib gdiplus.lib winmm.lib ole32.lib
```

`rc` resolves the manifest, the logo and the icon relative to the `.rc` file, so the command
works from the repository root. The GUI also embeds the DLL; CMake generates that as
`slinky_payload.rc` (`102 RCDATA "libslinky.dll"`) in the build tree, next to the DLL. For a
manual build, create it there and compile it too: `rc /nologo /fo injector_gui.res
injector_gui.rc slinky_payload.rc`.

### MinGW note: `default-manifest.o`

MinGW-w64's GCC driver links `<toolchain>\x86_64-w64-mingw32\lib\default-manifest.o` into
every executable (`%{!shared:%:if-exists(default-manifest.o%s)}` in its specs). Because the
GUI loader embeds its own manifest, the linker warns

```text
ld.exe: .rsrc merge failure: multiple non-default manifests
```

and the executable ends up with two `RT_MANIFEST` entries under the same ID, which is
ambiguous. Move the toolchain's copy aside once:

```powershell
Rename-Item 'C:\mingw64\x86_64-w64-mingw32\lib\default-manifest.o' 'default-manifest.o.disabled'
```

Adjust the path to your toolchain root. Executables that ship their own manifest are
unaffected; ones that do not simply lose the default manifest, which is that file's only
purpose. `-shared` links (the DLL) never include it.

## GUI

1. Start Minecraft and reach the main menu or a world.
2. Run `build\Slinky Rework.exe`. Nothing else is needed: no arguments, no list.
3. A small rounded window opens. The logo sits centered for two seconds, then slides up
   leaving a thin progress bar in the logo's own colors and the caption `Inyectando dll..`.
4. The loader finds the Minecraft JVM on its own and injects. A soft chime marks the
   result and the window closes by itself on success.
5. Open the in-game GUI with the key the caption names. The caption is read from the
   keybind actually bound in `%USERPROFILE%\.slinky\settings` (`GUI.__bind`), so a custom
   key shows up as e.g. `Abre el menú con Right Control`; it defaults to Right Shift when
   no settings exist yet.

How it behaves:

- **Single file.** `libslinky.dll` is embedded as `RCDATA` resource `102`. At startup the
  loader writes it to `%LOCALAPPDATA%\Slinky Rework\libslinky.dll` and injects that path, so
  the executable needs no external DLL beside it. The copy is reused while its size matches
  the payload, so a normal launch does not rewrite it. With no `%LOCALAPPDATA%` it falls back
  to `%TEMP%\Slinky Rework\`, then to a `libslinky.dll` next to the executable.
- **Target choice.** Among `javaw.exe` / `java.exe` it prefers a window whose title contains
  "minecraft", then a title-bearing process that has `jvm.dll`, then the only such process.
  It never asks: if the game is not up yet it waits, showing `Buscando Minecraft...`, for up
  to a minute.
- **Failure** leaves the window open with the reason in red; press **ESC** or click to
  dismiss. A genuinely failed inject also shows the technical message in a dialog.
- **Success caption.** On success the caption is `¡Inyectado! Abre el menú con <key>`, where
  `<key>` is the resolved keybind (see step 5). The chime is a soft two-note bell mixed at a
  low level and low-pass filtered, generated in memory, so it does not startle.
- Drag anywhere to move the window; **ESC** closes it at any time.
- The logo is embedded as an `RCDATA` resource, so the loader stays a single file. It is
  drawn with GDI+ into a per-pixel-alpha layered window (`UpdateLayeredWindow`); the chime is
  a small PCM WAV generated in memory and played with `PlaySound`, so no audio file ships.
- The splash is `assets/slinky_logo.png` (cropped from `slinkylogo.jpg`). To change it,
  replace that PNG and rebuild; no other edit is needed.
- The executable icon is `assets/slinky.ico` (built from `Desing/slinkylogo.png`, sizes
  256/128/64/48/32/16). It is embedded as an `ICON` resource by `injector_gui.rc`.

## Command line

```text
slinky_injector.exe --list
slinky_injector.exe --pid 4321
slinky_injector.exe --process javaw.exe --wait 60
slinky_injector.exe --pid 4321 --dll C:\path\to\libslinky.dll
```

| Flag | Meaning |
|---|---|
| `--list` | Show candidate `javaw.exe` / `java.exe` processes with their window titles |
| `--pid <n>` | Inject into an explicit PID |
| `--process <name.exe>` | Process name to match; default is `javaw.exe` plus `java.exe` |
| `--dll <path>` | DLL to load; default `libslinky.dll` next to the injector |
| `--wait <seconds>` | Poll for the process, then inject once it appears |

If more than one process matches, the CLI prints them and exits instead of guessing.

## Failure modes

| Message | Cause |
|---|---|
| `OpenProcess failed (5)` | Target runs elevated or under another user; run the tool elevated |
| `is a 32-bit process` | 32-bit Java; install or launch 64-bit Java |
| `has no jvm.dll loaded` | You pointed at a launcher or a stale PID instead of the JVM |
| `No se encontró Minecraft...` | No `javaw.exe` / `java.exe` with a JVM in sight for a minute; start the game |
| `No se pudo preparar libslinky.dll...` | The embedded payload could not be written (no `%LOCALAPPDATA%`/`%TEMP%`) or the exe resource is missing; rebuild the loader |
| `VirtualAllocEx failed` | Target protected or already exiting |
| `LoadLibraryW ... not present` | DLL missing, wrong architecture, or a dependency failed to resolve |
| Nothing visible after success | GUI keybind not pressed |
| `OpenSlinky: jvm.dll is not loaded...` in game | Injected into a launcher, not the JVM |
| `OpenSlinky: ... not a real Java VM...` in game | The target has a module named `jvm.dll` that is not a JVM (e.g. a stub) |
| `OpenSlinky: The Java VM had not finished starting...` | The process has no created JVM yet |

The failure dialog maps the common initialization codes (`1000`, `1001`, `2002`, `2003`,
`2004`, `1004`, `1005`, `2000`-`2006`, `5001`) to a plain-language explanation; anything
else falls back to `Initialization failed: <code>`.

`libslinky.dll` writes nothing next to the game; settings live under
`%USERPROFILE%\.slinky\`.

## Notes

- The DLL exports `slinky_init()` as well, for launchers that prefer to resolve and call it
  after `LoadLibrary`. Calling it a second time only resets the welcome notification.
- On first run the GUI loader extracts the embedded `libslinky.dll` to
  `%LOCALAPPDATA%\Slinky Rework\`. Injection is a behaviour many antivirus products flag, so
  they may quarantine that copy (or the loader itself); add the folder and the executable to
  the exclusions.
- No anti-cheat bypass is implemented or intended here. On servers that forbid client
  modification, injecting this DLL is a rule violation; use it only where you are allowed to.
