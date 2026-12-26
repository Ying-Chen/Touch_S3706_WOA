# Synaptics S3706 Windows driver (KMDF HID minidriver)

Derived from the S3910 vhidmini project (`Shandorman` / `jiganomegsdfdf`), which
is itself based on Microsoft's `vhidmini2` sample. The transport layer was
converted from TCM 2.0 to **RMI4** to match the S3706 silicon.

## Layout

```
syna_s3706.sln
build.ps1                     script build (EWDK or installed WDK)
driver/
  vhidmini.c                  driver + RMI4 transport
  vhidmini.h
  trace.h
  kmdf/
    syna_s3706.inx            INF template (Win10 18362+, KMDF 1.15)
    syna_s3706.vcxproj
    syna_s3706.rc
    util.c
inc/common.h
tools/touchtester/            ARM64 Win32 paint/stress tester (no WDK)
```

## Build

```powershell
# EWDK, nothing installed
.\build.ps1 -EwdkRoot D:\

# or an existing WDK + VS Build Tools
.\build.ps1
```

### Which toolchain

| Option | What to install | Rough size |
|---|---|---|
| EWDK ISO | mount / extract, no install | ~18 GB ISO |
| **VS Build Tools 2022 + WDK** | Build Tools workload + WDK | ~7 GB installed |
| Existing VS 2022 | add the WDK | - |

Build Tools is enough; the Visual Studio IDE is not needed. Required pieces:

1. **Visual Studio Build Tools 2022** with the *Desktop development with C++*
   workload (MSVC v143 compiler/linker + Windows SDK).
   Silent install:
   ```
   vs_BuildTools.exe --quiet --wait --norestart ^
     --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended
   ```
2. **WDK** (Windows 11 WDK, v10.0.22621 or newer) from
   <https://learn.microsoft.com/windows-hardware/drivers/download-the-wdk>.
   It installs the `WindowsKernelModeDriver10.0` MSBuild platform toolset into
   the Build Tools MSBuild directory and registers `KitsRoot10`.

`build.ps1` finds `msbuild.exe` with vswhere and the kit root from the registry,
then picks the newest version that contains both `Include\<ver>\km` and
`Lib\<ver>\km\<arch>` (so an SDK-only version is never selected) and prefers the
64-bit MSBuild.

> WDK 26100 ships `InfVerif.dll` only for x64/arm64. The 32-bit
> `MSBuild\Current\Bin\MSBuild.exe` fails with
> `Unable to load DLL 'x86\InfVerif.dll'`, so the script uses
> `MSBuild\Current\Bin\amd64\MSBuild.exe` when it exists.

`build.ps1` imports the EWDK environment (`LaunchBuildEnv.cmd`), locates
`msbuild.exe`, picks the installed SDK version, builds ARM64 Release into
`out\Release\ARM64`, and generates `syna_s3706.cat` with `Inf2Cat`.

## Signing (GitHub Actions)

The workflow runs `build.ps1 -Sign`:

- creates a `CN=WoaTest` self-signed code-signing certificate if no matching
  certificate is already imported;
- signs `syna_s3706.sys` with an embedded signature **before** `Inf2Cat`;
- generates `syna_s3706.cat` with `Inf2Cat`, then signs the catalog;
- uploads `syna_s3706.sys`, `syna_s3706.inf`, `syna_s3706.cat`, and the
  exported public certificate `<CertSubject>.cer`.

The `.sys` must be signed before the catalog is generated, otherwise the
catalog hashes the unsigned file and the signature does not validate.

### Stable / already-trusted certificate (optional secrets)

By default the runner creates a **new** self-signed certificate on every run
(new thumbprint), so you must import the new `.cer` on the target. To use the
same certificate the target already trusts, add these repository secrets:

| Secret | Meaning |
|---|---|
| `SIGN_CERT_PFX_BASE64` | Base64 of the PFX file (must include the private key) |
| `SIGN_CERT_PASSWORD` | PFX password |
| `SIGN_CERT_SUBJECT` | Optional CN (default `WoaTest`); must match the PFX subject |

The workflow imports the PFX into the runner's machine store; `build.ps1`
finds it by subject, signs the `.sys` and `.cat` with it, and exports its
public `.cer`. If the secrets are absent, the self-signed path is used.

Export the certificate your device already trusts (run as Administrator on the
machine that has the private key; replace the password):

