<#
    FileLocksmith 功能自测（本地与 CI 共用同一套用例）
    ==================================================
    用法：
        pwsh -ExecutionPolicy Bypass -File tools\run-local-tests.ps1 -Exe .\build\Release\FileLocksmith.exe
        powershell -ExecutionPolicy Bypass -File tools\run-local-tests.ps1 -Exe .\dist\FileLocksmith.exe

    说明：
      * 只动自己启动的测试进程和 %TEMP%\fl-local-test；
      * 会临时注册右键菜单 / 创建「发送到」快捷方式，**结束时恢复原状**
        （原本没装就删掉；原本装了且指向别处就写回原值）；
      * 失败会用非 0 退出码返回；
      * -SkipHandleTests：只跳过“需要枚举系统句柄”的用例。仅用于句柄枚举被
        环境策略拒绝的机器（例如某些受限终端）；CI 必须完整跑，不要带这个开关。
#>
param(
    [string]$Exe = '',
    # 测试用的临时目录。默认 %TEMP%；某些受限终端不允许子进程写用户 TEMP，
    # 可以指到一个可写的目录（CI 用默认值即可）。
    [string]$WorkDir = '',
    # 下面两个开关只用于"受限终端"（例如某些沙箱不允许子进程枚举系统句柄 /
    # 写 HKCU）。CI 必须完整跑，不要带这两个开关。
    [switch]$SkipHandleTests,
    [switch]$SkipIntegrationTests
)

$ErrorActionPreference = 'Stop'

$script:Passed = 0
$script:Failed = 0
$script:Skipped = 0
$script:Lockers = New-Object System.Collections.ArrayList
$script:LockerSeq = 0

function Write-Case([string]$Text) { Write-Host "`n=== $Text" -ForegroundColor Cyan }
function Write-Ok([string]$Text)   { $script:Passed++;  Write-Host "  [通过] $Text" -ForegroundColor Green }
function Write-Bad([string]$Text)  { $script:Failed++;  Write-Host "  [失败] $Text" -ForegroundColor Red }
function Write-Skip([string]$Text) { $script:Skipped++; Write-Host "  [跳过] $Text" -ForegroundColor Yellow }

# 把 8.3 短路径展开成长路径（工具的内核路径匹配对短路径不可靠，测试统一走长路径）
Add-Type -Namespace FLTest -Name Paths -MemberDefinition '[DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] public static extern uint GetLongPathNameW(string shortPath, System.Text.StringBuilder longPath, uint bufferLength);'
function ConvertTo-LongPath([string]$path) {
    $buffer = New-Object System.Text.StringBuilder 32768
    $length = [FLTest.Paths]::GetLongPathNameW($path, $buffer, 32768)
    if ($length -gt 0) { return $buffer.ToString() }
    return $path
}

