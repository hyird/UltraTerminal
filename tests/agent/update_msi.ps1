#Requires -Version 7.0
#Requires -RunAsAdministrator
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BaselineMsi,
    [Parameter(Mandatory)][string]$CandidateMsi,
    [Parameter(Mandatory)][string]$ProtoDirectory,
    [string]$Python = 'python.exe'
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

if ($env:GITHUB_ACTIONS -ne 'true' -or $env:RUNNER_ENVIRONMENT -ne 'github-hosted' -or $env:RUNNER_OS -ne 'Windows' -or -not $env:RUNNER_TEMP) {
    throw 'MSI upgrade verification requires a disposable GitHub-hosted Windows runner.'
}

$serviceName = 'UltraterimalAgent'
$installRoot = Join-Path $env:ProgramFiles 'Ultraterimal'
if ((Get-Service -Name $serviceName -ErrorAction SilentlyContinue) -or (Test-Path -LiteralPath $installRoot)) {
    throw 'Existing Ultraterimal installation detected. Refusing to use this machine for the upgrade test.'
}

$baselineVersion = '1.0.80'
$baselineCommit = '515b8c510a66dcf9f81a349705511459fd57e04d'
$BaselineMsi = (Resolve-Path -LiteralPath $BaselineMsi).ProviderPath
$CandidateMsi = (Resolve-Path -LiteralPath $CandidateMsi).ProviderPath
$ProtoDirectory = (Resolve-Path -LiteralPath $ProtoDirectory).ProviderPath
$baselineManifest = Get-Content -Raw -LiteralPath (Join-Path (Split-Path -Parent $BaselineMsi) 'windows-agent.json') | ConvertFrom-Json
if ([string]$baselineManifest.version -cne $baselineVersion -or
    [string]$baselineManifest.source_commit -cne $baselineCommit -or
    [string]$baselineManifest.sha256 -cnotmatch '^[0-9a-f]{64}$' -or
    (Get-FileHash -LiteralPath $BaselineMsi -Algorithm SHA256).Hash -ne $baselineManifest.sha256) {
    throw 'The baseline MSI does not match the published 1.0.80 manifest.'
}

$release = Get-Content -Raw -LiteralPath (Join-Path (Split-Path -Parent $CandidateMsi) 'windows-agent.json') | ConvertFrom-Json
$targetVersion = [string]$release.version
$targetName = Split-Path -Leaf $CandidateMsi
if ($targetVersion -cnotmatch '^[0-9]+\.[0-9]+\.[0-9]+$' -or [version]$targetVersion -le [version]$baselineVersion -or
    $release.source_commit -cnotmatch '^[0-9a-f]{40}$' -or $release.file -cne "/assets/$targetName" -or
    $release.sha256 -cnotmatch '^[0-9a-f]{64}$' -or (Get-FileHash -LiteralPath $CandidateMsi -Algorithm SHA256).Hash -ne $release.sha256) {
    throw 'The candidate MSI manifest does not match the package or target version.'
}

function Get-InstalledVersion {
    $products = @(Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*' |
        Where-Object { $_.DisplayName -eq 'Ultraterimal Windows Agent' })
    if ($products.Count -ne 1) {
        throw 'Expected one registered Ultraterimal Windows Agent MSI product.'
    }
    return [string]$products[0].DisplayVersion
}

function Confirm-InstalledPackage([string]$Version, [string]$Commit) {
    if ((Get-InstalledVersion) -cne $Version -or (& $agentExe --version).Trim() -cne $Version) {
        throw "The installed MSI or agent.exe version does not match $Version."
    }
    $notice = Get-Content -Raw -LiteralPath (Join-Path $installRoot 'source_info.txt')
    $jsonStart = $notice.IndexOf('{')
    if ($jsonStart -lt 0) { throw 'The installed package does not contain build metadata.' }
    $metadata = $notice.Substring($jsonStart) | ConvertFrom-Json
    $hash = (Get-FileHash -LiteralPath $agentExe -Algorithm SHA256).Hash
    if ($metadata.project_commit -cne $Commit -or $metadata.agent_sha256 -ne $hash) {
        throw 'The installed executable does not match the package build metadata.'
    }
    return $hash
}