```powershell
$cert = Get-ChildItem Cert:\LocalMachine\My |
    Where-Object { $_.Subject -eq 'CN=WoaTest' } | Select-Object -First 1
$pwd = ConvertTo-SecureString 'pfx-password' -AsPlainText -Force
Export-PfxCertificate -Cert $cert -FilePath WoaTest.pfx -Password $pwd
[Convert]::ToBase64String([IO.File]::ReadAllBytes('WoaTest.pfx')) |
    Set-Content WoaTest.pfx.b64
```

Put the contents of `WoaTest.pfx.b64` in `SIGN_CERT_PFX_BASE64`, the PFX
password in `SIGN_CERT_PASSWORD`, and (if its CN is not `WoaTest`) set
`SIGN_CERT_SUBJECT`. Delete the local `.pfx`/`.b64` files afterwards.

### Trusting the certificate on the target

For an ARM64 kernel driver signed by a self-signed certificate, Windows
requires the certificate to be trusted **and** test signing enabled (unless
you use a Microsoft-issued certificate):

```bat
certutil -addstore Root WoaTest.cer
certutil -addstore TrustedPublisher WoaTest.cer
bcdedit /set testsigning on
```

Secure Boot may also need to be off for test signing. If the device already
trusts the `WoaTest` certificate (for example from the WinPE driver package's
`sign.ps1`), use the PFX-secret path above with that same certificate so the
touch driver is accepted without re-importing a new certificate.

The driver's HID identity is now Synaptics S3706 (VID `0x06CB`, PID `0x3706`);
the report descriptor is the 10-finger touchscreen (report ID `0x54`) with the
`Contact Count Maximum` feature.

## INF

- Hardware ID: `ACPI\SYNA3706` (Synaptics S3706; the S3910 fallback was
  removed).
- INF provider: `Ying-Chen`; manufacturer: `Synaptics`; device:
  `Synaptics S3706 Touchscreen Controller Device`.
- HID attributes: VID `0x06CB`, PID `0x3706`, version `0x0100`.
- `NT$ARCH$.10.0...18362` - Windows 10 1903 and later, Windows 11 included.
- `KmdfLibraryVersion` is stamped from `KMDF_VERSION_MINOR=15` in the project.

## Driver cleanup

The vhidmini2 sample scaffolding that this driver inherited was removed:

- vendor-defined control feature (`GetFeature`/`SetFeature` attribute
  protocol), `WriteReport`, `SetOutputReport`,
  `HIDMINI_INPUT_REPORT`/`HIDMINI_OUTPUT_REPORT`/`HIDMINI_CONTROL_INFO`, and
  the unused vendor `GetInputReport` path;
- the unused `EvtTimerFunc` timer, `DeviceData`, `OutputReport`, the
  `SpbDeviceRead` helper, the registry report-descriptor hooks, the UMDF code
  paths, and the S3910 `ACPI\SYNA3910` fallback;
- the sample placeholder HID IDs/strings and the S3910/SPI leftovers.

The touch HID path now:

- returns the `Contact Count Maximum` feature via `GetFeature`/`SetFeature`;
- returns the last 10-finger input report for `GET_INPUT_REPORT`;
- completes HID read requests from the interrupt; no periodic timer is used;
- uses the Synaptics/S3706 HID strings and the 0x06CB/0x3706 identity.

## Reset GPIO and power

The TSC1 `_CRS` now exposes the panel reset as a `GpioIo` on GIO0 pin 8, in
addition to the I2C8 target and the GpioInt on pin 9. The driver parses the
`GPIO_IO` connection, opens the resource-hub GPIO target, and toggles reset
low for 10 ms and high for 100 ms before the RMI4 init, matching the Android
S3706 reset (10 ms low / 80 ms after release) and the FT3658/STFingerTipS521
reference drivers.

TSC1 `_PS0`/`_PS3`/`PGID`/`DBUF` and the PEP0/ABD power path are still present
in the DSDT: they are the panel power path, not sample residue. Only the
unused `Alias (PSUB, _SUB)` was removed.

## RMI4 flow

Startup:

```
write 0xFF = 0x00                 ; page 0
read  0xDD, 4 bytes  -> F12 query/cmd/ctrl/data
read  0xE3, 4 bytes  -> F01 query/cmd/ctrl/data
read/write F01_CTRL_BASE         ; clear sleep bits, set configured (0x80)
read  F01_DATA_BASE+1           ; clear pending attention
write F01_CTRL_BASE+1 = 0x04     ; enable only the F12 absolute-touch source
```

