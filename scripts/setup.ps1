# Fetches what the build needs besides Visual Studio and MSYS2, into deps\:
#   WDK headers (d3d10umddi.h ...) and the matching SDK headers, 10.0.26100,
#   from nuget.org at pinned versions, checked against SHA-256.
# Also makes sure MSYS2 has make and diffutils (FFmpeg's configure needs them).
# Usage: .\scripts\setup.ps1 [-Msys C:\msys64]
param([string]$Msys = 'C:\msys64')
$ErrorActionPreference = 'Stop'
$deps = Join-Path (Split-Path $PSScriptRoot -Parent) 'deps'
$dl = Join-Path $deps 'download'
New-Item -ItemType Directory -Force $dl | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem

$packages = @(
    @{ Id = 'Microsoft.Windows.WDK.x64'; Version = '10.0.26100.6584'; Sha256 = 'C393D03DFB640B5C92F546B32F6770EF68CD3AAF691956E7D66D8E2C28A1B55E'
       Dir = 'wdk'; Parts = @('um', 'shared', 'km') },
    @{ Id = 'Microsoft.Windows.SDK.CPP'; Version = '10.0.26100.6584'; Sha256 = '5D31B38205BDD9AC761B4CB39FBBC6B7209B01C11194324AFC674D7D119483A0'
       Dir = 'sdk'; Parts = @('um', 'shared') }
)
foreach ($p in $packages) {
    $dest = Join-Path $deps $p.Dir
    if (Test-Path "$dest\$($p.Version).ok") { Write-Host "$($p.Id) $($p.Version): present"; continue }
    $file = Join-Path $dl "$($p.Id).$($p.Version).nupkg"
    if (-not (Test-Path $file) -or (Get-FileHash $file).Hash -ne $p.Sha256) {
        Write-Host "downloading $($p.Id) $($p.Version) from nuget.org"
        $ProgressPreference = 'SilentlyContinue'
        Invoke-WebRequest -UseBasicParsing "https://www.nuget.org/api/v2/package/$($p.Id)/$($p.Version)" -OutFile $file
    }
    $hash = (Get-FileHash $file).Hash
    if ($hash -ne $p.Sha256) { throw "$file has SHA-256 $hash, expected $($p.Sha256)" }
    # Headers only: c/Include/<version>/<part>/... -> deps\<dir>\<part>\...
    if (Test-Path $dest) { Remove-Item -Recurse -Force $dest }
    $zip = [IO.Compression.ZipFile]::OpenRead($file)
    try {
        $n = 0
        foreach ($e in $zip.Entries) {
            foreach ($part in $p.Parts) {
                $prefix = "c/Include/10.0.26100.0/$part/"
                if ($e.FullName.StartsWith($prefix) -and $e.Name) {
                    $target = Join-Path $dest ($part + '\' + $e.FullName.Substring($prefix.Length).Replace('/', '\'))
                    New-Item -ItemType Directory -Force (Split-Path $target) | Out-Null
                    [IO.Compression.ZipFileExtensions]::ExtractToFile($e, $target, $true)
                    $n++
                }
            }
        }
    } finally { $zip.Dispose() }
    Set-Content "$dest\$($p.Version).ok" $p.Sha256
    Write-Host "$($p.Id) $($p.Version): $n headers -> $dest"
}

$bash = Join-Path $Msys 'usr\bin\bash.exe'
if (-not (Test-Path $bash)) { throw "MSYS2 not found at $Msys (install it from https://www.msys2.org, or pass -Msys)" }
$env:MSYSTEM = 'MSYS'
# No double quotes in the command: Windows PowerShell mangles them when calling native programs.
& $bash -lc 'command -v make >/dev/null && command -v cmp >/dev/null || pacman -S --noconfirm --needed make diffutils; make --version | head -1; cmp --version | head -1'
if ($LASTEXITCODE -ne 0) { throw 'MSYS2 setup failed' }
Write-Host 'setup ok'
