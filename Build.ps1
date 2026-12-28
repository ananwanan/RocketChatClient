[CmdletBinding()]
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',
    [switch]$Installer,
    [string]$MSBuildPath,
    [string]$IsccPath,
    [string]$Toolset = 'v143'
)
$ErrorActionPreference = 'Stop'
if ($Installer -and $Configuration -ne 'Release') {
    throw 'The installer requires -Configuration Release.'
}
if (-not $MSBuildPath) {
    $tool = Get-Command 'MSBuild.exe' -ErrorAction SilentlyContinue
    if ($tool) { $MSBuildPath = $tool.Source }
    else {
        $locator = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (Test-Path -LiteralPath $locator) {
            $MSBuildPath = & $locator -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' |
                Select-Object -First 1
        }
    }
}
if (-not $MSBuildPath) { throw 'MSBuild.exe is missing. Use Developer PowerShell or pass -MSBuildPath.' }
$project = Join-Path $PSScriptRoot 'src\RocketChatClient\RocketChatClient.vcxproj'
$binaryDir = Join-Path $PSScriptRoot "build\x64\$Configuration"
$buildPaths = @()
if ($Installer) {
    # Rebuild also cleans outputs listed in the intermediate directory's tracking logs.
    $binaryDir = Join-Path $PSScriptRoot "build\package\x64\$Configuration"
    $objDir = Join-Path $PSScriptRoot "build\package\obj\x64\$Configuration"
    $buildPaths = @("/p:OutDir=$binaryDir/", "/p:IntDir=$objDir/")
}
& $MSBuildPath $project /m /t:Rebuild @buildPaths "/p:Configuration=$Configuration" /p:Platform=x64 "/p:PlatformToolset=$Toolset"
if ($LASTEXITCODE -ne 0) { throw "MSBuild exit code $LASTEXITCODE" }
Write-Output (Join-Path $binaryDir 'RocketChatClient.exe')
if ($Installer) {
    if (-not $IsccPath) {
        $tool = Get-Command 'ISCC.exe' -ErrorAction SilentlyContinue
        if ($tool) { $IsccPath = $tool.Source }
        else {
            foreach ($version in 7, 6) {
                $key = "Software\Microsoft\Windows\CurrentVersion\Uninstall\Inno Setup $version" + '_is1'
                $folders = @(
                    foreach ($hive in 'HKLM:', 'HKCU:') {
                        Get-ItemPropertyValue -LiteralPath "$hive\$key" -Name InstallLocation -ErrorAction SilentlyContinue
                    }
                    foreach ($root in @($env:ProgramFiles, ${env:ProgramFiles(x86)}, "$env:LOCALAPPDATA\Programs")) {
                        Join-Path $root "Inno Setup $version"
                    }
                )
                foreach ($folder in $folders) {
                    if (!$folder) { continue }
                    $file = Join-Path $folder 'ISCC.exe'
                    if (Test-Path -LiteralPath $file -PathType Leaf) { $IsccPath = $file; break }
                }
                if ($IsccPath) { break }
            }
        }
    }
    if (-not $IsccPath) { throw 'Install Inno Setup 6.3+ or pass -IsccPath.' }
    & $IsccPath "/DBinaryDir=$binaryDir" (Join-Path $PSScriptRoot 'installer\RocketChatClient.iss')
    if ($LASTEXITCODE -ne 0) { throw "ISCC exit code $LASTEXITCODE" }
    Write-Output (Join-Path $PSScriptRoot 'build\installer\RocketChatClient-2.0.0-x64.exe')
}