Interrupt:

```
read  F01_DATA_BASE, 2 bytes             ; clear; check interrupt status bit 2
read  F12_DATA_BASE+3, 2 bytes           ; attention bitmap (10 slots)
read  F12_DATA_BASE, 8 * max(1, slots)   ; ALWAYS; also clears the F12 interrupt
for slot in 0..highest_set:
    if ((attention & (1 << slot)) == 0): skip
    if data[slot*8 + 0] == 0: skip
    x = ((data[slot*8+2] & 0x0F) << 8) | data[slot*8+1]
    y = ((data[slot*8+4] & 0x0F) << 8) | data[slot*8+3]
```

### Interrupt-storm hardening

The TSC1 GpioInt is level-triggered (ActiveLow). A level interrupt must be
acknowledged in the device on every invocation, otherwise the GPIO line stays
asserted and the ISR runs back-to-back. Three bugs could keep it asserted:

1. The ISR skipped the F12 data read whenever the attention bitmap was zero
   (the finger-release case). The Android driver always reads at least one
   8-byte object; the F12 interrupt is only cleared by that read. The ISR now
   always performs the read, even when it only needs to report zero contacts.
2. Startup enabled all RMI interrupt sources (`0x7F`) while the driver only
   services F12 absolute touch. It now writes only `0x04` (the F12 ABS bit).
3. The driver never set the F01 "configured" bit after reset. Both the Android
   driver and Linux `rmi_f01` set bit 7 of F01 control 0 (and clear the sleep
   bits) before enabling interrupts. Without it the controller can remain
   "unconfigured" and hold the attention line asserted.

The ISR also now returns `FALSE` when the F01/F12 reads fail or the interrupt
source is not the enabled touch bit, instead of always claiming the
interrupt. This prevents a failed I2C read from turning into a claimed
interrupt loop. On D0 exit the driver writes 0 to the F01 interrupt control
register before closing the I2C target.

Note: the start-up hang was fixed in the DSDT/PEP resource tables, not in the
ISR: the missing I2C8 QUP entry (clocks/NoC/pinmux) and the TSC1 touch LDO votes
were added to the firmware. The no-interrupt builds are now stable. These ISR
hardening changes remain in place for the normal build.

### Release-report delivery

HIDCLASS normally has a read request pending, but there is a gap between
completing one report and posting the next read. If the final contact-up
report arrives in that gap, the old code stored it in `InputReport` and only
completed a request on the next interrupt. The next finger-down report could
then overwrite the stored up report: Windows kept the old contact active and
the next touch looked like a drag (the desktop selection box or paint stroke
connected to the previous one).

The ISR now records the latest report and an `InputReportPending` flag under a
WDF spinlock. A new `ReadReport` hands out the pending report immediately
instead of waiting for another touch interrupt. The lock also protects
`GetInputReport`, and `OnD0Entry` clears any pre-suspend pending report. The
F12 attention bit is checked per slot (attention && status != 0), matching the
Android/OPPO reference, so stale slots cannot keep a released contact alive.

The all-up report also needs an explicit leave point. Windows releases a HID
touch contact on a report containing a point with the Tip Switch cleared
(`0x06` = In Range + Confidence); a Contact Count of 0 can leave the last
contact active.
The Synaptics Windows references (`s3910`, `atoll`) send exactly this leave
point, so the `attention == 0` path now reports one leave point with Contact
Count 1 instead of an empty report.

### Diagnostic build (temporary)

Current switches in `driver/vhidmini.c`:

- `TOUCH_DIAG_NO_IRQ=0`: normal mode; enable the F01 touch interrupt and
  `WdfInterruptEnable`.
- `TOUCH_DIAG_SKIP_I2C=0`: open the I2C target and run the RMI4 init.
- `TOUCH_DIAG_I2C_STAGE=3`: full RMI4 init.
- `TOUCH_DIAG_SKIP_RESET=0`: toggle the reset GPIO.
- `TOUCH_DIAG_SKIP_SPB_OPEN=0`: open the I2C target.

