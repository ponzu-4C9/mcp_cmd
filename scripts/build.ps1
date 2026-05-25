$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root "build"
New-Item -ItemType Directory -Force -Path $build | Out-Null

$cxx = if ($env:CXX) { $env:CXX } else { "g++" }
$common = @(
    "-std=c++17",
    "-D_WIN32_WINNT=0x0A00",
    "-DNOMINMAX",
    "-Wall",
    "-Wextra",
    "-O2"
)

function Invoke-Compile {
    param(
        [string] $Source,
        [string] $Output
    )

    & $cxx @common $Source "-o" $Output "-ladvapi32"
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed: $Source"
    }
}

Invoke-Compile `
    -Source (Join-Path $root "src\terminal_app.cpp") `
    -Output (Join-Path $build "my_cmd_terminal.exe")

Invoke-Compile `
    -Source (Join-Path $root "src\mcp_server.cpp") `
    -Output (Join-Path $build "my_cmd_mcp.exe")

Write-Host "Built:"
Write-Host "  $(Join-Path $build 'my_cmd_terminal.exe')"
Write-Host "  $(Join-Path $build 'my_cmd_mcp.exe')"
