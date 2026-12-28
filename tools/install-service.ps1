# SPDX-License-Identifier: GPL-3.0-or-later
#Requires -Version 5.1
#Requires -RunAsAdministrator
<#
.SYNOPSIS
Install or update the local openSearch indexer from a trusted build.
.DESCRIPTION
Use 64-bit Windows PowerShell 5.1. Verify the script and supply the SHA-256
of the intended binary from a trusted source. An update keeps the index.
Uninstall removes the service registration and executable, retaining the
protected store and ownership marker for a subsequent installation.
#>
[CmdletBinding(DefaultParameterSetName = 'Install')]
param(
    [Parameter(Mandatory = $true, ParameterSetName = 'Install')]
    [string]$Binary,
    [Parameter(Mandatory = $true, ParameterSetName = 'Install')]
    [ValidatePattern('\A[0-9a-fA-F]{64}\z')]
    [string]$Sha256,
    [Parameter(ParameterSetName = 'Install')]
    [switch]$Update,
    [Parameter(Mandatory = $true, ParameterSetName = 'Remove')]
    [switch]$Uninstall
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ($PSVersionTable.PSEdition -ne 'Desktop' -or ![Environment]::Is64BitProcess) {
    throw 'Run this script with 64-bit Windows PowerShell 5.1 (powershell.exe).'
}
if ($PSCmdlet.ParameterSetName -eq 'Remove' -and !$Uninstall) { throw 'Specify -Uninstall.' }

$serviceName = 'OpenSearchIndexer'
$displayName = 'openSearch Indexer'
$programs = [Environment]::GetFolderPath([Environment+SpecialFolder]::ProgramFiles)
if ($programs -notmatch '^[A-Za-z]:\\' -or [IO.DriveInfo]::new($programs).DriveType -ne 'Fixed') {
    throw 'A local Program Files directory is required.'
}
$homeDir = [IO.Path]::Combine($programs, 'openSearch-Indexer')
$image = [IO.Path]::Combine($homeDir, 'opensearch-service.exe')
$store = [IO.Path]::Combine($homeDir, 'store')
$marker = [IO.Path]::Combine($homeDir, 'openSearch-Indexer.install')
$command = '"' + $image + '" --service'
$owners = @('S-1-5-18', 'S-1-5-32-544') # LocalSystem, BUILTIN\Administrators
$trusted = $owners + 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464' # TrustedInstaller
$privateDir = [Security.AccessControl.DirectorySecurity]::new()
$privateDir.SetSecurityDescriptorSddlForm('O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)')
$privateFile = [Security.AccessControl.FileSecurity]::new()
$privateFile.SetSecurityDescriptorSddlForm('O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)')

function Test-IndexerPath([string]$Path, [bool]$Directory) {
    try { $attrs = [IO.File]::GetAttributes($Path) }
    catch [IO.FileNotFoundException] { return $false }
    catch [IO.DirectoryNotFoundException] { return $false }
    if (($attrs -band [IO.FileAttributes]::ReparsePoint) -or
        [bool]($attrs -band [IO.FileAttributes]::Directory) -ne $Directory) {
        throw "Unexpected file type or reparse point at $Path"
    }
    return $true
}

function Assert-IndexerAncestors([string]$Path, [bool]$Protected) {
    $part = [IO.DirectoryInfo]::new($Path)
    while ($null -ne $part) {
        if (!(Test-IndexerPath $part.FullName $true)) { throw "Directory missing at $part" }
        if ($Protected) {
            $acl = $part.GetAccessControl()
            if ($acl.GetOwner([Security.Principal.SecurityIdentifier]).Value -notin $trusted) {
                throw "Untrusted directory owner at $part"
            }
            # Include DELETE, DELETE_CHILD, WRITE_DAC, WRITE_OWNER, write attributes,
            # GENERIC_WRITE and GENERIC_ALL. The drive root may allow new folders.
            $dangerous = 0x500D0140
            if ($part.FullName -eq $programs) { $dangerous = $dangerous -bor 0x16 }
            foreach ($rule in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
                if ($rule.AccessControlType -eq 'Allow' -and
                    !($rule.PropagationFlags -band [Security.AccessControl.PropagationFlags]::InheritOnly) -and
                    $rule.IdentityReference.Value -notin $trusted -and
                    ([long]$rule.FileSystemRights -band $dangerous)) {
                    throw "Untrusted write or replacement permission at $part"
                }
            }
        }
        $part = $part.Parent
    }
}

function Assert-IndexerPrivate([string]$Path, [bool]$Directory) {
    if (!(Test-IndexerPath $Path $Directory)) { throw "Missing installed object at $Path" }
    if ($Directory) { $acl = [IO.Directory]::GetAccessControl($Path) }
    else { $acl = [IO.File]::GetAccessControl($Path) }
    if ($acl.GetOwner([Security.Principal.SecurityIdentifier]).Value -notin $owners -or
        ($Directory -and !$acl.AreAccessRulesProtected)) {
        throw "Unexpected owner or inheritance at $Path"
    }
    $grants = @{}
    foreach ($rule in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        $sid = $rule.IdentityReference.Value
        if ($sid -notin $owners -or $rule.AccessControlType -ne 'Allow' -or
            $rule.PropagationFlags -ne 'None' -or
            $rule.FileSystemRights -ne [Security.AccessControl.FileSystemRights]::FullControl -or
            ($Directory -and [int]$rule.InheritanceFlags -ne 3)) {
            throw "Unexpected access rule at $Path"
        }
        $grants[$sid] = $true
    }
    if ($grants.Count -ne 2) { throw "Missing SYSTEM or Administrators access at $Path" }
}

function New-IndexerFile([string]$Path) {
    return [IO.FileStream]::new($Path, [IO.FileMode]::CreateNew,
        [Security.AccessControl.FileSystemRights]::FullControl, [IO.FileShare]::None,
        65536, [IO.FileOptions]::None, $privateFile)
}

function Get-IndexerRegistration {
    $entry = Get-CimInstance -ClassName Win32_Service -Filter "Name='$serviceName'"
    if ($null -ne $entry -and ($entry.PathName -ne $command -or
        $entry.DisplayName -ne $displayName -or $entry.StartName -notin @('LocalSystem','NT AUTHORITY\SYSTEM') -or
        $entry.ServiceType -ne 'Own Process' -or $entry.StartMode -ne 'Auto')) {
        throw "Conflicting $serviceName registration. No changes will be made to that service."
    }
    return $entry
}

function Set-IndexerRunning([bool]$Running) {
    if ($null -eq (Get-IndexerRegistration)) { throw 'Service registration missing.' }
    $controller = [System.ServiceProcess.ServiceController]::new($serviceName)
    $timeout = [TimeSpan]::FromSeconds(90)
    try {
        # A failed startup can transition straight from StartPending to Stopped.
        $deadline = [DateTime]::UtcNow + $timeout
        while ($controller.Status -in @('StartPending', 'StopPending')) {
            if ([DateTime]::UtcNow -ge $deadline) { throw 'SCM transition timed out.' }
            Start-Sleep -Milliseconds 200
            $controller.Refresh()
        }
        if ($Running) {
            if ($controller.Status -ne 'Running') { $controller.Start() }
            $controller.WaitForStatus('Running', $timeout)
        } else {
            if ($controller.Status -ne 'Stopped') { $controller.Stop() }
            $controller.WaitForStatus('Stopped', $timeout)
        }
    } finally { $controller.Dispose() }
}

function Remove-IndexerRegistration {
    Set-IndexerRunning $false
    $sc = [IO.Path]::Combine([Environment]::SystemDirectory, 'sc.exe')
    $output = & $sc delete $serviceName
    if ($LASTEXITCODE -ne 0) { throw "SCM removal failed ($LASTEXITCODE) $output" }
    for ($attempt = 0; $attempt -lt 40; $attempt++) {
        if ($null -eq (Get-IndexerRegistration)) { return }
        Start-Sleep -Milliseconds 250
    }
    throw 'Deletion pending. Close any service management windows and retry.'
}

function Assert-IndexerHash([string]$Path) {
    Assert-IndexerPrivate $Path $false
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Sha256) {
        throw "SHA-256 verification failed for $Path"
    }
}

