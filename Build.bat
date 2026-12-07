@echo off
setlocal
set "RAW_MOD_ROOT=%~dp0"
for %%I in ("%RAW_MOD_ROOT%.") do set "MOD_ROOT=%%~fI"
for %%I in ("%MOD_ROOT%\..\_toolchain") do set "TOOLCHAIN_ROOT=%%~fI"
for /f "usebackq delims=" %%I in (`powershell -NoLogo -NoProfile -Command "$fn = { param([string]$p) for ($i = 0; $i -lt 8; $i++) { $cur = Get-Item -LiteralPath $p -ErrorAction SilentlyContinue; $moved = $false; while ($cur) { if (($cur.Attributes -band [IO.FileAttributes]::ReparsePoint) -and $cur.Target) { $t = @($cur.Target)[0]; $rel = $p.Substring($cur.FullName.Length).TrimStart('\'); $p = if ($rel) { Join-Path $t $rel } else { $t }; $moved = $true; break }; $cur = $cur.Parent }; if (-not $moved) { break } }; $p }; $m = & $fn $env:MOD_ROOT; $t = & $fn $env:TOOLCHAIN_ROOT; Write-Output ($m + '|' + $t)"`) do (
    for /f "tokens=1,2 delims=|" %%A in ("%%I") do (
        set "MOD_ROOT=%%A"
        set "TOOLCHAIN_ROOT=%%B"
    )
)
set "TMP=%TOOLCHAIN_ROOT%\cache\tmp"
set "TEMP=%TMP%"
if not exist "%TMP%" mkdir "%TMP%"
call "%TOOLCHAIN_ROOT%\Build-SKSE-Mod.cmd" "%MOD_ROOT%" %*
exit /b %ERRORLEVEL%
