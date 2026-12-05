$ErrorActionPreference = 'Stop'
$scriptPath = Join-Path (Split-Path -Parent $PSScriptRoot) 'Block-HelaEgressDefensive.ps1'

function Assert-Equal {
    param($Expected, $Actual, [string]$Message)
    if ($Expected -ne $Actual) {
        throw "$Message (expected '$Expected', got '$Actual')"
    }
}

function Get-NetFirewallProfile { throw 'Real firewall profile query called during mock test.' }
function Get-NetFirewallRule { throw 'Real firewall rule query called during mock test.' }
function Get-NetFirewallApplicationFilter { throw 'Real firewall filter query called during mock test.' }
function Get-NetFirewallAddressFilter { throw 'Real firewall filter query called during mock test.' }
function Get-NetFirewallPortFilter { throw 'Real firewall filter query called during mock test.' }
function New-NetFirewallRule { throw 'Real firewall rule creation called during mock test.' }
function Remove-NetFirewallRule { throw 'Real firewall rule removal called during mock test.' }
function Get-CimInstance { throw 'Real process query called during mock test.' }

function Invoke-MockBlocker {
    param(
        [string]$Mode,
        [hashtable]$State,
        [string]$GameDirectory,
        [switch]$HelaOnly
    )

    $parameters = @{
        GameDirectory = $GameDirectory
        Mode = $Mode
        MockFirewall = $true
        MockState = $State
    }
    if ($HelaOnly) {
        $parameters.HelaOnly = $true
    }

    $output = & $scriptPath @parameters 2>$null
    return ($output | ConvertFrom-Json)
}

$testRoot = Join-Path ([System.IO.Path]::GetTempPath()) ('hela-firewall-mock-' + [guid]::NewGuid().ToString('N'))
$gameDirectory = Join-Path $testRoot 'Hela'
$executable = Join-Path $gameDirectory 'Binaries\Win64\Hela-Win64-Shipping.exe'
[System.IO.Directory]::CreateDirectory((Split-Path -Parent $executable)) | Out-Null
[System.IO.File]::WriteAllText($executable, 'mock executable')

