Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

$toolchainRoot = [IO.Path]::GetFullPath($env:SKSE_TOOLCHAIN_ROOT)
$neutralTmp = Join-Path $toolchainRoot 'cache\tmp'
New-Item -ItemType Directory -Path $neutralTmp -Force | Out-Null

$userProfile = [Environment]::GetFolderPath('UserProfile')
if (![string]::IsNullOrWhiteSpace($userProfile)) {
    $profilePrefix = $userProfile.TrimEnd('\', '/')
    if (![string]::IsNullOrWhiteSpace($env:TMP) -and $env:TMP.StartsWith($profilePrefix, [StringComparison]::OrdinalIgnoreCase)) {
        Write-Warning "TMP still resolves under UserProfile ($env:TMP); run Build.bat so link.exe writes full-PDB temp files into $neutralTmp."
    }
}