function Get-RunningAgent {
    $service = Get-CimInstance Win32_Service -Filter "Name='$serviceName'"
    if ($null -eq $service -or $service.State -ne 'Running' -or $service.StartName -ne 'LocalSystem' -or $service.ProcessId -eq 0) {
        throw 'Expected a running LocalSystem Agent service.'
    }
    $process = Get-Process -Id $service.ProcessId
    if ($process.Path -ine $agentExe) {
        throw 'The running service image does not match the fixture installation.'
    }
    return $process
}

function Wait-ForFixtureFile([string]$Path, [int]$Timeout, [string]$Stage) {
    $deadline = [DateTime]::UtcNow.AddSeconds($Timeout)
    while (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        if ($fixture.HasExited) {
            if (Test-Path -LiteralPath $Path -PathType Leaf) { return }
            throw "The local update fixture exited during $Stage (code $($fixture.ExitCode))."
        }
        if ([DateTime]::UtcNow -gt $deadline) { throw "The local update fixture timed out during $Stage." }
        Start-Sleep -Milliseconds 200
    }
}

function Confirm-Binding {
    foreach ($path in $binding.Keys) {
        if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $binding[$path]) {
            throw 'The Agent configuration or fixture TLS certificate changed.'
        }
    }
}

function Confirm-ServiceIsolation {
    # The service may migrate legacy DPAPI blobs on first read. Its authenticated
    # reconnection proves identity; a non-service caller must not read either file.
    foreach ($name in @('agent.credential', '.service.entropy')) {
        $path = Join-Path $installRoot $name
        try {
            $stream = [IO.File]::OpenRead($path)
            $stream.Dispose()
            throw 'The service secret is readable outside the service SID.'
        } catch [UnauthorizedAccessException] {
            # Expected: this administrator does not have the service SID.
        }
        if (Test-Path -LiteralPath (Join-Path $installRoot ".update/backup/$name")) {
            throw 'The installer copied a service secret into its backup directory.'
        }
    }
    $service = Get-CimInstance Win32_Service -Filter "Name='$serviceName'"
    if ($service.StartMode -ne 'Auto') { throw 'MSI upgrade lost automatic service startup.' }
}

function Write-ResultSummary([string]$Published) {
    $lines = @(
        "### Windows Agent 自动升级验证 $baselineVersion → $targetVersion",
        "- 发布版 $baselineVersion：$Published"
    )
    $lines | Write-Host
    if ($env:GITHUB_STEP_SUMMARY) { $lines | Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Encoding utf8 }
}

function Write-FixtureDiagnostics {
    $stdout = Join-Path $work 'fixture.stdout'
    if (Test-Path -LiteralPath $stdout) {
        Get-Content -LiteralPath $stdout -Tail 40 | Where-Object {
            $_ -cmatch '^(Authenticated test Agent [0-9]+\.[0-9]+\.[0-9]+|Dispatched test upgrade [0-9]+ to [0-9]+\.[0-9]+\.[0-9]+|Agent verified the installer package on attempt [0-9]+|[0-9]+\.[0-9]+\.[0-9]+ UPDATE_(STARTED|COMPLETED|FAILED) exit_code=[0-9]+)$'
        } | Write-Host
    }
    $stderr = Join-Path $work 'fixture.stderr'
    if (Test-Path -LiteralPath $stderr) {
        foreach ($line in (Get-Content -LiteralPath $stderr -Tail 30)) {
            if ($line -cmatch '^([A-Za-z][A-Za-z0-9_]*(?:Error|Exception)):' ) {
                Write-Host "Update fixture exception type: $($Matches[1])"
            }
        }
    }
}

