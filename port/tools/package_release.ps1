# Makes the player download: WWE-Crush-Hour-PC-<version>-Windows-x64.zip with one folder on top that holds the
# program and its DLLs (from -Build), the player files in port/release (README, start and install scripts,
# default settings) and recomplauncher.json (RecompLauncher's setup, port/docs/recomplauncher.md) next to the
# program. Entries use "/" (Compress-Archive in Windows PowerShell 5 writes "\", which other unzippers misread).
#   package_release.ps1 -Version 0.0.2-alpha [-Build <folder with WWECrushHour.exe>] [-Out <folder>]
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [string]$Build = "",
    [string]$Out = ""
)
$ErrorActionPreference = "Stop"
# PS2X_PORT_ROOT: the port's working tree; see ps2x_paths.py.
$root = if ($env:PS2X_PORT_ROOT) { $env:PS2X_PORT_ROOT } else { "D:\Xbox Games Ports\WWE Crush Hour" }
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
if (-not $Build) { $Build = "$root\Release\WWE Crush Hour PC" }
if (-not $Out) { $Out = "$root\Dist" }
if (-not (Test-Path "$Build\WWECrushHour.exe")) { throw "No WWECrushHour.exe in $Build" }

$name = "WWE Crush Hour PC $Version"
$stage = Join-Path $Out $name
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force $stage | Out-Null

Copy-Item "$Build\WWECrushHour.exe" $stage
Get-ChildItem "$Build\*.dll" | Copy-Item -Destination $stage
Copy-Item "$repo\port\release\*" $stage -Recurse
Copy-Item "$repo\recomplauncher.json" $stage

$zip = Join-Path $Out "WWE-Crush-Hour-PC-$Version-Windows-x64.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$archive = [System.IO.Compression.ZipFile]::Open($zip, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    Get-ChildItem $stage -Recurse -File | ForEach-Object {
        $entry = "$name/" + $_.FullName.Substring($stage.Length + 1).Replace('\', '/')
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $_.FullName, $entry,
            [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
    }
}
finally { $archive.Dispose() }
"$zip  ($([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"
