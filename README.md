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
    syna_s3706.inx            INF template (Win10 16299+, KMDF 1.15)
    syna_s3706.vcxproj
    syna_s3706.rc
    util.c
inc/common.h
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

## INF

- Hardware IDs: `ACPI\SYNA3706` and `ACPI\SYNA3910`
  (the second one lets this package load on firmware that still exposes the
  S3910 HID string).
- `NT$ARCH$.10.0...16299` - Windows 10 1709 and later, Windows 11 included.
- `KmdfLibraryVersion` is stamped from `KMDF_VERSION_MINOR=15` in the project.

## RMI4 flow

Startup:

```
write 0xFF = 0x00                 ; page 0
read  0xDD, 4 bytes  -> F12 query/cmd/ctrl/data
read  0xE3, 4 bytes  -> F01 query/cmd/ctrl/data
read  F01_DATA_BASE, 2 bytes     ; clear pending attention
write F01_CTRL_BASE+1 = 0x7F     ; enable absolute interrupts
```

Interrupt:

```
read  F01_DATA_BASE, 2 bytes             ; clear
read  F12_DATA_BASE+3, 2 bytes           ; attention bitmap (10 slots)
for slot in 0..highest_set:
    if (data[slot*8 + 0] & 0x03) == 0: skip
    x = ((data[slot*8+2] & 0x0F) << 8) | data[slot*8+1]
    y = ((data[slot*8+4] & 0x0F) << 8) | data[slot*8+3]
```

## Differences from the S3910 original

- TCM reset/ack/app-info handshake removed; RMI4 PDT parsing added.
- TCM event parsing replaced by F12 object parsing.
- Contact Identifier is now the RMI4 slot index instead of the low nibble of the
  status byte.
- Dead TCM globals/struct removed.
- INF retargeted to Windows 10, KMDF pinned to 1.15.

## Not yet handled

- Reset GPIO (GPIO 8) and power rails - the ACPI entry currently only provides
  the interrupt, matching what the S3910 driver needed.
- Runtime resolution query (F12 query max_x/max_y); 1080x2340 is hard-coded.
- Firmware update / sleep / wake gestures.
