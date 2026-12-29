[CmdletBinding()]
param([Parameter(Mandatory=$true)][string]$Out)
$ErrorActionPreference = 'Stop'
if (Test-Path -LiteralPath $Out) { throw 'Pass a fresh test directory' }
$null = New-Item -ItemType Directory -Path $Out
$csc = Join-Path $env:SystemRoot 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$test = Join-Path $Out 'check.exe'
$src = @('Feed.cs', 'Install.cs', 'Program.cs', 'Check.cs') | ForEach-Object { Join-Path $PSScriptRoot $_ }
& $csc /nologo /target:exe /main:Q2ProX.Update.Check /reference:System.Windows.Forms.dll /reference:System.Drawing.dll /codepage:65001 "/out:$test" /reference:System.IO.Compression.dll /reference:System.IO.Compression.FileSystem.dll /reference:System.Web.Extensions.dll $src
if ($LASTEXITCODE -ne 0) { throw 'Could not compile updater check' }
& $test (Join-Path $Out 'fixture')
if ($LASTEXITCODE -ne 0) { throw 'Updater check failed' }
