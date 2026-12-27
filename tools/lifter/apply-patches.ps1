# SPDX-License-Identifier: GPL-3.0-or-later
# Apply this project's patches to the recompiler checkout (third_party/nxrecomp).
#
#   pwsh -File tools/lifter/apply-patches.ps1            # apply what is missing, idempotent
#   pwsh -File tools/lifter/apply-patches.ps1 -Check     # report only, exit 1 if something is missing
#
# Why patches and not a fork: third_party/nxrecomp is a git-ignored checkout of the upstream recompiler at the
# commit the build needs (e7a5a54, see docs/BUILD.md section 2). This project carries changes to it - the retail
# 3.0.1 instruction families, the xc3ns2 game profile, the local build setup - and before these files existed they
# lived only in that checkout and were shipped by repacking the release tarball. As patches they are reviewable,
# diffable and reproducible, and adding the next one is a normal pull request.
param(
    [string]$Nx = "",
    [switch]$Check
)
$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $Nx) { $Nx = Join-Path $repo "third_party/nxrecomp" }
if (-not (Test-Path -LiteralPath (Join-Path $Nx "recomp"))) {
    throw "no recompiler checkout at $Nx (see docs/BUILD.md section 2)"
}
$dir = Join-Path $PSScriptRoot "patches"
$missing = 0
$patches = @(Get-ChildItem -LiteralPath $dir -Filter "*.patch" | Sort-Object Name)
# A patch that can be reversed is already in the tree, and so are the ones before it: a later patch may change the same lines.
$presentCount = $patches.Count
while ($presentCount -gt 0) {
    & git -C $Nx apply --reverse --check --whitespace=nowarn $patches[$presentCount - 1].FullName 2>$null
    if ($LASTEXITCODE -eq 0) { break }
    $presentCount--
}
foreach ($p in $patches) {
    if ($patches.IndexOf($p) -lt $presentCount) {
        Write-Host ("  ok       " + $p.Name)
        continue
    }
    if ($Check) {
        Write-Host ("  MISSING  " + $p.Name) -ForegroundColor Yellow
        $missing++
        continue
    }
    & git -C $Nx apply --whitespace=nowarn $p.FullName
    if ($LASTEXITCODE -ne 0) { throw ("git apply failed for " + $p.Name) }
    Write-Host ("  applied  " + $p.Name)
}
if ($missing) { Write-Host ("$missing patch(es) missing"); exit 1 }
Write-Host "the recompiler tree matches this project's patch set"
