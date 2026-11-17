[CmdletBinding()]
param(
    [string]$Output = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'MenuEditor\Q2PRO-X Weapon Menu Names.exe'),
    [switch]$SelfTest
)

$ErrorActionPreference = 'Stop'
$compiler = 'C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (-not (Test-Path -LiteralPath $compiler)) {
    $compiler = 'C:\Windows\Microsoft.NET\Framework\v4.0.30319\csc.exe'
}
if (-not (Test-Path -LiteralPath $compiler)) {
    throw 'C# compiler from .NET Framework was not found.'
}

$sources = @(
    (Join-Path $PSScriptRoot 'WeaponMenuRenamer.cs'),
    (Join-Path $PSScriptRoot 'RussianMorphology.cs')
)
$parent = Split-Path -Parent $Output
if ($parent) {
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
}

$define = if ($SelfTest) { '/define:SELF_TEST' } else { $null }
$target = if ($SelfTest) { 'exe' } else { 'winexe' }
& $compiler /nologo "/target:$target" /platform:x64 /optimize+ /warn:4 $define `
    /reference:System.dll /reference:System.Core.dll `
    /reference:System.Drawing.dll /reference:System.Windows.Forms.dll `
    "/out:$Output" $sources
if ($LASTEXITCODE -ne 0) {
    throw "Compilation failed with exit code $LASTEXITCODE"
}

Write-Output "Built: $Output"
Write-Output ("SHA256: " + (Get-FileHash -Algorithm SHA256 -LiteralPath $Output).Hash)
