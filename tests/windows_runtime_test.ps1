# The shared local runtime on native Windows (tests/shared_runtime_test.py covers
# Linux and macOS): frontends starting at once share one, it outlives the one
# that started it, and it ends once nobody uses it.
#   powershell -ExecutionPolicy Bypass -File tests\windows_runtime_test.ps1 C:\path\nubols.exe
# -Outside starts it the way the desktop app installed as a Windows package asks for.
param([Parameter(Mandatory)][string]$Binary, [switch]$Outside)
$ErrorActionPreference = 'Stop'
$root = Join-Path ([IO.Path]::GetTempPath()) ('nubols test ' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
$state = Join-Path $root 'state'
$started = @()
function Check($condition, $what) { if (-not $condition) { throw "FAIL: $what" }; Write-Output "ok   $what" }
function Attach {
    $info = New-Object Diagnostics.ProcessStartInfo $exe, '--local-runtime'
    $info.UseShellExecute = $false; $info.CreateNoWindow = $true
    $info.RedirectStandardInput = $true; $info.RedirectStandardOutput = $true; $info.WorkingDirectory = $root
    $info.EnvironmentVariables['NUBOLS_DIR'] = $state
    $info.EnvironmentVariables['NUBOLS_CLAUDE_CODE'] = Join-Path $root "it's claude.cmd"
    if ($Outside) { $info.EnvironmentVariables['NUBOLS_START_OUTSIDE'] = '1' }
    $info.EnvironmentVariables['NUBOLS_SHARED_RUNTIME_IDLE_SECONDS'] = '2'
    $info.EnvironmentVariables['NUBOLS_MODELS_PREFETCH'] = '0'; $info.EnvironmentVariables['NUBOLS_MODELS_FETCH'] = '0'
    $process = [Diagnostics.Process]::Start($info)
    $script:started += $process
    [pscustomobject]@{ Process = $process; Line = $process.StandardOutput.ReadLineAsync() }
}
function Details($attached) {
    if (-not $attached.Line.Wait(35000)) { throw 'FAIL: no answer within 35 seconds' }
    $details = $attached.Line.Result | ConvertFrom-Json
    if ($details.error) { throw "FAIL: $($details.error)" }
    $details
}
function Ask($details, $method, $path, $body) {
    $arguments = @{ Uri = "http://127.0.0.1:$($details.port)$path"; Method = $method; Headers = @{ Authorization = "Bearer $($details.token)" }; TimeoutSec = 20; UseBasicParsing = $true }
    if ($body) { $arguments.Body = ($body | ConvertTo-Json); $arguments.ContentType = 'application/json' }
    Invoke-RestMethod @arguments
}
function Alive($id) { [bool](Get-Process -Id $id -ErrorAction SilentlyContinue) }
try {
    New-Item -ItemType Directory -Force $state | Out-Null
    $exe = Join-Path $root 'nubols.exe'; Copy-Item $Binary $exe
    '{"provider":"mock","model":"mock-model","url":"http://127.0.0.1:1"}' | Set-Content -Encoding ascii (Join-Path $state 'config.json')
    $claude = Join-Path $root "it's claude.cmd"
    "@echo off`r`nif `"%2`"==`"status`" echo {`"loggedIn`":false}& exit /b 1`r`necho signing in with %1 %2`r`nexit /b 7" | Set-Content -Encoding ascii $claude
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $first = Attach; $endpoint = Details $first
    Write-Output "     first start: $($watch.ElapsedMilliseconds) ms"
    $others = 1..3 | ForEach-Object { Attach }
    $same = $others | ForEach-Object { Details $_ } | Where-Object { $_.port -eq $endpoint.port -and $_.token -eq $endpoint.token }
    Check (@($same).Count -eq 3) 'every frontend gets the same runtime'
    $runtime = (Get-Content (Join-Path $state 'runtime.json') -Raw | ConvertFrom-Json).pid
    Check ($runtime -ne $first.Process.Id -and (Alive $runtime)) 'it is a process of its own'
    $parent = (Get-CimInstance Win32_Process -Filter "ProcessId=$runtime").ParentProcessId
    Check (($parent -eq $first.Process.Id) -ne [bool]$Outside) "whoever asked for it is $(if ($Outside) { 'not ' })its parent"
    Check (-not (Get-ChildItem (Join-Path $state 'logs') -Filter 'start-*')) 'nothing is left of how it was started'
    $refused = $false; try { Invoke-RestMethod "http://127.0.0.1:$($endpoint.port)/chats" -UseBasicParsing | Out-Null } catch { $refused = [int]$_.Exception.Response.StatusCode -eq 401 }
    Check $refused 'it refuses requests without its token'
    $name = Ask $endpoint GET '/runtime/capabilities'; Check ($name.name -eq 'nubols') 'it answers with it'
    $where = Ask $endpoint PUT '/chat/windows-test/cwd' @{ path = $root }; Check $where.ok 'a session opens a Windows folder'
    $login = Ask $endpoint POST '/auth/claude' @{ rows = 24; columns = 80; term = 'xterm-256color' }
    $shown = ''
    try {
        $reply = Invoke-WebRequest "http://127.0.0.1:$($endpoint.port)/chat/$([Uri]::EscapeDataString($login.chat))/terminals/$([Uri]::EscapeDataString($login.terminal))/stream" -Headers @{ Authorization = "Bearer $($endpoint.token)" } -TimeoutSec 20 -UseBasicParsing
        $shown = if ($reply.Content -is [byte[]]) { [Text.Encoding]::UTF8.GetString($reply.Content) } else { $reply.Content }
    } catch { $shown = "$_" }
    $bytes = [regex]::Matches($shown, '"data":"([^"]*)"') | ForEach-Object { [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($_.Groups[1].Value)) }
    Check ((-join $bytes) -match 'signing in with auth login') "a provider's sign-in runs and shows its output"
    Check ($shown -match '"exit_code":7') 'and ends with its own exit code'
    $first.Process.Kill(); $others[0].Process.Kill(); Start-Sleep 4
    Check (Alive $runtime) 'it stays while another frontend uses it, whoever started it'
    $others[1].Process.StandardInput.Close(); $others[2].Process.StandardInput.Close()
    Check ($others[1].Process.WaitForExit(5000) -and $others[2].Process.WaitForExit(5000)) 'a frontend ends when its host lets go'
    foreach ($i in 1..60) { if (-not (Alive $runtime)) { break }; Start-Sleep -Milliseconds 200 }
    Check (-not (Alive $runtime)) 'it ends once nobody uses it'
    $again = Attach; $next = Details $again
    Check ($next.token -ne $endpoint.token) 'the next start makes a new one'
    $usage = Get-Process -Id (Get-Content (Join-Path $state 'runtime.json') -Raw | ConvertFrom-Json).pid
    Write-Output ('     memory: {0:n1} MB' -f ($usage.WorkingSet64 / 1MB))
    Write-Output 'PASS'
} finally {
    foreach ($process in $started) { if (-not $process.HasExited) { $process.Kill() } }
    foreach ($i in 1..40) {
        Get-Process nubols -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe } | Out-Null
        if (-not (Get-Process nubols -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe })) { break }; Start-Sleep -Milliseconds 200
    }
    Remove-Item -Recurse -Force $root -ErrorAction SilentlyContinue
}
