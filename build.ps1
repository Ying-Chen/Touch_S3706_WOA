<#
.SYNOPSIS
    Build the Synaptics S3706 HID-minidriver without installing Visual Studio.

.DESCRIPTION
    Two ways to get a build environment:

      1) EWDK (recommended, nothing is installed)
         Mount the Enterprise WDK ISO, then:
             .\build.ps1 -EwdkRoot D:\
         The script calls LaunchBuildEnv.cmd, imports the resulting environment
         into this process, and builds with the msbuild/EWDK toolset.

      2) An already installed WDK + VS Build Tools (the IDE is NOT required)
             .\build.ps1
         msbuild is located with vswhere, the WDK root from the registry.

    Output: <repo>\out\<Configuration>\<Platform>\
        syna_s3706.sys, syna_s3706.inf, syna_s3706.cat (unless -NoCatalog),
        plus <CertSubject>.cer when -Sign

    The INF targets Windows 10 1903 (18362) and later; KMDF is pinned to 1.15.

.PARAMETER EwdkRoot
    Root of the mounted/extracted EWDK ISO (the folder that has
    LaunchBuildEnv.cmd). Example: D:\

.PARAMETER Platform
    ARM64 (default), x64 or Win32.

.PARAMETER Configuration
    Release (default) or Debug.

.PARAMETER OutputDirectory
    Override the output folder. Default: <repo>\out\<Configuration>\<Platform>

.PARAMETER NoCatalog
    Do not run Inf2Cat.

.PARAMETER Sign
    Sign the driver (.sys) with an embedded signature and sign the catalog
    (.cat) with a self-signed test certificate, or an existing certificate
    with the given subject. The public certificate is exported as
    <CertSubject>.cer. Requires admin to create the certificate in the
    machine store; the certificate must be trusted on the target device.

.PARAMETER CertSubject
    Certificate subject (CN) used by -Sign. Default WoaTest.
#>
#Requires -Version 5.1
[CmdletBinding()]
param(
    [ValidateSet('ARM64', 'x64', 'Win32')]
    [string]$Platform = 'ARM64',

    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',

    [string]$EwdkRoot,
    [string]$OutputDirectory,

    [switch]$NoCatalog,
    [switch]$Sign,
    [string]$CertSubject = 'WoaTest'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$repo = Split-Path -Parent $MyInvocation.MyCommand.Path
$sln = Join-Path $repo 'syna_s3706.sln'

if (-not (Test-Path -LiteralPath $sln)) {
    throw "Solution not found: $sln"
}

function Write-Step([string]$Text) {
    Write-Host ''
    Write-Host "==> $Text" -ForegroundColor Cyan
}

function Import-Environment([string]$LaunchCmd) {
    # Running "cmd /c call <path> && set" directly from PowerShell runs into
    # nested-quote problems; use a temporary batch file and capture stdout.
    $tmpCmd = Join-Path ([IO.Path]::GetTempPath()) ("ewdk_env_{0}.cmd" -f $PID)
    $tmpOut = Join-Path ([IO.Path]::GetTempPath()) ("ewdk_env_{0}.txt" -f $PID)
    @(
        '@echo off'
        ('call "{0}" >nul 2>&1' -f $LaunchCmd)
        'if errorlevel 1 exit /b 1'
        'set'
    ) | Set-Content -LiteralPath $tmpCmd -Encoding ASCII

    $proc = Start-Process -FilePath $env:ComSpec -ArgumentList @('/d', '/c', ('"{0}"' -f $tmpCmd)) `
        -NoNewWindow -Wait -PassThru -RedirectStandardOutput $tmpOut
    $lines = @(Get-Content -LiteralPath $tmpOut -ErrorAction SilentlyContinue)
    Remove-Item -LiteralPath $tmpCmd, $tmpOut -Force -ErrorAction SilentlyContinue

    if ($proc.ExitCode -ne 0) {
        throw "LaunchBuildEnv.cmd failed ($($proc.ExitCode)): $LaunchCmd"
    }
    foreach ($line in $lines) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) {
            $name = $line.Substring(0, $eq)
            $value = $line.Substring($eq + 1)
            Set-Item -Path "env:$name" -Value $value
        }
    }
}

function Find-MSBuild {
    # WDK 26100 ships InfVerif.dll only for x64/arm64. The default
    # MSBuild\Current\Bin\MSBuild.exe is 32-bit and fails with
    # "Unable to load DLL 'x86\InfVerif.dll'", so prefer the 64-bit one.
    $candidates = @()

    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $root = & $vswhere -latest -products * -property installationPath
        if ($root) {
            $hostArch = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'arm64' } else { 'amd64' }
            $candidates += (Join-Path $root "MSBuild\Current\Bin\$hostArch\MSBuild.exe")
            $candidates += (Join-Path $root 'MSBuild\Current\Bin\MSBuild.exe')
        }
    }

    if (Test-Path -LiteralPath "${env:ProgramFiles}\Microsoft Visual Studio") {
        $candidates += @(Get-ChildItem "${env:ProgramFiles}\Microsoft Visual Studio" -Recurse -Filter MSBuild.exe `
            -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -like '*\MSBuild\Current\Bin\amd64\MSBuild.exe' } |
            Sort-Object FullName -Descending | ForEach-Object { $_.FullName })
    }

    $cmd = Get-Command msbuild.exe -ErrorAction SilentlyContinue
    if ($cmd) { $candidates += $cmd.Source }

    foreach ($path in $candidates) {
        if ($path -and (Test-Path -LiteralPath $path)) { return $path }
    }

    return $null
}