The `TOUCH_DIAG_SKIP_I2C=1` build (no RMI4 I2C, no IRQ), the stage 1 build
(page-select write only) and the stage 3 build (full RMI4 init, no IRQ) are all
stable with the fixed firmware; stage 3 showed no yellow mark, so the full RMI4
init succeeded. The current build enables the F01 touch interrupt and
`WdfInterruptEnable`; touch now works, and the release-report delivery fix
above is included. The diagnostic switches can be removed after the stress
tests pass. If the system hangs again, set `TOUCH_DIAG_NO_IRQ=1` to return to
the no-interrupt build.

`TOUCH_DIAG_SKIP_RESET=1` and `TOUCH_DIAG_SKIP_SPB_OPEN=1` remain available for
further bisection. For normal operation set `TOUCH_DIAG_NO_IRQ` and all
`TOUCH_DIAG_SKIP_*` switches to `0`, and set `TOUCH_DIAG_I2C_STAGE` to `3`
(`3` is the full init; `0` is not a valid stage). The older `SKIP_I2C=1`
still means "perform no RMI4 I2C".

## Startup timeouts and WinPE

The driver now:

- limits SPB writes (`WdfIoTargetSendWriteSynchronously`), SPB reads,
  `SpbWriteRead` sequences, and reset-GPIO writes to a 1-second timeout;
- rejects all-0xFF F12/F01 PDT entries (floating bus / panel in reset) and
  resets the cached PDT bases before every start. A failed RMI4 init returns a
  start error instead of enabling interrupts;
- checks the page-select, pending-attention, and enable-interrupt writes.

This matters in WinPE: the touch driver needs the I2C8 controller
(`qci2c7150`), GIO0 (`qcgpio`), PEP0 (`qcpep7150`), and the SPMI/PMIC/ABD
drivers loaded and started before touching the S3706. TSC1's `_DEP` only
orders PnP start for devices that already exist; it does not load missing
drivers or power the I2C bus. If those are missing, the driver now fails with
Code 10 instead of hanging. The driver now resets GPIO 8 from the TSC1
`GpioIo` before RMI4 init; if the GPIO resource is absent the old behavior
applies.

## Differences from the S3910 original

- TCM reset/ack/app-info handshake removed; RMI4 PDT parsing added.
- TCM event parsing replaced by F12 object parsing.
- Contact Identifier is now the RMI4 slot index instead of the low nibble of the
  status byte.
- Dead TCM globals/struct removed.
- INF retargeted to Windows 10, KMDF pinned to 1.15.
- Vendor control feature/output-report/UMDF/timer/registry sample code
  removed; HID identity set to Synaptics 0x06CB/0x3706 with Synaptics/S3706
  HID strings.
- Reset GPIO 8 added through TSC1 `GpioIo`; reset sequencing follows the
  FT3658/STFingerTipS521 references.

## Not yet handled

- Touch power rails are voted by the firmware PEP0 TSC1 `LPXC` entry
  (`LDO7_C` and `LDO12_A`); the driver does not control them directly.
- Panel power rails are still managed by the ACPI PEP0/ABD `_PS0`/`_PS3`
  path; no separate power-rail GPIO is exposed.
- Runtime resolution query (F12 query max_x/max_y); 1080x2340 is hard-coded.
- Firmware update / sleep / wake gestures.

## Touch test application

`tools/touchtester/` contains an ARM64 Win32 paint/stress tester built by
`.github/workflows/build-touchtester.yml`. It uses no WDK, only MSVC and the
Windows SDK. It draws every WM_TOUCH contact (with an ID label on
press/release), records contact counts, press/release counts, full-release
transitions and a 1..10 contact histogram, and runs a 30-second stress
session with a summary. See
`tools/touchtester/README.md` for the WinPE test procedure.

## Reference drivers

The rewrite was checked against the sources under `/home/yc/xbl`:

- `atoll-synaptics-tcm-main` - same Synaptics/vhidmini HID family; confirms
  report ID `0x54`, 10 fingers, and the `Contact Count Maximum` feature value
  10.
- `FT3658-Touch-main`, `STFingerTipS521-Touch-main-dev-Touch` - clean
  Windows-on-ARM KMDF touch drivers; used for the GPIO reset
  (`TchResetController`/`SetResetGPIO`) and the touch-power expectations.
- `fts1ba90a_win-main`, `sw42000-touch-main`, `gtx9886-driver-main` - other
  vhidmini-based touch drivers; confirm which sample scaffolding is
  unnecessary for a real touchscreen.
