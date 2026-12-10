# Recreate the Windows junctions used by the vendored Boost superproject.
# These are not tracked by git (see .gitignore); run this after cloning on Windows.
$boostRoot = Join-Path $PSScriptRoot "..\dependencies\boost"
$headerTree = Join-Path $boostRoot "boost"

# make -I <boost>/include resolve the header tree
$link = Join-Path $headerTree "include"
if (-not (Test-Path $link)) {
    New-Item -ItemType Junction -Path $link -Target $headerTree | Out-Null
}

# per-library include/boost junctions expected by Boost:: CMake targets
Get-ChildItem (Join-Path $boostRoot "libs") -Directory | ForEach-Object {
    $inc = Join-Path $_.FullName "include\boost"
    if ((Test-Path (Join-Path $_.FullName "include")) -and -not (Test-Path $inc)) {
        New-Item -ItemType Junction -Path $inc -Target $headerTree | Out-Null
    }
}
