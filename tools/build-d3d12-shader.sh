#!/usr/bin/env bash
# Build an SDK compute shader's D3D12 bytecode header (cs_5_1) from its HLSL:
#   tools/build-d3d12-shader.sh NAME
#   thirdparty/rexglue-sdk/src/graphics/shaders/NAME.cs.hlsl
#   -> thirdparty/rexglue-sdk/src/graphics/shaders/bytecode/d3d12_5_1/NAME_cs.h (array NAME_cs)
#
# Uses Microsoft's fxc.exe with Microsoft's own d3dcompiler_47.dll under Wine (Wine's builtin
# d3dcompiler is vkd3d-shader: different, unoptimized output). With these flags the SDK's own
# resolve_downscale.cs.hlsl reproduces its shipped header byte for byte. Overridable: FXC,
# D3DCOMPILER, WINEPREFIX.
set -euo pipefail
NAME=${1:?usage: build-d3d12-shader.sh NAME (e.g. resolve_unscaled_copy)}
R=$(cd "$(dirname "$0")/.." && pwd)
S=$R/thirdparty/rexglue-sdk
FXC=${FXC:-/mnt/alpha/Dev/third-party/OptiScaler/OptiScaler/shaders/shader_tools/fxc.exe}
D3DCOMPILER=${D3DCOMPILER:-$HOME/.local/share/lutris/runtime/d3d_extras/v2/x64/d3dcompiler_47.dll}
export WINEPREFIX=${WINEPREFIX:-/mnt/alpha/Storage/Prefixes/ao2dc-build}
export WINEDEBUG=-all WINEDLLOVERRIDES="d3dcompiler_47=n"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/build-d3d12-shader.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
cp "$FXC" "$tmp/fxc.exe"
cp "$D3DCOMPILER" "$tmp/d3dcompiler_47.dll"
cp "$S/src/graphics/shaders/$NAME.cs.hlsl" "$tmp/src.hlsl"
cd "$tmp"
quiet() { grep -v -e MESA -e 'pci id' || true; }
wine fxc.exe /nologo /T cs_5_1 /E main /all_resources_bound /Qstrip_reflect /Qstrip_debug \
  /Qstrip_priv /Fo out.cso src.hlsl 2>&1 | quiet
[ -s out.cso ] || { echo "compile failed" >&2; exit 1; }
wine fxc.exe /nologo /dumpbin /Fh out_raw.h /Vn "${NAME}_cs" out.cso 2>&1 | quiet
tr -d '\r' < out_raw.h | sed 's/[ \t]*$//' > out.h
clang-format --style=file:"$S/.clang-format" -i out.h
cp out.h "$S/src/graphics/shaders/bytecode/d3d12_5_1/${NAME}_cs.h"
echo "${NAME}_cs.h: $(stat -c %s out.cso) bytes of DXBC"
