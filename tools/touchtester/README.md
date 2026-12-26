# S3706 touch paint/stress tester

`touchtester.exe` is a small ARM64 Win32 paint-style tester for the S3706
touchscreen. It does not use the WDK; it only needs the Windows SDK and MSVC.

## Build

The GitHub workflow `.github/workflows/build-touchtester.yml` builds the
ARM64 executable with MSBuild and uploads the `touchtester-arm64` artifact.
Run that workflow manually (or push a change under `tools/touchtester/`).

There is no WDK dependency. If building locally on Windows, use the x64
MSBuild from VS 2022:

```powershell
msbuild tools\touchtester\touchtester.vcxproj /p:Configuration=Release /p:Platform=ARM64
```

The output is `tools/touchtester/bin/ARM64/Release/touchtester.exe`.

## Run in WinPE

Copy `touchtester.exe` into WinPE (or a writable data drive) and start it.
The executable is ARM64. It uses the static C runtime, so it has no VC
redistributable dependency. If WinPE blocks an unsigned user-mode executable,
sign it with the same `WoaTest` certificate used for the driver, or enable
the same test-signing/developer-mode policy used for the driver.

The app is maximized and topmost. The top bar has `STRESS`, `CLEAR`, and
`EXIT` buttons. Click/tap them with a mouse or a primary-finger tap; draw in
the area below with 1–10 fingers. Keyboard shortcuts: `S` start/stop the
30-second stress test, `C` clear the canvas, `R` reset counters, `Esc` exit.
The last stress summary is also appended to `touchtester.log` in the current
directory when that directory is writable (run from a writable data drive to
keep it).

## What the counters mean

| Field | Meaning |
|---|---|
| `Contacts` | Current active contacts from WM_TOUCH; should be 0 after lifting all fingers |
| `Max` | Maximum simultaneous contacts seen since the last counter reset |
| `Down/Up` | Contact down/up events (canvas contacts, not header touches) |
| `Releases` | Number of frames where the active canvas contact count went to 0 |
| `Hist` | Number of frames with H1, H2, … simultaneous contacts; H1 = single-touch frames, H2+ = multi-touch frames |
| `TouchFrames` | Number of WM_TOUCH messages received |
| `Mouse down/move` | Mouse messages on the canvas; the primary touch point also generates mouse messages |
| `Stress` | Idle, running countdown, or last 30-second stress duration |
| `Basic` | `single=YES` after an H1 frame, `multi=YES` after `Max >= 2`, `release=YES` after a full lift |

If `TouchFrames` stays 0 while the finger moves the mouse pointer, the touch
stack is not delivering `WM_TOUCH` to the app (mouse-only/touch-stack issue in
that environment), not necessarily a driver issue. Test on full Windows or use
a raw HID report reader to check the driver's multi-touch report independently.

## Suggested test sequence

1. Single finger: draw, tap, long-press, drag to screen edges/corners.
2. Two/three fingers: draw independently; `Max` must increase and `Hist` must
   show `H2`/`H3` frames. Contact IDs must not jump between fingers.
3. Lift all fingers: `Contacts` must return to 0; `Releases` must increase.
   Repeat press/release quickly 50–100 times (the original hang was in the
   release path).
4. Stress: press `S`, draw continuously with one finger for a few seconds,
   then with 2–10 fingers for the rest of the 30 s. Check the final `Max`,
   `Hist`, `Down/Up`, and `Releases`. Repeat single-finger and multi-finger
   sessions.
5. Leave the app idle after touching; the system must remain responsive.
6. Repeat after a reboot and after disabling/enabling the S3706 device.

The tester deliberately does not simulate touch input; it reports the real
WM_TOUCH contacts from the panel and the Windows touch stack.

## If a new stroke joins the previous one

The tester draws an `ID n` label only when a contact goes down or up, and
repaints only the changed region. If lifting a finger and drawing elsewhere
produces a connecting line:

- Watch `Contacts` after lifting. If it stays above 0 (or only returns to 0
  when the next touch arrives), the release report was not delivered before
  the new touch.
- If the new stroke has no new `ID` label at its start, the touch stack sent
  it as a MOVE of the old contact, not as a new DOWN.
- The header's `Down` and `Releases` counters will show the missing release.

That points at the touch driver / HID report delivery path, not at the
paint rendering. Capture `Contacts`, `Down`, `Up`, and `Releases` around the
failure before changing the driver.
