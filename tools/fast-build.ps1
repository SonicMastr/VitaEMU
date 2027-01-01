<#
.SYNOPSIS
Builds a faster vitaemu: built to record, run once, and built again with what the run showed.

.DESCRIPTION
The run is the first seconds of a console's start, in a window, and leaves the console as it was. Everything after
the script's own options goes to `vitaemu run`, so name a console and its storage as usual:

    tools\fast-build.ps1 --console D:\vita\console1 --image D:\vita\emmc.img

The keys come from --keys or VITAEMU_KEYS. The result is build-fast\Release\vitaemu.exe; it computes the same as the
ordinary build. After a change of the source, run the script again.

.PARAMETER Seconds
How much of the start is recorded, in seconds of the machine's own clock.

.PARAMETER Build
The directory to build in.

.PARAMETER Avx512
Builds for processors with AVX-512, which others cannot run, in build-avx512-fast.
#>
[CmdletBinding(PositionalBinding = $false)]
param(
    [int] $Seconds = 16,
    [string] $Build,  # build-fast, beside this folder
    [switch] $Avx512,
    [Parameter(ValueFromRemainingArguments)] [string[]] $Run
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false  # exit statuses are looked at here
# Not as the parameter's default value: Windows PowerShell with -File does not know $PSScriptRoot there.
if (-not $Build) { $Build = Join-Path (Split-Path $PSScriptRoot) $(if ($Avx512) { 'build-avx512-fast' } else { 'build-fast' }) }

if ($Run -notcontains '--console') { throw 'Name a console, as for "vitaemu run": --console <dir> --image <file>' }
foreach ($option in '--keep-writes', '--resume', '--seconds', '--usb') {
    if ($Run -contains $option) { throw "$option is not for the recorded run" }
}

# Visual Studio's own first: one that came with something else can choose an old Windows SDK.
$where = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$studio = if (Test-Path $where) { & $where -version '[17,18)' -latest -property installationPath }
$cmake = "$studio\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if (-not (Test-Path $cmake)) { $cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source }
if (-not $cmake) { throw 'cmake was not found: it comes with the C++ tools of Visual Studio 2022' }

function Invoke-Build {
    param([Parameter(Mandatory)] [ValidateSet('record', 'use')] [string] $Step)
    & $cmake -S (Split-Path $PSScriptRoot) -B $Build -G 'Visual Studio 17 2022' -A x64 "-DVITAEMU_PROFILE=$Step" `
        "-DVITAEMU_AVX512=$([int] $Avx512.IsPresent)"
    if ($LASTEXITCODE) { throw 'the configuration failed' }
    & $cmake --build $Build --config Release --parallel --target vitaemu
    if ($LASTEXITCODE) { throw 'the build failed' }
}

$record = Join-Path $Build 'vitaemu.pgd'
$program = Join-Path $Build 'Release\vitaemu.exe'
Get-ChildItem $Build -Recurse -Filter 'vitaemu!*.pgc' -ErrorAction SilentlyContinue | Remove-Item

Write-Host 'Building to record...'
Invoke-Build -Step record
Write-Host "Recording $Seconds seconds of a start; this program is slower than the usual one..."
& $program run @Run --window --measure --seconds $Seconds | Out-Null
# Its exit status says how far the start got, which does not matter here; what counts is the record.
$parts = @(Get-ChildItem (Join-Path $Build 'Release') -Filter 'vitaemu!*.pgc')
if (-not $parts) { throw "the run left no record: try `"$program`" run with the same arguments to see why" }
$parts | Move-Item -Destination (Split-Path $record) -Force

Write-Host 'Building with the record...'
Invoke-Build -Step use
Write-Host "Done: $program"
