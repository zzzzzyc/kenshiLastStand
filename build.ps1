param(
    [string]$EnvironmentScript = "C:\Users\zzzzz\Documents\Codex\2026-10-26\hua-3\work\toolchain\env-v100.ps1",
    [string]$WorkRoot = "C:\Users\zzzzz\Documents\Codex\2026-10-26\hua-3\work"
)

$ErrorActionPreference = 'Stop'
. $EnvironmentScript

$KenshiLibInclude = Join-Path $WorkRoot 'deps\KenshiLib\Include'
$BoostInclude     = Join-Path $WorkRoot 'deps\boost_1_60_0'
$MyGuiLibDir      = Join-Path $WorkRoot 'KenshiLib\Libraries\mygui'
$KenshiLibDir     = Join-Path $WorkRoot 'deps\KenshiLib\Libraries'
$BoostLibDir      = Join-Path $WorkRoot 'deps\boost_1_60_0\stage\lib'

$BuildDir = Join-Path $PSScriptRoot 'build'
$OutDll   = Join-Path $PSScriptRoot 'mod\LastStand\LastStand.dll'
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $OutDll) | Out-Null

Push-Location $BuildDir
try {
    & $env:CXX /nologo /LD /EHsc /O2 /Ob0 /GL /MD /W3 /DNDEBUG /DUNICODE /D_UNICODE `
        "/I$KenshiLibInclude" `
        "/I$BoostInclude" `
        "$PSScriptRoot\src\LastStand.cpp" `
        "$PSScriptRoot\src\LastStandAudio.cpp" `
        "$PSScriptRoot\src\LastStandOverlay.cpp" `
        /link /LTCG /OPT:REF /OPT:ICF `
        "/LIBPATH:$MyGuiLibDir" `
        "/LIBPATH:$KenshiLibDir" `
        "/LIBPATH:$BoostLibDir" `
        KenshiLib.lib MyGUIEngine_x64.lib user32.lib ole32.lib winmm.lib gdiplus.lib `
        "/OUT:$OutDll"
    if ($LASTEXITCODE -ne 0) {
        throw "LastStand build failed with exit code $LASTEXITCODE"
    }
} finally {
    Pop-Location
}

Write-Output "BUILD SUCCEEDED: $OutDll"
