# Builds bin\d3d9.dll (32-bit) with llvm-mingw: https://github.com/mstorsjo/llvm-mingw/releases
#   .\build.ps1 -LlvmMingw C:\path\to\llvm-mingw-<version>-msvcrt-x86_64
param([string]$LlvmMingw = $env:LLVM_MINGW)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $LlvmMingw) { throw "Pass -LlvmMingw <llvm-mingw folder> or set the LLVM_MINGW environment variable." }
$cxx = Join-Path $LlvmMingw "bin\i686-w64-mingw32-clang++.exe"
if (-not (Test-Path $cxx)) { throw "Compiler not found: $cxx" }
$out = Join-Path $here "bin\d3d9.dll"
New-Item -ItemType Directory -Force (Split-Path $out) | Out-Null
& $cxx -O2 -std=c++17 -shared -static -s -fno-exceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter `
    -o $out (Join-Path $here "src\greenscreen.cpp") (Join-Path $here "src\proxy.cpp") (Join-Path $here "src\exports.def")
if ($LASTEXITCODE -ne 0) { throw "Build failed." }
"Built $out"
