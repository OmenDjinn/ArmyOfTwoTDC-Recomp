#!/usr/bin/env bash
# Run the cross-built Windows game under Proton (umu-run), from the build folder so logs\ lands there.
#   tools/run-proton.sh [game args...]
# Env overrides: PROTONPATH, WINEPREFIX, AO2DC_BUILD (build dir).
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
build=${AO2DC_BUILD:-$root/out/build/xwin-release}
export PROTONPATH=${PROTONPATH:-/mnt/alpha/Protons/proton-wineland-11.0-20261106-x86_64_v3}
export WINEPREFIX=${WINEPREFIX:-"/mnt/alpha/Storage/Prefixes/Army of Two TDC"}
export GAMEID=${GAMEID:-umu-ao2dc}
export STORE=${STORE:-none}
mkdir -p "$WINEPREFIX"
cd "$build"
exec umu-run "./ArmyOfTwoTDC X360 Recomp.exe" "$@"
