#Requires -RunAsAdministrator
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$SourceWim,
    [Parameter(Mandatory)][string]$ViostorInf,
    [Parameter(Mandatory)][string]$NewWim
)
$ErrorActionPreference = 'Stop'
$source = (Resolve-Path -LiteralPath $SourceWim).Path
$inf = (Resolve-Path -LiteralPath $ViostorInf).Path
if ([IO.Path]::GetFileName($inf) -ine 'viostor.inf') { throw 'Specify the Win11 amd64 viostor.inf.' }
$destination = [IO.Path]::GetFullPath($NewWim)
if (Test-Path -LiteralPath $destination) { throw "Output already exists: $destination" }
$dir = [IO.Path]::GetDirectoryName($destination)
$job = [IO.Directory]::CreateDirectory((Join-Path $dir ('service-' + [guid]::NewGuid()))).FullName
$mount = [IO.Directory]::CreateDirectory((Join-Path $job 'mount')).FullName
$copy = Join-Path $job 'serviced.wim'
$mounted = $false
function Run-Dism([string[]]$Arguments) {
    & dism.exe @Arguments
    if ($LASTEXITCODE -ne 0) { throw "DISM failed ($LASTEXITCODE): $($Arguments[0])" }
}
try {
    [IO.File]::Copy($source,$copy)
    Run-Dism @('/English','/Mount-Image',"/ImageFile:$copy",'/Index:1',"/MountDir:$mount",'/CheckIntegrity')
    $mounted = $true
    Run-Dism @('/English',"/Image:$mount",'/Add-Driver',"/Driver:$inf")
    $driver = Get-WindowsDriver -Path $mount -All | Where-Object {
        [IO.Path]::GetFileName($_.OriginalFileName) -ieq 'viostor.inf' -and $_.BootCritical
    }
    # DIRID 13 packages run directly from FileRepository. A second copy in
    # System32\drivers is not required; the installed package must own a SYS.
    $store = Join-Path $mount 'Windows\System32\DriverStore\FileRepository'
    $payload = Get-ChildItem -LiteralPath $store -Directory -Filter 'viostor.inf_*' |
        Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'viostor.sys') -PathType Leaf }
    if (-not $driver -or -not $payload) {
        throw 'The offline image did not report a boot-critical viostor driver.'
    }
    Run-Dism @('/English','/Unmount-Image',"/MountDir:$mount",'/Commit','/CheckIntegrity')
    $mounted = $false
    [IO.File]::Move($copy,$destination)
    Write-Output $destination
} finally {
    if ($mounted) { Run-Dism @('/English','/Unmount-Image',"/MountDir:$mount",'/Discard') }
    # Retain any failed image and DISM diagnostics for inspection.
    if (Test-Path -LiteralPath $destination) {
        [IO.Directory]::Delete($mount)
        [IO.Directory]::Delete($job)
    }
}
