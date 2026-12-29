param(
    [string]$SavedGamesPath = "",
    [switch]$DryRun
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

if (-not $SavedGamesPath) {
    $sgRoot = Join-Path $env:USERPROFILE "Saved Games"
    $SavedGamesPath = @("DCS.openbeta", "DCS", "DCS.dcs_serverrelease") |
        ForEach-Object { Join-Path $sgRoot $_ } |
        Where-Object { Test-Path -LiteralPath $_ -PathType Container } |
        Select-Object -First 1
    if (-not $SavedGamesPath) { $SavedGamesPath = Join-Path $sgRoot "DCS" }
}

$scriptDir = $PSScriptRoot
$parentDir = Split-Path -Parent $scriptDir
$repoRoot = if ($parentDir) { $parentDir } else { $scriptDir }

function Resolve-Artifact([string]$Label, [string[]]$Candidates) {
    $hit = $Candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    if (-not $hit) {
        Write-Error ("$Label not found. Checked:`n  - " + ($Candidates -join "`n  - "))
        exit 1
    }
    return $hit
}

$pairs = @(
    @{
        Label = "DatalinkBridge.dll"
        Src = Resolve-Artifact "DatalinkBridge.dll" @(
            (Join-Path $scriptDir "Mods\tech\DCS_Datalink_Bridge\bin\DatalinkBridge.dll"),
            (Join-Path $repoRoot "build\Release\DatalinkBridge.dll"),
            (Join-Path $repoRoot "build\DatalinkBridge.dll")
        )
        Dst = Join-Path $SavedGamesPath "Mods\tech\DCS_Datalink_Bridge\bin\DatalinkBridge.dll"
    },
    @{
        Label = "DatalinkBridge-hook.lua"
        Src = Resolve-Artifact "DatalinkBridge-hook.lua" @(
            (Join-Path $scriptDir "Scripts\Hooks\DatalinkBridge-hook.lua"),
            (Join-Path $repoRoot "Scripts\Hooks\DatalinkBridge-hook.lua")
        )
        Dst = Join-Path $SavedGamesPath "Scripts\Hooks\DatalinkBridge-hook.lua"
    }
)

if ($DryRun) {
    Write-Host "[DryRun] Target: $SavedGamesPath"
    foreach ($p in $pairs) { Write-Host "[DryRun] $($p.Label): $($p.Src) -> $($p.Dst)" }
    Write-Host "[DryRun] No files copied."
    exit 0
}
foreach ($p in $pairs) {
    New-Item -ItemType Directory -Path (Split-Path -Parent $p.Dst) -Force | Out-Null
    Copy-Item -LiteralPath $p.Src -Destination $p.Dst -Force
    Write-Host "[Installed] $($p.Src) -> $($p.Dst)"
}
exit 0