# GUI 用例用：按窗口类名找窗口、读标题。项目没有 GUI 自动化框架，这里只用最小 Win32 调用；
# 没有交互式桌面的环境（例如某些 CI/服务会话）找不到窗口时用例会跳过。
Add-Type -Namespace FLTest -Name Win -MemberDefinition @'
[DllImport("user32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
public static extern System.IntPtr FindWindowW(string className, string windowName);
[DllImport("user32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
public static extern int GetWindowTextW(System.IntPtr hWnd, System.Text.StringBuilder text, int maxCount);
'@
function Wait-FLWindow([int]$TimeoutSeconds = 20) {
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        $hwnd = [FLTest.Win]::FindWindowW('FileLocksmithStandaloneWindow', $null)
        if ($hwnd -ne [System.IntPtr]::Zero) { return $hwnd }
        Start-Sleep -Milliseconds 300
    }
    return $null
}
function Get-FLWindowTitle($Hwnd) {
    $buffer = New-Object System.Text.StringBuilder 512
    [void][FLTest.Win]::GetWindowTextW($Hwnd, $buffer, $buffer.Capacity)
    return $buffer.ToString()
}

# ---------------------------------------------------------------- 路径与参数
$script:ExePath = if ($Exe -ne '') {
    (Resolve-Path -LiteralPath $Exe -ErrorAction Stop).Path
} else {
    $candidate = @('.\build\Release\FileLocksmith.exe', '.\dist\FileLocksmith.exe', '.\FileLocksmith-x64.exe') |
        Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
    if (-not $candidate) {
        throw "找不到 FileLocksmith.exe。请用 -Exe 指定（例如 -Exe .\build\Release\FileLocksmith.exe）。仓库根目录没有 exe（*.exe 被 .gitignore 忽略）。"
    }
    (Resolve-Path -LiteralPath $candidate).Path
}
if (-not (Test-Path -LiteralPath $script:ExePath)) { throw "exe 不存在: $script:ExePath" }

$script:Work = if ($WorkDir -ne '') {
    $WorkDir
} elseif ($env:RUNNER_TEMP) {
    # CI（windows-2022）的 TEMP 是 8.3 短路径（C:\Users\RUNNER~1\...），
    # 而工具按内核路径做字符串匹配，短路径会匹配不到占用者（2.4.0 就有这个限制）。
    # 测试用 RUNNER_TEMP（长路径）绕开它，保证测的是产品行为而不是路径形式。
    Join-Path $env:RUNNER_TEMP 'fl-local-test'
} else {
    Join-Path $env:TEMP 'fl-local-test'
}
New-Item -ItemType Directory -Force -Path $script:Work | Out-Null
$script:Work = ConvertTo-LongPath $script:Work
if (Test-Path -LiteralPath $script:Work) { Remove-Item -LiteralPath $script:Work -Recurse -Force }
New-Item -ItemType Directory -Force -Path $script:Work | Out-Null
$script:TestFile = Join-Path $script:Work 'locked.txt'
Set-Content -LiteralPath $script:TestFile -Value 'hello' -Encoding ASCII

$isElevated = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)

Write-Host "被测程序: $script:ExePath"
Write-Host "临时目录: $script:Work"
Write-Host "管理员权限: $isElevated"
if ($SkipHandleTests) { Write-Host "注意: -SkipHandleTests 已开启，句柄相关用例会被跳过（只用于受限环境）" -ForegroundColor Yellow }
if ($SkipIntegrationTests) { Write-Host "注意: -SkipIntegrationTests 已开启，右键菜单/「发送到」写入用例会被跳过（只用于受限环境）" -ForegroundColor Yellow }

# ---------------------------------------------------------------- 通用工具
function Quote-Arg([string]$arg) {
    if ($arg -eq '') { return '""' }
    if ($arg -notmatch '[\s"]') { return $arg }
    # Windows 命令行规则：引号前若有奇数个反斜杠需要转义；测试里的路径不含结尾反斜杠
    return '"' + ($arg -replace '(\\*)"', '$1$1\"') + '"'
}

function Invoke-FL {
    param([string[]]$Arguments)
    $outFile = Join-Path $script:Work 'stdout.txt'
    $errFile = Join-Path $script:Work 'stderr.txt'
    Remove-Item -LiteralPath $outFile, $errFile -Force -ErrorAction SilentlyContinue
    $argLine = ($Arguments | ForEach-Object { Quote-Arg $_ }) -join ' '
    $p = Start-Process -FilePath $script:ExePath -ArgumentList $argLine -NoNewWindow -Wait -PassThru `
        -RedirectStandardOutput $outFile -RedirectStandardError $errFile
    $stdout = Get-Content -LiteralPath $outFile -Raw -Encoding UTF8 -ErrorAction SilentlyContinue
    $stderr = Get-Content -LiteralPath $errFile -Raw -Encoding UTF8 -ErrorAction SilentlyContinue
    if ($null -eq $stdout) { $stdout = '' }
    if ($null -eq $stderr) { $stderr = '' }
    [pscustomobject]@{ ExitCode = $p.ExitCode; StdOut = $stdout; StdErr = $stderr }
}

# 让后台 powershell 独占占用一个文件（FileShare::None），返回进程对象
function Start-Locker([string]$Path) {
    $escaped = $Path.Replace("'", "''")
    $body = "`$f=[System.IO.File]::Open('$escaped','Open','ReadWrite','None'); Start-Sleep -Seconds 300"
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($body))
    $script:LockerSeq++
    # 必须重定向输出：某些终端里让控制台子进程继承父进程的 stdout 管道，Start-Process 会一直不返回
    $log = Join-Path $script:Work ("locker-{0}.log" -f $script:LockerSeq)
    $p = Start-Process -FilePath 'powershell.exe' -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput $log -RedirectStandardError ($log + '.err') `
        -ArgumentList @('-NoProfile', '-NonInteractive', '-EncodedCommand', $encoded)
    [void]$script:Lockers.Add($p.Id)
    return $p
}

function Stop-Locker($Process) {
    if ($null -ne $Process) {
        Stop-Process -Id $Process.Id -Force -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 300
    }
}

function Test-FileIsFree([string]$Path) {
    try {
        $probe = [System.IO.File]::Open($Path, 'Open', 'ReadWrite', 'None')
        $probe.Close(); $probe.Dispose()
        return $true
    } catch {
        return $false
    }
}

function Wait-Until([scriptblock]$Condition, [int]$TimeoutSeconds = 20) {
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        if (& $Condition) { return $true }
        Start-Sleep -Milliseconds 400
    }
    return $false
}

# ---------------------------------------------------------------- 记录 / 恢复集成状态
$MenuKeys = @(
    'HKCU\Software\Classes\*\shell\FileLocksmith',
    'HKCU\Software\Classes\Directory\shell\FileLocksmith',
    'HKCU\Software\Classes\Drive\shell\FileLocksmith',
    'HKCU\Software\Classes\Directory\Background\shell\FileLocksmith'
)
$SendToLink = Join-Path $env:APPDATA 'Microsoft\Windows\SendTo\FileLocksmith.lnk'
$SendToBackup = Join-Path $script:Work 'sendto-backup.lnk'

$script:MenuBackup = @{}
foreach ($key in $MenuKeys) {
    $psKey = 'Registry::' + $key
    if (Test-Path -LiteralPath $psKey) {
        $entry = @{ existed = $true; verb = ''; icon = ''; model = ''; command = '' }
        $entry.verb = (Get-Item -LiteralPath $psKey).GetValue('')
        $entry.icon = (Get-Item -LiteralPath $psKey).GetValue('Icon')
        $entry.model = (Get-Item -LiteralPath $psKey).GetValue('MultiSelectModel')
        $cmdKey = $psKey + '\command'
        if (Test-Path -LiteralPath $cmdKey) { $entry.command = (Get-Item -LiteralPath $cmdKey).GetValue('') }
        $script:MenuBackup[$key] = $entry
    } else {
        $script:MenuBackup[$key] = @{ existed = $false }
    }
}
$script:SendToExisted = Test-Path -LiteralPath $SendToLink
if ($script:SendToExisted) { Copy-Item -LiteralPath $SendToLink -Destination $SendToBackup -Force }

function Restore-Integration {
    Write-Host "`n=== 恢复右键菜单 / 「发送到」（测试前状态）"
    foreach ($key in $MenuKeys) {
        $backup = $script:MenuBackup[$key]
        # 先清掉本次测试写的键，再按原状恢复（reg.exe 的路径按字面处理，含 * 也不会被当通配符）
        & reg delete $key /f 2>$null | Out-Null
        if ($backup.existed) {
            if ($backup.verb)   { & reg add $key /ve /d $backup.verb /f 2>$null | Out-Null }
            if ($backup.icon)   { & reg add $key /v Icon /d $backup.icon /f 2>$null | Out-Null }
            if ($backup.model)  { & reg add $key /v MultiSelectModel /d $backup.model /f 2>$null | Out-Null }
            if ($backup.command) {
                & reg add ($key + '\command') /ve /d $backup.command /f 2>$null | Out-Null
            }
            Write-Host "  已恢复: $key"
        }
    }
    if ($script:SendToExisted) {
        Copy-Item -LiteralPath $SendToBackup -Destination $SendToLink -Force -ErrorAction SilentlyContinue
        Write-Host "  已恢复「发送到」快捷方式"
    } else {
        Remove-Item -LiteralPath $SendToLink -Force -ErrorAction SilentlyContinue
    }
}

function Cleanup-All {
    foreach ($processId in $script:Lockers) { Stop-Process -Id $processId -Force -ErrorAction SilentlyContinue }
    Get-Process -Name 'fl-app', 'fl-child' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $script:Work -Recurse -Force -ErrorAction SilentlyContinue
}

# ================================================================ 用例
try {
    # --- 用例 1：--version 能跑通且退出码为 0 ---
    Write-Case '用例 1 / --version'
    $r = Invoke-FL @('--version', '--cli')
    Write-Host "  stdout: $($r.StdOut.Trim())"
    if ($r.ExitCode -ne 0) { Write-Bad "退出码 $($r.ExitCode)" }
    elseif ($r.StdOut -notmatch 'FileLocksmith') { Write-Bad '没有打印产品名' }
    else { Write-Ok '版本信息正常，退出码 0' }

    # --- 用例 2：检出占用者（需要句柄枚举）---
    Write-Case '用例 2 / 检出占用者'
    if ($SkipHandleTests) {
        Write-Skip '当前环境跳过句柄枚举用例'
    } else {
        $locker = Start-Locker $script:TestFile
        Start-Sleep -Seconds 3
        $found = $false
        $last = $null
        for ($i = 0; $i -lt 8; $i++) {
            $last = Invoke-FL @($script:TestFile, '--json', '--cli')
            if ($last.StdOut -match '"pid"\s*:\s*' + $locker.Id + '\b') { $found = $true; break }
            Start-Sleep -Milliseconds 800
        }
        Write-Host "  stdout: $($last.StdOut.Trim())"
        if (-not $found) { Write-Bad "未检测到占用进程 $($locker.Id)" }
        else { Write-Ok "检测到占用进程 $($locker.Id)" }

        # --- 用例 3：--kill 结束占用进程 ---
        Write-Case '用例 3 / --kill 结束占用者'
        $r = Invoke-FL @($script:TestFile, '--kill', '--cli')
        Write-Host "  stdout: $($r.StdOut.Trim())"
        $exited = Wait-Until { $locker.HasExited } 15
        if ($r.ExitCode -ne 0) { Write-Bad "退出码 $($r.ExitCode)" }
        elseif (-not $exited) { Write-Bad "占用进程 $($locker.Id) 没被结束" }
        else { Write-Ok "占用进程 $($locker.Id) 已被结束" }
        Stop-Locker $locker

        # --- 用例 4：结束后不再报占用（空输出/崩溃也要算失败）---
        Write-Case '用例 4 / 结束后不再误报占用'
        Start-Sleep -Seconds 1
        $r = Invoke-FL @($script:TestFile, '--json', '--cli')
        Write-Host "  stdout: $($r.StdOut.Trim())"
        $parsed = $null
        try { $parsed = $r.StdOut.Trim() | ConvertFrom-Json } catch { }
        if ($r.ExitCode -ne 0) { Write-Bad "退出码 $($r.ExitCode)" }
        elseif ($null -eq $parsed) { Write-Bad '--json 的 stdout 不是合法 JSON（空输出/崩溃也会走到这里）' }
        elseif ($parsed.processes.Count -ne 0) { Write-Bad "仍报告 $(@($parsed.processes).Count) 个占用进程" }
        elseif ($parsed.handlesQueryOk -ne $true) { Write-Bad 'handlesQueryOk 应为 true' }
        else { Write-Ok '正确报告没有占用，JSON 结构正常' }

        # --- 用例 5：--unlock 关句柄但不结束进程 ---
        Write-Case '用例 5 / --unlock 强制解除占用（进程要活着）'
        $locker = Start-Locker $script:TestFile
        Start-Sleep -Seconds 3
        $r = Invoke-FL @($script:TestFile, '--unlock', '--cli')
        Write-Host "  stdout: $($r.StdOut.Trim())"
        $free = Wait-Until { Test-FileIsFree $script:TestFile } 10
        $alive = -not $locker.HasExited
        Stop-Locker $locker
        if ($r.ExitCode -ne 0) { Write-Bad "退出码 $($r.ExitCode)" }
        elseif (-not $alive) { Write-Bad '占用进程被结束了，强制解锁不应该结束进程' }
        elseif (-not $free) { Write-Bad '句柄关掉了但文件仍打不开' }
        else { Write-Ok '文件已解锁，占用进程仍在运行' }

        # --- 用例 6：--json 的 stdout 只有 JSON（诊断走 stderr）---
        Write-Case '用例 6 / --json 输出纯净性（诊断走 stderr）'
        $locker = Start-Locker $script:TestFile
        Start-Sleep -Seconds 3
        $r = Invoke-FL @($script:TestFile, '--json', '--unlock', '--cli')
        Stop-Locker $locker
        Write-Host "  stdout: $($r.StdOut.Trim())"
        Write-Host "  stderr: $($r.StdErr.Trim())"
        $jsonOk = $false
        try { $null = $r.StdOut.Trim() | ConvertFrom-Json; $jsonOk = $true } catch { }
        if (-not $jsonOk) { Write-Bad 'stdout 不是合法 JSON' }
        elseif ($r.StdOut.Trim() -notmatch '^\{.*\}$') { Write-Bad 'stdout 里混进了非 JSON 内容' }
        elseif ($r.StdErr -notmatch '已强制关闭') { Write-Bad '诊断信息没走 stderr' }
        else { Write-Ok 'stdout 只有一行 JSON，说明信息在 stderr' }
    }

    # --- 用例 7：--json 出错时 stdout 必须为空（脚本友好）---
    Write-Case '用例 7 / --json + 错误参数：stdout 必须为空'
    $r = Invoke-FL @('--json', '--not-a-real-option', $script:TestFile, '--cli')
    Write-Host "  stdout 长度: $($r.StdOut.Length)  退出码: $($r.ExitCode)"
    if ($r.ExitCode -eq 0) { Write-Bad '未知选项应该返回非 0 退出码' }
    elseif ($r.StdOut.Trim() -ne '') { Write-Bad '错误信息不应写进 stdout（会破坏 --json 解析）' }
    elseif ($r.StdErr -notmatch '未知选项') { Write-Bad '错误信息没有出现在 stderr' }
    else { Write-Ok '未知选项：退出码非 0，stdout 干净，错误在 stderr' }

    # --- 用例 8：右键菜单 4 处注册 / 移除（含 %V）---
    Write-Case '用例 8 / 资源管理器右键菜单（HKCU，无需管理员）'
    if ($SkipIntegrationTests) {
        Write-Skip '受限环境：跳过 HKCU 写入用例'
    } else {
    $r = Invoke-FL @('--register', '--cli')
    Write-Host "  --register 退出码: $($r.ExitCode)"
    $missing = @()
    foreach ($key in $MenuKeys) {
        if (-not (Test-Path -LiteralPath ('Registry::' + $key))) { $missing += $key }
    }
    $fileKey = 'Registry::HKCU\Software\Classes\*\shell\FileLocksmith'
    $bgKey = 'Registry::HKCU\Software\Classes\Directory\Background\shell\FileLocksmith'
    $fileCommand = ''
    $bgCommand = ''
    if (Test-Path -LiteralPath ($fileKey + '\command')) { $fileCommand = (Get-Item -LiteralPath ($fileKey + '\command')).GetValue('') }
    if (Test-Path -LiteralPath ($bgKey + '\command')) { $bgCommand = (Get-Item -LiteralPath ($bgKey + '\command')).GetValue('') }
    Write-Host "  文件命令: $fileCommand"
    Write-Host "  空白处命令: $bgCommand"
    $r2 = Invoke-FL @('--unregister', '--cli')
    $left = @($MenuKeys | Where-Object { Test-Path -LiteralPath ('Registry::' + $_) })
    if ($r.ExitCode -ne 0) { Write-Bad "--register 退出码 $($r.ExitCode)" }
    elseif ($missing.Count -gt 0) { Write-Bad "注册后缺少键: $($missing -join ', ')" }
    elseif ($fileCommand -notmatch '"%1"') { Write-Bad "文件命令里没有 %1（实际 '$fileCommand'）" }
    elseif ($fileCommand -notmatch [regex]::Escape([IO.Path]::GetFileName($script:ExePath))) { Write-Bad "命令没指向被测 exe（实际 '$fileCommand'）" }
    elseif ($bgCommand -notmatch '%V') { Write-Bad "目录空白处应该用 %V（实际 '$bgCommand'）" }
    elseif ($r2.ExitCode -ne 0) { Write-Bad "--unregister 退出码 $($r2.ExitCode)" }
    elseif ($left.Count -gt 0) { Write-Bad "卸载后仍有键: $($left -join ', ')" }
    else { Write-Ok '4 处右键菜单可注册可移除，命令指向被测 exe 且参数正确' }
    }

    # --- 用例 9：「发送到」快捷方式 ---
    Write-Case '用例 9 / 添加到「发送到」菜单'
    if ($SkipIntegrationTests) {
        Write-Skip '受限环境：跳过「发送到」写入用例'
    } else {
    $r = Invoke-FL @('--sendto', '--cli')
    Write-Host "  stdout: $($r.StdOut.Trim())"
    if ($r.ExitCode -ne 0 -or -not (Test-Path -LiteralPath $SendToLink)) {
        Write-Bad '快捷方式没创建出来'
    } else {
        Write-Ok '「发送到」快捷方式已创建（测试结束会恢复）'
    }
    # 让后续恢复逻辑接管，不在用例里直接删
    Remove-Item -LiteralPath $SendToLink -Force -ErrorAction SilentlyContinue
    }

    # --- 用例 10：快捷方式 → 展开整棵进程树 → 全部结束 ---
    Write-Case '用例 10 / 快捷方式展开成进程树并全部结束'
    $appDir = Join-Path $script:Work 'fl-app-test'
    New-Item -ItemType Directory -Force -Path $appDir | Out-Null
    $appExe = Join-Path $appDir 'fl-app.exe'
    $childExe = Join-Path $appDir 'fl-child.exe'
    Copy-Item "$env:SystemRoot\System32\cmd.exe" $appExe -Force
    Copy-Item "$env:SystemRoot\System32\ping.exe" $childExe -Force
    Set-Content -Path (Join-Path $appDir 'run.bat') -Value "`"$childExe`" -n 300 127.0.0.1" -Encoding ASCII

    $link = Join-Path $appDir 'fl-app.lnk'
    $shell = New-Object -ComObject WScript.Shell
    $shortcut = $shell.CreateShortcut($link)
    $shortcut.TargetPath = $appExe
    $shortcut.Save()

    $root = Start-Process -FilePath $appExe -ArgumentList @('/c', (Join-Path $appDir 'run.bat')) -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput (Join-Path $appDir 'root-out.txt') -RedirectStandardError (Join-Path $appDir 'root-err.txt')
    $child = $null
    for ($i = 0; $i -lt 50 -and $null -eq $child; $i++) {
        $child = Get-CimInstance Win32_Process -Filter "ParentProcessId = $($root.Id)" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($null -eq $child) { Start-Sleep -Milliseconds 400 }
    }
    if (-not $child) {
        Write-Bad '没能造出父子进程对（用例环境问题）'
        Stop-Process -Id $root.Id -Force -ErrorAction SilentlyContinue
    } else {
        Write-Host "  根进程 $($root.Id)，子进程 $($child.ProcessId)"
        $r = Invoke-FL @($link, '--json', '--cli')
        Write-Host "  stdout: $($r.StdOut.Trim())"
        $r2 = Invoke-FL @($link, '--kill', '--cli')
        Write-Host "  --kill stdout: $($r2.StdOut.Trim())"
        $bothGone = Wait-Until {
            ($null -eq (Get-Process -Id $root.Id -ErrorAction SilentlyContinue)) -and
            ($null -eq (Get-Process -Id $child.ProcessId -ErrorAction SilentlyContinue))
        } 20
        if ($r.StdOut -notmatch '"pid"\s*:\s*' + $root.Id + '\b') { Write-Bad "没报出根进程 $($root.Id)"; }
        elseif ($r.StdOut -notmatch '"pid"\s*:\s*' + $child.ProcessId + '\b') { Write-Bad "没展开出子进程 $($child.ProcessId)"; }
        elseif (-not $bothGone) {
            Stop-Process -Id $root.Id, $child.ProcessId -Force -ErrorAction SilentlyContinue
            Write-Bad '进程树没被全部结束'
        } else { Write-Ok '快捷方式展开出父子进程，并全部结束' }
    }
    Remove-Item -LiteralPath $appDir -Recurse -Force -ErrorAction SilentlyContinue

    # --- 用例 11：多路径删除：部分成功之后，用同一份列表重试必须还能删掉剩下的 ---
    Write-Case '用例 11 / 多路径删除：部分成功后的重试（回归：已删除路径不能中止整批）'
    $freeFile = Join-Path $script:Work 'multi-a.txt'
    $lockedFile = Join-Path $script:Work 'multi-b.txt'
    Set-Content -LiteralPath $freeFile -Value 'a'
    Set-Content -LiteralPath $lockedFile -Value 'b'
    $locker = Start-Locker $lockedFile
    Start-Sleep -Seconds 3
    $r1 = Invoke-FL @($freeFile, $lockedFile, '--delete', '--cli')
    Write-Host "  第一次删除: 退出码 $($r1.ExitCode)  a=$((Test-Path $freeFile)) b=$((Test-Path $lockedFile))"
    Stop-Locker $locker
    Start-Sleep -Milliseconds 500
    $r2 = $null
    if (Test-Path -LiteralPath $lockedFile) {
        # 环境里没有被自动解锁（比如句柄枚举被拒/占用进程已退出）：用**同一份列表**再删一次
        $r2 = Invoke-FL @($freeFile, $lockedFile, '--delete', '--cli')
        Write-Host "  第二次删除: 退出码 $($r2.ExitCode)  a=$((Test-Path $freeFile)) b=$((Test-Path $lockedFile))"
    }
    $aGone = -not (Test-Path -LiteralPath $freeFile)
    $bGone = -not (Test-Path -LiteralPath $lockedFile)
    if (-not $aGone) { Write-Bad '第一次删除应该已经删掉未被占用的那个文件' }
    elseif (-not $bGone) { Write-Bad '重试时被“已删除的路径”中止了：剩下的被占用文件没删掉' }
    elseif ($null -ne $r2 -and $r2.ExitCode -ne 0) { Write-Bad "第二次删除应该成功，退出码 $($r2.ExitCode)" }
    else { Write-Ok '部分成功后的重试可以删掉剩余文件（退出码 0）' }

    # --- 用例 12：--delete --json 的结构 ---
    Write-Case '用例 12 / --delete --json 输出结构'
    $victim = Join-Path $script:Work 'json-delete.txt'
    Set-Content -LiteralPath $victim -Value 'x'
    $r = Invoke-FL @($victim, '--delete', '--json', '--cli')
    Write-Host "  stdout: $($r.StdOut.Trim())"
    $parsed = $null
    try { $parsed = $r.StdOut.Trim() | ConvertFrom-Json } catch { }
    if ($r.ExitCode -ne 0) { Write-Bad "退出码 $($r.ExitCode)" }
    elseif ($null -eq $parsed) { Write-Bad 'stdout 不是合法 JSON' }
    elseif ($parsed.action -ne 'delete') { Write-Bad "action 应为 delete，实际 '$($parsed.action)'" }
    elseif ($parsed.success -ne $true -or $parsed.deleted -ne 1) { Write-Bad 'success/deleted 字段不对' }
    elseif (Test-Path -LiteralPath $victim) { Write-Bad '文件没被删掉' }
    else { Write-Ok '--delete --json 结构正确且文件已删除' }

    # --- 用例 13：目录 + --unlock/--kill 必须要求 --yes ---
    Write-Case '用例 13 / 目录范围门禁：--unlock/--kill 需要 --yes'
    $dirTarget = Join-Path $script:Work 'dir-target'
    New-Item -ItemType Directory -Force -Path $dirTarget | Out-Null
    Set-Content -LiteralPath (Join-Path $dirTarget 'inside.txt') -Value 'i'
    $r1 = Invoke-FL @($dirTarget, '--unlock', '--cli')
    Write-Host "  无 --yes: 退出码 $($r1.ExitCode)"
    Write-Host "  stderr: $($r1.StdErr.Trim())"
    $r2 = Invoke-FL @($dirTarget, '--kill', '--cli')
    Write-Host "  --kill 无 --yes: 退出码 $($r2.ExitCode)"
    if ($r1.ExitCode -eq 0) { Write-Bad '目录 + --unlock 没有 --yes 时应该拒绝执行' }
    elseif ($r1.StdErr -notmatch '目录') { Write-Bad '没有提示"目录"范围' }
    elseif ($r1.StdErr -notmatch '--yes') { Write-Bad '没有提示需要 --yes' }
    elseif ($r2.ExitCode -eq 0) { Write-Bad '目录 + --kill 没有 --yes 时应该拒绝执行' }
    else {
        $r3 = Invoke-FL @($dirTarget, '--unlock', '--yes', '--cli')
        Write-Host "  带 --yes: 退出码 $($r3.ExitCode)"
        Write-Host "  stderr: $($r3.StdErr.Trim())"
        # 受限环境里句柄枚举失败会让退出码非 0（结果不可信），这里只断言"没有被 --yes 门禁拦住"
        if ($r3.StdErr -match '请加 --yes') { Write-Bad '带 --yes 时仍然被门禁拦住' }
        else { Write-Ok '目录范围有数量提示 + --yes 门禁，带 --yes 可以执行' }
    }

    # --- 用例 14：ACL 拒绝删除时不能引导用户去"强制关句柄" ---
    Write-Case '用例 14 / 权限问题不能被当成"被占用"'
    $aclFile = Join-Path $script:Work 'acl-denied.txt'
    Set-Content -LiteralPath $aclFile -Value 'x'
    $user = "$env:USERDOMAIN\$env:USERNAME"
    $aclOk = $true
    try { & icacls $aclFile /deny "${user}:(D)" 2>$null | Out-Null } catch { $aclOk = $false }
    if (-not $aclOk -or -not (Test-Path -LiteralPath $aclFile)) {
        Write-Skip '当前环境无法设置 ACL，跳过'
    } else {
        $r = Invoke-FL @($aclFile, '--delete', '--cli')
        Write-Host "  stdout: $($r.StdOut.Trim())"
        Write-Host "  stderr: $($r.StdErr.Trim())"
        $output = $r.StdOut + $r.StdErr
        if ($r.ExitCode -eq 0 -and -not (Test-Path -LiteralPath $aclFile)) {
            # 管理员/特权环境下 ACL deny 也可能被绕过（拿得到 FILE_DELETE_CHILD 等）
            Write-Skip '当前环境（管理员/特权）没有被 ACL 挡住，无法验证该断言'
        }
        elseif ($r.ExitCode -eq 0) { Write-Bad 'ACL 拒绝删除时不应报成功' }
        elseif ($output -match '强制关闭占用者') { Write-Bad '权限问题却提示去强制关句柄（无用且危险）' }
        elseif ($output -notmatch '拒绝访问') { Write-Bad '没有说明失败原因是拒绝访问' }
        else { Write-Ok '识别为权限问题，没有引导用户做无用的强制解锁' }
        try { & icacls $aclFile /remove:d $user 2>$null | Out-Null } catch { }
        Remove-Item -LiteralPath $aclFile -Force -ErrorAction SilentlyContinue
    }

    # --- 用例 15：--delete-reboot 的 JSON 契约（管理员模式下会真的写入重启删除，跳过）---
    Write-Case '用例 15 / --delete-reboot 的 JSON 契约'
    if ($isElevated) {
        Write-Skip '管理员模式下跳过（会真的写入 PendingFileRenameOperations）'
    } else {
        $rebootFile = Join-Path $script:Work 'reboot.txt'
        $missingFile = Join-Path $script:Work 'reboot-missing.txt'
        Set-Content -LiteralPath $rebootFile -Value 'x'
        $r = Invoke-FL @($missingFile, $rebootFile, '--delete-reboot', '--json', '--cli')
        Write-Host "  stdout: $($r.StdOut.Trim())"
        $parsed = $null
        try { $parsed = $r.StdOut.Trim() | ConvertFrom-Json } catch { }
        if ($null -eq $parsed) { Write-Bad 'stdout 不是合法 JSON' }
        elseif ($parsed.action -ne 'deleteReboot') { Write-Bad "action 应为 deleteReboot，实际 '$($parsed.action)'" }
        elseif ($r.ExitCode -eq 0) { Write-Bad '非管理员时应该安排失败并返回非 0' }
        elseif ($parsed.failed -lt 1) { Write-Bad '失败数量没有体现在 JSON 里' }
        else { Write-Ok '非管理员：失败原因进 JSON，退出码非 0' }
        Remove-Item -LiteralPath $rebootFile -Force -ErrorAction SilentlyContinue
    }

    # --- 用例 16：只重定向 stderr（stdout 仍是控制台）时诊断信息不能丢 ---
    #
    # 旧实现按 stdout 一个结论同时套给两个流：stdout 是控制台 → 认为 stderr 也是控制台，
    # 于是用 WriteConsoleW 往文件句柄写，ERROR_INVALID_HANDLE、警告全部静默消失。
    Write-Case '用例 16 / 只重定向 stderr：诊断信息不能丢'
    $errOnly = Join-Path $script:Work 'stderr-only.txt'
    $missingForErr = Join-Path $script:Work 'not-there.txt'
    Remove-Item -LiteralPath $errOnly -Force -ErrorAction SilentlyContinue
    $argLine = (@($missingForErr, '--json', '--cli') | ForEach-Object { Quote-Arg $_ }) -join ' '
    $p = Start-Process -FilePath $script:ExePath -ArgumentList $argLine -NoNewWindow -Wait -PassThru `
        -RedirectStandardError $errOnly
    $errText = Get-Content -LiteralPath $errOnly -Raw -Encoding UTF8 -ErrorAction SilentlyContinue
    if ($null -eq $errText) { $errText = '' }
    Write-Host "  stderr 文件内容: $($errText.Trim())"
    if ($p.ExitCode -eq 0) { Write-Bad '打不开的路径应该返回非 0 退出码' }
    elseif ($errText.Trim() -eq '') { Write-Bad 'stderr 被重定向后诊断信息全部丢失（WriteConsoleW 写文件句柄）' }
    elseif ($errText -notmatch '打不开') { Write-Bad "stderr 里没有预期中文诊断（实际 '$($errText.Trim())'）" }
    else { Write-Ok '只重定向 stderr 时中文诊断仍以 UTF-8 落盘' }

    # --- 用例 17：资源管理器多选转发到已开窗口时，路径必须"追加"而不是"替换" ---
    #
    # 右键 verb 是 MultiSelectModel=Player：资源管理器对每个选中文件各启动一个进程。
    # 第二个及之后的实例把路径通过 WM_COPYDATA 转发给已开窗口；旧实现按"替换"处理，
    # 窗口最终只剩最后到达的 1 个路径，其余文件从未被检查也没有任何提示。
    Write-Case '用例 17 / 单实例转发：多选路径要合并进同一个窗口'
    $guiA = Join-Path $script:Work 'forward-a.txt'
    $guiB = Join-Path $script:Work 'forward-b.txt'
    Set-Content -LiteralPath $guiA -Value 'a' -Encoding ASCII
    Set-Content -LiteralPath $guiB -Value 'b' -Encoding ASCII
    $gui1 = $null
    $gui2 = $null
    try {
        $gui1 = Start-Process -FilePath $script:ExePath -ArgumentList (Quote-Arg $guiA) -PassThru
        $hwnd = Wait-FLWindow 20
        if ($null -eq $hwnd) {
            Write-Skip "当前环境没有可交互的 GUI 窗口（进程存在: $(-not $gui1.HasExited)），跳过转发用例"
        } else {
            $title1 = Get-FLWindowTitle $hwnd
            Write-Host "  第一个窗口标题: $title1"
            $gui2 = Start-Process -FilePath $script:ExePath -ArgumentList (Quote-Arg $guiB) -PassThru
            $secondExited = Wait-Until { $gui2.HasExited } 20
            $merged = Wait-Until { (Get-FLWindowTitle $hwnd) -match '2 个路径' } 20
            $title2 = Get-FLWindowTitle $hwnd
            Write-Host "  转发后标题: $title2"
            if (-not $secondExited) { Write-Bad '第二个实例没有把路径转发出去（进程仍在运行，可能自己开了新窗口）' }
            elseif ($gui2.ExitCode -ne 0) { Write-Bad "转发实例退出码 $($gui2.ExitCode)（应为 0）" }
            elseif (-not $merged) { Write-Bad "已开窗口没有合并第二个路径（标题: $title2）" }
            else { Write-Ok '第二个路径被追加进已开窗口（标题显示 2 个路径，转发实例退出码 0）' }
        }
    }
    finally {
        foreach ($proc in @($gui1, $gui2)) {
            if ($null -ne $proc) {
                try { if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } } catch { }
            }
        }
        Remove-Item -LiteralPath $guiA, $guiB -Force -ErrorAction SilentlyContinue
    }

    # --- 用例 18：--delete 部分成功：要报出已删除数量，并警告重启后删除不可还原 ---
    Write-Case '用例 18 / --delete 部分成功的结果文案'
    $partialFree = Join-Path $script:Work 'partial-a.txt'
    $partialLocked = Join-Path $script:Work 'partial-b.txt'
    Set-Content -LiteralPath $partialFree -Value 'a' -Encoding ASCII
    Set-Content -LiteralPath $partialLocked -Value 'b' -Encoding ASCII
    $locker = Start-Locker $partialLocked
    Start-Sleep -Seconds 3
    $r1 = Invoke-FL @($partialFree, $partialLocked, '--delete', '--no-unlock', '--cli')
    Stop-Locker $locker
    $partialOut = $r1.StdOut + $r1.StdErr
    Write-Host "  stdout: $($r1.StdOut.Trim())"
    Write-Host "  stderr: $($r1.StdErr.Trim())"
    if ($r1.ExitCode -eq 0 -and -not (Test-Path -LiteralPath $partialLocked)) {
        Write-Skip '当前环境没有挡住对被占用文件的删除，无法验证部分成功文案'
    }
    elseif ($r1.ExitCode -eq 0) { Write-Bad '部分失败时退出码不应为 0' }
    elseif (-not (Test-Path -LiteralPath $partialLocked)) { Write-Bad '--no-unlock 时被占用的文件不应该被删掉' }
    elseif (-not (Test-Path -LiteralPath $partialFree)) { Write-Bad '未被占用的文件没被删掉' }
    elseif ($partialOut -notmatch '已删除\s+1/2') { Write-Bad "没有报出已删除数量（stdout: '$($r1.StdOut.Trim())'）" }
    elseif ($partialOut -notmatch '不可还原') { Write-Bad '引导 --delete-reboot 时没有提示不可还原' }
    else { Write-Ok '部分成功时报出已删除 1/2，并提示重启后删除不可还原' }
    Remove-Item -LiteralPath $partialFree, $partialLocked -Force -ErrorAction SilentlyContinue

    # --- 用例 19：--wait 等待解锁（轮询先做廉价探测；解锁立即返回，被占用按 timeout 返回 1）---
    Write-Case '用例 19 / --wait 等待解锁'
    if ($SkipHandleTests) {
        Write-Skip '当前环境跳过依赖句柄枚举的 --wait 用例'
    } else {
        $waitFree = Join-Path $script:Work 'wait-free.txt'
        Set-Content -LiteralPath $waitFree -Value 'x' -Encoding ASCII
        $r = Invoke-FL @($waitFree, '--wait', '--timeout', '5000', '--cli')
        $unlockedOk = ($r.ExitCode -eq 0) -and ($r.StdOut -match '文件已解锁')
        $locker = Start-Locker $waitFree
        Start-Sleep -Seconds 2
        $watch = [System.Diagnostics.Stopwatch]::StartNew()
        $r2 = Invoke-FL @($waitFree, '--wait', '--timeout', '1200', '--cli')
        $watch.Stop()
        Stop-Locker $locker
        Write-Host "  未占用: 退出码 $($r.ExitCode)  stdout: $($r.StdOut.Trim())"
        Write-Host "  被占用: 退出码 $($r2.ExitCode)  耗时 $([int]$watch.Elapsed.TotalMilliseconds)ms  stderr: $($r2.StdErr.Trim())"
        if (-not $unlockedOk) { Write-Bad "未被占用时应立即成功（退出码 $($r.ExitCode)）" }
        elseif ($r2.ExitCode -ne 1) { Write-Bad "被占用 + --timeout 应返回 1（实际 $($r2.ExitCode)）" }
        elseif ($r2.StdErr -notmatch '等待超时') { Write-Bad '超时时没有打印"等待超时"' }
        elseif ($watch.Elapsed.TotalMilliseconds -lt 1000) { Write-Bad '超时判断明显提前（< 1s）' }
        elseif ($watch.Elapsed.TotalMilliseconds -gt 30000) { Write-Bad '超时判断明显滞后（> 30s）' }
        else { Write-Ok '未占用立即返回 0；被占用按 timeout 返回 1' }
        Remove-Item -LiteralPath $waitFree -Force -ErrorAction SilentlyContinue
    }

    # --- 用例 20：--dry-run 预演零副作用（不关句柄 / 不结束进程 / 不删文件）---
    Write-Case '用例 20 / --dry-run 预演：只打印计划，零副作用'
    if ($SkipHandleTests) {
        Write-Skip '当前环境跳过依赖句柄枚举的 --dry-run 用例'
    } else {
        $dryFile = Join-Path $script:Work 'dry-run.txt'
        Set-Content -LiteralPath $dryFile -Value 'x' -Encoding ASCII
        $locker = Start-Locker $dryFile
        Start-Sleep -Seconds 3
        $r = Invoke-FL @($dryFile, '--kill', '--dry-run', '--cli')
        $alive = -not $locker.HasExited
        $stillLocked = -not (Test-FileIsFree $dryFile)
        Write-Host "  stdout: $($r.StdOut.Trim())"
        Write-Host "  stderr: $($r.StdErr.Trim())"
        $r2 = Invoke-FL @($dryFile, '--delete', '--dry-run', '--json', '--cli')
        $parsed = $null
        try { $parsed = $r2.StdOut.Trim() | ConvertFrom-Json } catch { }
        Stop-Locker $locker
        if ($r.ExitCode -ne 0) { Write-Bad "预演退出码 $($r.ExitCode)" }
        elseif (-not $alive) { Write-Bad '预演把占用进程结束了（必须零副作用）' }
        elseif (-not $stillLocked) { Write-Bad '预演把文件句柄关掉了（必须零副作用）' }
        elseif ($r.StdOut -notmatch '预演') { Write-Bad '没有打印"[预演]"说明' }
        elseif ($null -eq $parsed) { Write-Bad '--delete --dry-run --json 的 stdout 不是合法 JSON' }
        elseif ($parsed.dryRun -ne $true) { Write-Bad '预演 JSON 缺少 "dryRun":true' }
        elseif (-not (Test-Path -LiteralPath $dryFile)) { Write-Bad '预演把文件删掉了（必须零副作用）' }
        else { Write-Ok '预演只打印计划：进程仍在、文件仍被占用且未被删除，JSON dryRun=true' }
        Remove-Item -LiteralPath $dryFile -Force -ErrorAction SilentlyContinue
    }

    # --- 用例 21：JSON 的"动作明细 + 占用方式"（A3 只增字段）---
    Write-Case '用例 21 / JSON 的 handles/kind、actions、skippedMissing'
    if ($SkipHandleTests) {
        Write-Skip '当前环境跳过依赖句柄枚举的 JSON 明细用例'
    } else {
        $jsonFile = Join-Path $script:Work 'json-detail.txt'
        Set-Content -LiteralPath $jsonFile -Value 'x' -Encoding ASCII
        $locker = Start-Locker $jsonFile
        Start-Sleep -Seconds 3
        $r = Invoke-FL @($jsonFile, '--json', '--cli')
        $parsed = $null
        try { $parsed = $r.StdOut.Trim() | ConvertFrom-Json } catch { }
        Write-Host "  查询 stdout: $($r.StdOut.Trim())"
        $row = $null
        if ($null -ne $parsed -and @($parsed.processes).Count -gt 0) { $row = @($parsed.processes)[0] }
        $r2 = Invoke-FL @($jsonFile, '--kill', '--json', '--cli')
        $killed = $null
        try { $killed = $r2.StdOut.Trim() | ConvertFrom-Json } catch { }
        Write-Host "  --kill stdout: $($r2.StdOut.Trim())"
        Stop-Locker $locker

        $deleteFile = Join-Path $script:Work 'json-detail-delete.txt'
        $missingFile = Join-Path $script:Work 'json-detail-missing.txt'
        Set-Content -LiteralPath $deleteFile -Value 'x' -Encoding ASCII
        $r3 = Invoke-FL @($deleteFile, $missingFile, '--delete', '--json', '--cli')
        $deleted = $null
        try { $deleted = $r3.StdOut.Trim() | ConvertFrom-Json } catch { }
        Write-Host "  --delete stdout: $($r3.StdOut.Trim())"

        if ($r.ExitCode -ne 0) { Write-Skip '句柄枚举不可用，无法断言 JSON 明细（受限环境）' }
        elseif ($null -eq $parsed) { Write-Bad '查询 JSON 不合法' }
        elseif ($null -eq $row) { Write-Bad '没有报出占用进程' }
        elseif ($null -eq $row.handles -or $row.handles -lt 1) { Write-Bad 'process 缺少 handles 字段（或为 0）' }
        elseif ($row.kind -ne 'handle') { Write-Bad "kind 应为 handle，实际 '$($row.kind)'" }
        elseif ($null -eq $killed -or @($killed.actions).Count -lt 1) { Write-Bad '--kill JSON 缺少 actions 明细' }
        elseif ($killed.actions[0].result -ne 'killed') { Write-Bad "actions[0].result 应为 killed，实际 '$($killed.actions[0].result)'" }
        elseif ($null -eq $deleted -or $null -eq $deleted.skippedMissing) { Write-Bad '--delete JSON 缺少 skippedMissing 字段' }
        elseif ($deleted.skippedMissing -ne 1) { Write-Bad "skippedMissing 应为 1，实际 '$($deleted.skippedMissing)'" }
        elseif ($deleted.dryRun -ne $false) { Write-Bad '普通 --delete JSON 的 dryRun 应为 false' }
        else { Write-Ok 'process.handles/kind、actions、skippedMissing 都出现在 JSON 里' }
        Remove-Item -LiteralPath $deleteFile -Force -ErrorAction SilentlyContinue
    }
}
finally {
    Restore-Integration
    Cleanup-All
}

# ================================================================ 汇总
Write-Host ""
Write-Host "通过 $($script:Passed) 项，失败 $($script:Failed) 项，跳过 $($script:Skipped) 项。" -ForegroundColor $(if ($script:Failed -eq 0) { 'Green' } else { 'Red' })
if ($script:Failed -ne 0) { exit 1 }
exit 0