try {
    $resolvedExecutable = (Resolve-Path -LiteralPath $executable).Path
    $hashProvider = [System.Security.Cryptography.SHA256]::Create()
    try {
        $hashBytes = $hashProvider.ComputeHash(
            [System.Text.Encoding]::UTF8.GetBytes($resolvedExecutable.ToLowerInvariant()))
    }
    finally {
        $hashProvider.Dispose()
    }
    $pathTag = ([System.BitConverter]::ToString($hashBytes) -replace '-', '').Substring(0, 16).ToLowerInvariant()
    $helaDisplayName = "HelaEgressBlockDefensive::$pathTag::Hela-Win64-Shipping.exe"
    $collisionRule = [pscustomobject]@{
        MockId = 'unowned-hela-rule'
        DisplayName = $helaDisplayName
        Group = 'Other'
        Description = 'Other owner'
    }
    $collisionState = @{
        ActiveStore = @($collisionRule)
        PersistentStore = @($collisionRule)
    }
    $collisionFailed = $false
    try {
        $null = Invoke-MockBlocker -Mode Apply -State $collisionState -GameDirectory $gameDirectory -HelaOnly
    }
    catch {
        $collisionFailed = $true
    }
    Assert-Equal $true $collisionFailed 'Apply must reject a same-name rule owned by someone else'
    Assert-Equal 'Other' $collisionState.PersistentStore[0].Group 'Apply must not change an unowned persistent rule'
    Assert-Equal 'Other' $collisionState.ActiveStore[0].Group 'Apply must not change an unowned active rule'

    $unrelatedRule = [pscustomobject]@{
        MockId = 'unrelated-crashpad'
        DisplayName = 'Unrelated Crashpad rule'
        Group = 'Other'
        Description = 'Other owner'
    }
    $state = @{
        ActiveStore = @($unrelatedRule)
        PersistentStore = @($unrelatedRule)
    }

    $applied = Invoke-MockBlocker -Mode Apply -State $state -GameDirectory $gameDirectory -HelaOnly
    Assert-Equal 'verified' $applied.status 'Hela-only mock Apply should verify'
    Assert-Equal $true $applied.mockMode 'Report must identify mock mode'
    Assert-Equal 1 $applied.targets.Count 'Hela-only mode must have exactly one target'
    Assert-Equal 'Hela-Win64-Shipping.exe' $applied.targets[0].name 'Hela must be the only target'
    Assert-Equal 1 @($state.PersistentStore | Where-Object { $_.Group -eq 'HelaEgressBlockDefensive' }).Count 'Apply should create one owned persistent rule'
    Assert-Equal 1 @($state.ActiveStore | Where-Object { $_.Group -eq 'HelaEgressBlockDefensive' }).Count 'Apply should verify one active rule'
    Assert-Equal 1 @($state.PersistentStore | Where-Object { $_.MockId -eq 'unrelated-crashpad' }).Count 'Hela-only Apply must leave unrelated rules untouched'
    Assert-Equal 1 @($state.ActiveStore | Where-Object { $_.MockId -eq 'unrelated-crashpad' }).Count 'Hela-only Apply must leave unrelated active rules untouched'

    $null = Invoke-MockBlocker -Mode Apply -State $state -GameDirectory $gameDirectory -HelaOnly
    Assert-Equal 1 @($state.PersistentStore | Where-Object { $_.Group -eq 'HelaEgressBlockDefensive' }).Count 'Repeated Apply must be idempotent'

    $verified = Invoke-MockBlocker -Mode Verify -State $state -GameDirectory $gameDirectory -HelaOnly
    Assert-Equal 'verified' $verified.status 'Verify should accept the correct Hela rule'

    $helaRule = @($state.ActiveStore | Where-Object { $_.Group -eq 'HelaEgressBlockDefensive' })[0]
    $helaRule.Program = 'C:\Other\Hela-Win64-Shipping.exe'
    $verifyFailed = $false
    try {
        $null = Invoke-MockBlocker -Mode Verify -State $state -GameDirectory $gameDirectory -HelaOnly
    }
    catch {
        $verifyFailed = $true
    }
    Assert-Equal $true $verifyFailed 'Verify must reject a rule for a different executable path'
    $helaRule.Program = $executable

    $removed = Invoke-MockBlocker -Mode Remove -State $state -GameDirectory $gameDirectory -HelaOnly
    Assert-Equal 'verified' $removed.status 'Remove should verify the Hela rule is gone'
    Assert-Equal 0 @($state.PersistentStore | Where-Object { $_.Group -eq 'HelaEgressBlockDefensive' }).Count 'Remove should remove the Hela persistent rule'
    Assert-Equal 0 @($state.ActiveStore | Where-Object { $_.Group -eq 'HelaEgressBlockDefensive' }).Count 'Remove should remove the Hela active rule'
    Assert-Equal 1 @($state.PersistentStore | Where-Object { $_.MockId -eq 'unrelated-crashpad' }).Count 'Hela-only Remove must leave unrelated rules untouched'
    Assert-Equal 1 @($state.ActiveStore | Where-Object { $_.MockId -eq 'unrelated-crashpad' }).Count 'Hela-only Remove must leave unrelated active rules untouched'

    $rollbackState = @{
        ActiveStore = @()
        PersistentStore = @()
        SuppressActiveStore = $true
    }
    $rollbackFailed = $false
    try {
        $null = Invoke-MockBlocker -Mode Apply -State $rollbackState -GameDirectory $gameDirectory -HelaOnly
    }
    catch {
        $rollbackFailed = $true
    }
    Assert-Equal $true $rollbackFailed 'Apply should fail if the new rule never reaches ActiveStore'
    Assert-Equal 0 $rollbackState.PersistentStore.Count 'Failed Apply should roll back its newly created persistent rule'
    Assert-Equal 0 $rollbackState.ActiveStore.Count 'Failed Apply should leave no active mock rule'

    $allTargetsGameDirectory = Join-Path $testRoot 'HelaWithCrashpad'
    $helaExecutable = Join-Path $allTargetsGameDirectory 'Binaries\Win64\Hela-Win64-Shipping.exe'
    $crashpadExecutable = Join-Path $allTargetsGameDirectory 'Plugins\Sentry\Binaries\Win64\crashpad_handler.exe'
    [System.IO.Directory]::CreateDirectory((Split-Path -Parent $helaExecutable)) | Out-Null
    [System.IO.Directory]::CreateDirectory((Split-Path -Parent $crashpadExecutable)) | Out-Null
    [System.IO.File]::WriteAllText($helaExecutable, 'mock executable')
    [System.IO.File]::WriteAllText($crashpadExecutable, 'mock executable')
    $allTargetsState = @{ ActiveStore = @(); PersistentStore = @() }
    $allTargetsResult = Invoke-MockBlocker `
        -Mode Apply `
        -State $allTargetsState `
        -GameDirectory $allTargetsGameDirectory
    Assert-Equal 2 $allTargetsResult.targets.Count 'Default mode should preserve the existing Hela-plus-Crashpad target set'
    Assert-Equal 2 $allTargetsState.PersistentStore.Count 'Default mock Apply should create both existing targets'
}
finally {
    Remove-Item -LiteralPath $testRoot -Recurse -Force
}

Write-Output 'Block-HelaEgressDefensive mock tests passed.'
