# Builds build\ScriptLatencyFixLE.dll (32-bit x86 for Skyrim Legendary Edition 1.9.32.0, no CommonLib)
$ErrorActionPreference = 'Stop'
$build = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Force -Path $build | Out-Null

if (-not $env:VSINSTALLDIR) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $env:PATH = (Split-Path -Parent $vswhere) + ';' + $env:PATH
    $vs = & $vswhere -version '[17.0,18.0)' -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -latest -property installationPath
    cmd /c "`"$vs\Common7\Tools\VsDevCmd.bat`" -arch=x86 -host_arch=amd64 -no_logo && set" 2>$null | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2]) }
    }
}

# natives.tsv is the natives table's only source: each row becomes one line of build\Natives.inc.
$rows = Import-Csv (Join-Path $PSScriptRoot 'natives.tsv') -Delimiter "`t" | ForEach-Object {
    $script, $name = $_.native -split '\.', 2
    "    {`"$script`", `"$name`", $($_.kind), $($_.guard), $($_.test), $($_.pend), $($_.post)},"
}
[IO.File]::WriteAllLines((Join-Path $build 'Natives.inc'), [string[]]$rows)

$sources = (Get-ChildItem (Join-Path $PSScriptRoot 'src') -Filter *.cpp).FullName
Push-Location $build
try {
    & cl /nologo /O2 /MT /W3 /std:c++17 /EHsc /Zi /LD /DWIN32 /D_WINDOWS /I. $sources /Fe:ScriptLatencyFixLE.dll /link user32.lib gdi32.lib /DEBUG /PDBALTPATH:%_PDB% | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "cl failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}