Assert-IndexerAncestors $programs $true
$existing = Get-IndexerRegistration
if ($null -ne $existing -and !$Update -and !$Uninstall) { throw 'Already installed. Use -Update.' }
if ($Update -and $null -eq $existing) { throw 'Service not installed. Omit -Update to install.' }
if (!$Uninstall) {
    if ($Binary -notmatch '^[A-Za-z]:\\[^:]+$' -or [IO.Path]::GetFileName($Binary) -ne 'opensearch-service.exe') {
        throw 'Supply the absolute path to opensearch-service.exe.'
    }
    $Binary = [IO.Path]::GetFullPath($Binary)
    Assert-IndexerAncestors ([IO.Path]::GetDirectoryName($Binary)) $false
    if (!(Test-IndexerPath $Binary $false)) { throw 'Build the Windows service first.' }
}

$fresh = !(Test-IndexerPath $homeDir $true)
$stamp = [Text.Encoding]::ASCII.GetBytes('openSearch-Indexer managed installation v1')
if ($fresh) {
    if ($null -ne $existing) { throw 'Registration exists without a managed installation directory.' }
    if ($Uninstall) { Write-Output 'OpenSearchIndexer is not installed.'; return }
    # Publish the directory only after its ownership marker is durable.
    $initial = [IO.Path]::Combine($programs, 'openSearch-Indexer-' + [Guid]::NewGuid().ToString('N'))
    $initialMarker = [IO.Path]::Combine($initial, [IO.Path]::GetFileName($marker))
    [void][IO.Directory]::CreateDirectory($initial, $privateDir)
    Assert-IndexerPrivate $initial $true
    try {
        $writer = New-IndexerFile $initialMarker
        try {
            $writer.Write($stamp, 0, $stamp.Length)
            $writer.Flush($true)
        } finally { $writer.Dispose() }
        [IO.Directory]::Move($initial, $homeDir)
    } catch {
        [IO.File]::Delete($initialMarker)
        [IO.Directory]::Delete($initial, $false)
        throw
    }
}
Assert-IndexerPrivate $homeDir $true
Assert-IndexerPrivate $marker $false
$lock = [IO.File]::Open($marker, 'Open', 'Read', 'None')
$stage = [IO.Path]::Combine($homeDir, [IO.Path]::GetRandomFileName())
$backup = [IO.Path]::Combine($homeDir, [IO.Path]::GetRandomFileName())
$staged = $false
try {
    $bytes = [byte[]]::new($stamp.Length)
    if ($lock.Length -ne $stamp.Length -or $lock.Read($bytes, 0, $bytes.Length) -ne $stamp.Length -or
        [Convert]::ToBase64String($bytes) -cne [Convert]::ToBase64String($stamp)) {
        throw 'Not a managed openSearch installation.'
    }
    $entry = Get-IndexerRegistration
    if (($null -eq $existing) -ne ($null -eq $entry)) { throw 'Service state changed. Retry.' }
    $hadImage = Test-IndexerPath $image $false
    if ($hadImage) { Assert-IndexerPrivate $image $false }
    if ($Uninstall) {
        if ($null -ne $entry) { Remove-IndexerRegistration }
        if ($hadImage) { [IO.File]::Delete($image) }
        [pscustomobject]@{ Name = $serviceName; Status = 'Uninstalled'; StoreRetained = $store }
        return
    }
    if (!(Test-IndexerPath $store $true)) { [void][IO.Directory]::CreateDirectory($store, $privateDir) }
    Assert-IndexerPrivate $store $true
    $destination = New-IndexerFile $stage
    $staged = $true
    try {
        $source = [IO.File]::OpenRead($Binary)
        try { $source.CopyTo($destination) } finally { $source.Dispose() }
        $destination.Flush($true)
    } finally { $destination.Dispose() }
    Assert-IndexerHash $stage
    if ($Update) { Set-IndexerRunning $false }
    # A flat, service-owned store must never traverse a link supplied by a user.
    foreach ($path in [IO.Directory]::EnumerateFileSystemEntries($store)) {
        Assert-IndexerPrivate $path $false
    }
    $swapped = $false
    $registered = $false
    try {
        if ($hadImage) { [IO.File]::Replace($stage, $image, $backup) }
        else { [IO.File]::Move($stage, $image) }
        $swapped = $true
        Assert-IndexerHash $image
        if (!$Update) {
            $created = New-Service -Name $serviceName -DisplayName $displayName -BinaryPathName $command -StartupType Automatic
            $registered = $true
            $created.Dispose()
        }
        Set-IndexerRunning $true
        $running = Get-IndexerRegistration
        if ($null -eq $running -or $running.State -ne 'Running') { throw 'The service exited after startup.' }
    } catch {
        $failure = $_
        if ($registered) { Remove-IndexerRegistration }
        if ($Update -and $swapped) { Set-IndexerRunning $false }
        if ($swapped) {
            if ($hadImage) { [IO.File]::Replace($backup, $image, $stage) }
            else { [IO.File]::Delete($image) }
        }
        if ($Update -and $hadImage -and $entry.State -eq 'Running') { Set-IndexerRunning $true }
        throw $failure
    }
    if ($hadImage) { [IO.File]::Delete($backup) }
    [pscustomobject]@{
        Name = $running.Name; Status = $running.State; StartMode = $running.StartMode
        Account = $running.StartName; ProcessId = $running.ProcessId; ImagePath = $running.PathName
        Sha256 = $Sha256.ToUpperInvariant(); Store = $store
    }
} finally {
    $lock.Dispose()
    if ($staged -and [IO.File]::Exists($stage)) { [IO.File]::Delete($stage) }
}
