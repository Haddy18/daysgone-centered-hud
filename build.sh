#!/usr/bin/env bash
# Builds package/version.dll with the Visual Studio 2022 Build Tools.
set -euo pipefail
cd -- "$(dirname -- "$0")"

VCVARS="${VCVARS:-/c/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Auxiliary/Build/vcvars64.bat}"
if [ ! -f "$VCVARS" ]; then
  echo "vcvars64.bat not found at $VCVARS; set VCVARS to its path" >&2
  exit 1
fi

mkdir -p package
BAT="$(mktemp --suffix=.bat)"
trap 'rm -f "$BAT"' EXIT
{
  echo '@echo off'
  echo "call \"$(cygpath -w "$VCVARS")\" >nul || exit /b 1"
  echo 'cl /nologo /std:c++20 /EHsc /O2 /MT /W3 /LD src\ue.cpp src\log.cpp src\main.cpp /Fe:package\version.dll /link /DEF:src\version.def user32.lib'
} > "$BAT"

cmd.exe //c "$(cygpath -w "$BAT")"

if [ ! -f package/version.dll ]; then
  echo "build failed: package/version.dll missing" >&2
  exit 1
fi
ls -l package/version.dll