$work = Join-Path (Resolve-Path -LiteralPath $env:RUNNER_TEMP).ProviderPath ('ultraterimal-update-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
$acl = [Security.AccessControl.DirectorySecurity]::new()
$acl.SetAccessRuleProtection($true, $false)
$owner = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
foreach ($sid in (@($owner, 'S-1-5-18', 'S-1-5-32-544') | Select-Object -Unique)) {
    $rule = [Security.AccessControl.FileSystemAccessRule]::new(
        [Security.Principal.SecurityIdentifier]::new($sid), 'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow')
    $acl.AddAccessRule($rule)
}
Set-Acl -LiteralPath $work -AclObject $acl

$fixture = $null
$installed = $false
$publishedSummary = '未完成'
$agentExe = Join-Path $installRoot 'agent.exe'
$config = Join-Path $installRoot 'agent.json'
$credential = Join-Path $installRoot 'agent.credential'
$ca = Join-Path $work 'localhost.pem'
$key = Join-Path $work 'localhost.key'
$codeFile = Join-Path $work 'enrollment.code'
$portFile = Join-Path $work 'port'
$startFile = Join-Path $work 'start'
$finalResult = Join-Path $work 'result.json'
$taskName = 'UltraterimalUpgradeEnrollment-' + [guid]::NewGuid().ToString('N')
$originalPythonPath = $env:PYTHONPATH

try {
    $gitCore = (git --exec-path).Trim()
    $gitRoot = $gitCore | Split-Path -Parent | Split-Path -Parent | Split-Path -Parent
    $openssl = Join-Path $gitRoot 'usr/bin/openssl.exe'
    if (-not (Test-Path -LiteralPath $openssl -PathType Leaf)) {
        $openssl = (Get-Command openssl.exe -CommandType Application | Select-Object -First 1).Path
    }
    & $openssl req -new -x509 -newkey rsa:2048 -nodes -days 1 -subj '/CN=localhost' `
        -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1' -addext 'basicConstraints=critical,CA:TRUE' `
        -addext 'extendedKeyUsage=serverAuth' -keyout $key -out $ca 2> (Join-Path $work 'openssl.err')
    $enrollmentCode = [Convert]::ToHexString([Security.Cryptography.RandomNumberGenerator]::GetBytes(32)).ToLowerInvariant()
    [IO.File]::WriteAllText($codeFile, $enrollmentCode)
    $enrollmentCode = $null

    $env:PYTHONPATH = $ProtoDirectory
    $fixtureArguments = @(
        (Join-Path $PSScriptRoot 'update_gateway.py'),
        '--port-file', $portFile, '--package', $CandidateMsi, '--from-version', $baselineVersion, '--to-version', $targetVersion,
        '--enrollment-code-file', $codeFile, '--ca-file', $ca, '--key-file', $key, '--start-file', $startFile,
        '--result-file', $finalResult
    )
    $pythonPath = (Get-Command $Python -CommandType Application | Select-Object -First 1).Path
    $fixture = Start-Process -FilePath $pythonPath -PassThru `
        -ArgumentList ($fixtureArguments | ForEach-Object { '"' + $_ + '"' }) `
        -RedirectStandardOutput (Join-Path $work 'fixture.stdout') -RedirectStandardError (Join-Path $work 'fixture.stderr')
    Wait-ForFixtureFile $portFile 30 'startup'
    $port = [string](Get-Content -Raw -LiteralPath $portFile).Trim()
    if ($port -cnotmatch '^[0-9]{1,5}$' -or [int]$port -lt 1 -or [int]$port -gt 65535) { throw 'Invalid loopback fixture port.' }

    $msiLog = Join-Path $work 'baseline-msi.log'
    $installer = Start-Process -FilePath (Join-Path $env:SystemRoot 'System32/msiexec.exe') -PassThru -Wait `
        -ArgumentList @('/i', ('"' + $BaselineMsi + '"'), '/qn', '/norestart', '/l*v', ('"' + $msiLog + '"'))
    $installed = $true
    Write-Host "Published baseline MSI exit_code=$($installer.ExitCode)"
    if ($installer.ExitCode -notin 0, 3010) { throw "Baseline MSI installation failed (code $($installer.ExitCode))." }
    $baselineImageHash = Confirm-InstalledPackage $baselineVersion $baselineCommit

    # Use the installed Agent's real enrollment command in the service account.
    # The test CA is referenced explicitly and is outside the MSI's managed files.
    @{ host = 'localhost'; address = '127.0.0.1'; port = [string]$port; ca_file = $ca; credential_file = $credential } |
        ConvertTo-Json -Compress | Set-Content -LiteralPath (Join-Path $work 'bootstrap.json') -Encoding utf8NoBOM
    $enrollmentScript = @'
$ErrorActionPreference = 'Stop'
$OutputEncoding = [Text.UTF8Encoding]::new($false)
$root = Join-Path $env:ProgramFiles 'Ultraterimal'
try {
    $inputJson = @{ code = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'enrollment.code')); name = 'ci-update-agent' } | ConvertTo-Json -Compress
    $configuration = $inputJson | & (Join-Path $root 'agent.exe') --enroll (Join-Path $PSScriptRoot 'bootstrap.json') 2> (Join-Path $PSScriptRoot 'enrollment.stderr')
    if ($LASTEXITCODE -ne 0) { throw 'Agent enrollment failed.' }
    $configuration | Set-Content -LiteralPath (Join-Path $root 'agent.json') -Encoding utf8NoBOM
    'ok' | Set-Content -LiteralPath (Join-Path $PSScriptRoot 'enrollment.result.tmp') -Encoding ascii
} catch {
    'failed' | Set-Content -LiteralPath (Join-Path $PSScriptRoot 'enrollment.result.tmp') -Encoding ascii
} finally {
    Move-Item -LiteralPath (Join-Path $PSScriptRoot 'enrollment.result.tmp') -Destination (Join-Path $PSScriptRoot 'enrollment.result')
}
'@
    $enrollmentPath = Join-Path $work 'enroll.ps1'
    Set-Content -LiteralPath $enrollmentPath -Value $enrollmentScript -Encoding utf8NoBOM
    $action = New-ScheduledTaskAction -Execute (Join-Path $PSHOME 'pwsh.exe') -Argument ('-NoProfile -NonInteractive -File "' + $enrollmentPath + '"')
    $principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    $settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit (New-TimeSpan -Minutes 2)
    Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Settings $settings | Out-Null
    Start-ScheduledTask -TaskName $taskName
    $enrollmentResult = Join-Path $work 'enrollment.result'
    Wait-ForFixtureFile $enrollmentResult 45 'the real Agent enrollment'
    if ((Get-Content -Raw -LiteralPath $enrollmentResult).Trim() -cne 'ok') { throw "Published $baselineVersion could not enroll with the loopback fixture." }

    $identity = Get-Content -Raw -LiteralPath $config | ConvertFrom-Json
    if (-not $identity.device_id -or $identity.host -cne 'localhost' -or $identity.address -cne '127.0.0.1' -or
        [string]$identity.port -cne $port -or $identity.ca_file -ne $ca -or $identity.credential_file -ne $credential) {
        throw 'The enrolled Agent is not bound to the loopback fixture and its dedicated TLS certificate.'
    }
    $binding = @{}
    foreach ($path in @($config, $ca)) { $binding[$path] = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash }

    Start-Service -Name $serviceName
    (Get-Service -Name $serviceName).WaitForStatus('Running', [TimeSpan]::FromSeconds(30))
    $before = Get-RunningAgent
    New-Item -Path $startFile -ItemType File | Out-Null

    Wait-ForFixtureFile $finalResult 120 'encrypted download, MSI installation and Agent reconnection'
    $result = Get-Content -Raw -LiteralPath $finalResult | ConvertFrom-Json
    if ($result.status -ne 'updated' -or $result.exit_code -notin 0, 3010 -or $result.from_version -cne $baselineVersion -or
        $result.to_version -cne $targetVersion -or $result.download_verified -ne $true -or $result.same_device -ne $true) {
        throw 'The fixture did not observe a verified package download and successful update acknowledgement from the same device.'
    }
    [void](Confirm-InstalledPackage $targetVersion $release.source_commit)
    Confirm-Binding
    Confirm-ServiceIsolation
    $after = Get-RunningAgent
    if ($after.Id -eq $before.Id -and $after.StartTime -eq $before.StartTime) { throw 'The service process did not restart into the target version.' }

    $publishedSummary = "本轮自动升级到 $targetVersion，MSI 返回 $($result.exit_code)，相同设备身份重连"
} finally {
    if ($installed -and (Get-Service -Name $serviceName -ErrorAction SilentlyContinue)) {
        Stop-Service -Name $serviceName -ErrorAction SilentlyContinue
    }
    if (Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue) {
        Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
        Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
    }
    if ($fixture -and -not $fixture.HasExited) { Stop-Process -Id $fixture.Id -ErrorAction SilentlyContinue }
    $env:PYTHONPATH = $originalPythonPath
    foreach ($path in @($codeFile, $key)) { Remove-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue }
    Write-FixtureDiagnostics
    Write-ResultSummary $publishedSummary
}