function Find-WdkRoot {
    if ($env:WDKContentRoot -and (Test-Path -LiteralPath $env:WDKContentRoot)) {
        return $env:WDKContentRoot
    }
    $key = 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots'
    if (Test-Path $key) {
        $kits = (Get-ItemProperty -Path $key -Name 'KitsRoot10' -ErrorAction SilentlyContinue).KitsRoot10
        if ($kits -and (Test-Path -LiteralPath $kits)) { return $kits }
    }
    return $null
}

# --------------------------------------------------------------------------
# Environment
# --------------------------------------------------------------------------
$wdkRoot = $null

if ($EwdkRoot) {
    $launch = Join-Path $EwdkRoot 'LaunchBuildEnv.cmd'
    if (-not (Test-Path -LiteralPath $launch)) {
        throw "LaunchBuildEnv.cmd not found under -EwdkRoot: $EwdkRoot"
    }
    Write-Step "Importing EWDK environment from $launch"
    Import-Environment $launch
    $wdkRoot = $env:WDKContentRoot
}

$msbuild = Find-MSBuild
if (-not $msbuild) {
    throw @'
msbuild.exe was not found.

Use the Enterprise WDK (no installation):
  1. Download the EWDK ISO from Microsoft (mounted or extracted).
  2. Run:  .\build.ps1 -EwdkRoot X:\

Or install "Visual Studio Build Tools" with the C++ workload and the WDK.
'@
}

if (-not $wdkRoot) {
    $wdkRoot = Find-WdkRoot
}
if ($wdkRoot) {
    $env:WDKContentRoot = $wdkRoot
}

# When msbuild is launched outside a developer prompt, VCTargetsPath may be
# unset; derive it from the VS installation so the .vcxproj imports resolve.
# Walk up to the <VS>\MSBuild directory (works for both Bin\ and Bin\amd64\).
if (-not $env:VCTargetsPath) {
    $dir = Split-Path $msbuild -Parent
    while ($dir -and (Split-Path $dir -Leaf) -ne 'MSBuild') {
        $parent = Split-Path $dir -Parent
        if (-not $parent -or $parent -eq $dir) { break }
        $dir = $parent
    }
    if ($dir -and (Split-Path $dir -Leaf) -eq 'MSBuild') {
        $vcRoot = Join-Path $dir 'Microsoft\VC'
        if (Test-Path -LiteralPath $vcRoot) {
            $toolset = Get-ChildItem -LiteralPath $vcRoot -Directory -Filter 'v1*' -ErrorAction SilentlyContinue |
                Sort-Object Name -Descending | Select-Object -First 1
            if ($toolset) { $env:VCTargetsPath = $toolset.FullName + '\' }
        }
    }
}

# Pick the newest version that has BOTH the WDK kernel headers (Include\ver\km)
# and kernel libs (Lib\ver\km\<arch>). This avoids selecting an SDK-only
# version, which builds nothing but produces confusing link errors.
$targetVersion = $null
if ($wdkRoot) {
    $archDir = switch ($Platform) {
        'ARM64' { 'arm64' }
        'x64'   { 'x64' }
        default { 'x86' }
    }
    $versions = Get-ChildItem (Join-Path $wdkRoot 'Include') -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^10\.\d+\.\d+\.\d+$' } |
        Where-Object {
            (Test-Path -LiteralPath (Join-Path $wdkRoot "Include\$($_.Name)\km")) -and
            (Test-Path -LiteralPath (Join-Path $wdkRoot "Lib\$($_.Name)\km\$archDir"))
        } |
        Sort-Object { [version]$_.Name } -Descending
    if ($versions) { $targetVersion = $versions[0].Name }
}

# --------------------------------------------------------------------------
# Build
# --------------------------------------------------------------------------
if (-not $OutputDirectory) {
    $OutputDirectory = Join-Path $repo (Join-Path 'out' (Join-Path $Configuration $Platform))
}
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null

Write-Step "msbuild:    $msbuild"
Write-Step "WDK root:   $wdkRoot"
Write-Step "SDK ver:    $targetVersion"
Write-Step "Output:     $OutputDirectory"

# Keep the default OutDir (SolutionDir\<Platform>\<Configuration>) so that no
# trailing-backslash path has to survive command-line quoting.
$msbuildArgs = @(
    $sln
    '/t:Rebuild'
    "/p:Configuration=$Configuration"
    "/p:Platform=$Platform"
    '/p:SignMode=Off'
    '/p:ApiValidator_Enable=false'
    '/nologo'
    '/v:minimal'
)
if ($targetVersion) {
    $msbuildArgs += "/p:WindowsTargetPlatformVersion=$targetVersion"
}

& $msbuild @msbuildArgs
if ($LASTEXITCODE -ne 0) {
    throw "Build failed ($LASTEXITCODE)."
}

$builtDir = Join-Path $repo (Join-Path $Platform $Configuration)
$sys = Join-Path $builtDir 'syna_s3706.sys'
if (-not (Test-Path -LiteralPath $sys)) {
    $candidate = Get-ChildItem -LiteralPath $repo -Recurse -Filter 'syna_s3706.sys' -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $candidate) {
        throw 'Build succeeded but syna_s3706.sys was not found.'
    }
    $builtDir = $candidate.DirectoryName
    $sys = $candidate.FullName
}

