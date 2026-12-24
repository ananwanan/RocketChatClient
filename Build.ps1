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
& $MSBuildPath $project /m /t:Rebuild "/p:Configuration=$Configuration" /p:Platform=x64 "/p:PlatformToolset=$Toolset"
if ($LASTEXITCODE -ne 0) { throw "MSBuild exit code $LASTEXITCODE" }
Write-Output (Join-Path $PSScriptRoot "build\x64\$Configuration\RocketChatClient.exe")
if ($Installer) {
    if (-not $IsccPath) {
        $tool = Get-Command 'ISCC.exe' -ErrorAction SilentlyContinue
        if ($tool) { $IsccPath = $tool.Source }
        else {
            foreach ($folder in @(${env:ProgramFiles(x86)}, $env:ProgramFiles, "$env:LOCALAPPDATA\Programs")) {
                $file = Join-Path $folder 'Inno Setup 6\ISCC.exe'
                if (Test-Path -LiteralPath $file) { $IsccPath = $file; break }
            }
        }
    }
    if (-not $IsccPath) { throw 'Install Inno Setup 6.3+ or pass -IsccPath.' }
    & $IsccPath (Join-Path $PSScriptRoot 'installer\RocketChatClient.iss')
    if ($LASTEXITCODE -ne 0) { throw "ISCC exit code $LASTEXITCODE" }
    Write-Output (Join-Path $PSScriptRoot 'build\installer\RocketChatClient-2.0.0-x64.exe')
}
