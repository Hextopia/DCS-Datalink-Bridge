param(
    [string]$SavedGamesPath = (Join-Path $env:USERPROFILE "Saved Games\DCS"),
    [switch]$DryRun
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$dllCandidates = @(
    (Join-Path $repoRoot "build\Release\DatalinkBridge.dll"),
    (Join-Path $repoRoot "build\DatalinkBridge.dll")
)

$dllSource = $null
foreach ($candidate in $dllCandidates) {
    if (Test-Path -LiteralPath $candidate -PathType Leaf) {
        $dllSource = $candidate
        break
    }
}

if (-not $dllSource) {
    Write-Error ("DatalinkBridge.dll not found. Checked:`n  - {0}`n  - {1}" -f $dllCandidates[0], $dllCandidates[1])
    exit 1
}

$hookSource = Join-Path $repoRoot "Scripts\Hooks\DatalinkBridge-hook.lua"
if (-not (Test-Path -LiteralPath $hookSource -PathType Leaf)) {
    Write-Error ("Hook script not found: {0}" -f $hookSource)
    exit 1
}

$dllDest = Join-Path $SavedGamesPath "Mods\tech\DCS_Datalink_Bridge\bin\DatalinkBridge.dll"
$hookDest = Join-Path $SavedGamesPath "Scripts\Hooks\DatalinkBridge-hook.lua"

if ($DryRun) {
    Write-Host "[DryRun] DLL source:  $dllSource"
    Write-Host "[DryRun] DLL dest:    $dllDest"
    Write-Host "[DryRun] Hook source: $hookSource"
    Write-Host "[DryRun] Hook dest:   $hookDest"
    Write-Host "[DryRun] No files copied."
    exit 0
}

$dllDir = Split-Path -Parent $dllDest
$hookDir = Split-Path -Parent $hookDest

New-Item -ItemType Directory -Path $dllDir -Force | Out-Null
New-Item -ItemType Directory -Path $hookDir -Force | Out-Null

Copy-Item -LiteralPath $dllSource -Destination $dllDest -Force
Copy-Item -LiteralPath $hookSource -Destination $hookDest -Force

Write-Host "[Installed] $dllSource -> $dllDest"
Write-Host "[Installed] $hookSource -> $hookDest"
exit 0