$inf = Join-Path $builtDir 'syna_s3706.inf'
if (-not (Test-Path -LiteralPath $inf)) {
    throw "Stamped INF not found next to $sys"
}

Copy-Item -LiteralPath $sys, $inf -Destination $OutputDirectory -Force
Write-Step "Built: $sys"

# --------------------------------------------------------------------------
# Optional signing: certificate + embedded .sys signature (before Inf2Cat)
# --------------------------------------------------------------------------
$signtool = $null
$cer = $null
if ($Sign) {
    if ($NoCatalog) {
        throw '-Sign requires a catalog; do not combine it with -NoCatalog.'
    }

    Write-Step "Signing certificate: CN=$CertSubject"
    $cert = Get-ChildItem Cert:\LocalMachine\My |
        Where-Object { $_.Subject -eq "CN=$CertSubject" } | Select-Object -First 1
    if (-not $cert) {
        $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=$CertSubject" `
            -CertStoreLocation Cert:\LocalMachine\My -HashAlgorithm SHA256
        Write-Host 'Created a new self-signed certificate.' -ForegroundColor Yellow
    }

    $cer = Join-Path $OutputDirectory "$CertSubject.cer"
    Export-Certificate -Cert $cert -FilePath $cer -Force | Out-Null

    if ($wdkRoot) {
        $signtool = Get-ChildItem (Join-Path $wdkRoot 'bin') -Recurse -Filter signtool.exe `
            -ErrorAction SilentlyContinue | Sort-Object FullName -Descending | Select-Object -First 1
        if ($signtool) { $signtool = $signtool.FullName }
    }
    if (-not $signtool) { throw 'signtool.exe not found.' }

    $outputSys = Join-Path $OutputDirectory 'syna_s3706.sys'
    if (-not (Test-Path -LiteralPath $outputSys)) {
        throw "Built driver not found: $outputSys"
    }
    Write-Step "Signing driver: $outputSys"
    & $signtool sign /fd SHA256 /ph /a /sm /s My /n $CertSubject $outputSys
    if ($LASTEXITCODE -ne 0) { throw 'signtool failed on syna_s3706.sys.' }
}

# --------------------------------------------------------------------------
# Catalog
# --------------------------------------------------------------------------
if (-not $NoCatalog) {
    $inf2cat = $null
    if ($wdkRoot) {
        $inf2cat = Get-ChildItem (Join-Path $wdkRoot 'bin') -Recurse -Filter Inf2Cat.exe `
            -ErrorAction SilentlyContinue | Sort-Object FullName -Descending | Select-Object -First 1
        if ($inf2cat) { $inf2cat = $inf2cat.FullName }
    }

    if (-not $inf2cat) {
        Write-Warning 'Inf2Cat.exe not found; skipping catalog generation.'
    }
    else {
        Write-Step "Inf2Cat: $inf2cat"
        $osList = @('10_VB_ARM64', '10_RS5_ARM64', '10_ARM64')
        if ($Platform -ne 'ARM64') {
            $osList = @('10_VB_X64', '10_RS5_X64', '10_X64')
        }
        $ok = $false
        foreach ($os in $osList) {
            & $inf2cat "/driver:$OutputDirectory" "/os:$os" /uselocaltime
            if ($LASTEXITCODE -eq 0) { Write-Step "Catalog target: $os"; $ok = $true; break }
        }
        if (-not $ok) { throw 'Inf2Cat failed for every OS target.' }
    }
}

# --------------------------------------------------------------------------
# Optional: sign the catalog (after Inf2Cat, so it hashes the signed .sys)
# --------------------------------------------------------------------------
if ($Sign) {
    $cat = Join-Path $OutputDirectory 'syna_s3706.cat'
    if (-not (Test-Path -LiteralPath $cat)) {
        throw 'syna_s3706.cat was not generated; cannot sign it.'
    }

    Write-Step "Signing catalog: $cat"
    & $signtool sign /fd SHA256 /a /sm /s My /n $CertSubject $cat
    if ($LASTEXITCODE -ne 0) { throw 'signtool failed on syna_s3706.cat.' }
    Write-Host "Certificate exported to $cer - import it into Trusted Root and Trusted Publishers on the device." -ForegroundColor Yellow
}

Write-Step 'Done'
Get-ChildItem -LiteralPath $OutputDirectory -File | Select-Object Name, Length | Format-Table -AutoSize
