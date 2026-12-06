# FileLocksmith 独立版 — 详细文档

> 这是**详细版**（原理 / 目录结构 / 兼容性依据 / CI 细节 / 完整测试清单）。
> 简单入口：[README.md](../README.md) · English: [README.en.md](../README.en.md)

[![ci](https://github.com/U707T/FileLocksmith-Standalone/actions/workflows/ci.yml/badge.svg)](https://github.com/U707T/FileLocksmith-Standalone/actions/workflows/ci.yml)
[![release](https://img.shields.io/github/v/release/U707T/FileLocksmith-Standalone?include_prereleases)](https://github.com/U707T/FileLocksmith-Standalone/releases)

把 PowerToys 里的 **FileLocksmith**（"什么正在占用这个文件？"）单独抽出来，做成一个
**约 550 KB 的单文件 exe**，不依赖 PowerToys、不依赖 Windows App SDK、不依赖 .NET。

- 源码基线：`microsoft/PowerToys` `main` @ `ccdd9b1`（2026-10-10）
- 产物：`dist/FileLocksmith.exe`（x64，PE32+，只依赖系统自带的 DLL）
- 授权：MIT（衍生自微软 PowerToys，见 `LICENSE-PowerToys-MIT.txt`）

---

## 1. 结论：能不能抽出来？

**能，而且核心部分几乎是零成本的。** 原模块由 6 个子工程组成，真正的"功能"和"分发壳"是分开的：

| 子工程 | 作用 | 抽离处理 |
| --- | --- | --- |
| `FileLocksmithLibInterop`（`FileLocksmith.cpp` / `NtdllBase` / `NtdllExtensions` / `NativeMethods`） | **核心算法**：枚举全系统句柄 → 匹配文件内核路径 → 反查进程/用户 | ✅ 保留（剥掉 `pch.h` 里的 C++/WinRT 依赖，`FILELOCKSMITH_LIB_STATIC` 那条分支本来就不需要它；2.0.3 又在并发细节上做了加固，见第 2 节） |
| `FileLocksmithCLI` | 命令行前端 | ✅ 保留设计，重写：去掉 spdlog、PowerToys 遥测、C++/WinRT json，改自带参数解析 + 手写 JSON |
| `FileLocksmithUI`（WinUI 3 + Windows App SDK） | 图形界面 | ✅ 保留功能，界面换成 **Win32 原生控件**（ListView + 按钮 + 拖放），彻底摆脱 Windows App SDK |
| `FileLocksmithExt`（`IExplorerCommand` 外壳扩展 DLL） | 右键菜单 | ❌ 去掉，改用 **HKCU 注册表 verb**（无需 MSIX、无需管理员、无需注册 DLL） |
| `FileLocksmithContextMenu`（稀疏包 `AppxManifest.xml`） | Win11 一级右键菜单 | ❌ 去掉（见第 6 节：要复刻它就必须做 MSIX 打包） |
| `FileLocksmithLib`（`Settings` / `Trace` / `IPC` / `Constants`） | 模块设置、遥测、UI 间通信 | ❌ 去掉：遥测不需要、GPO 不需要、设置文件不需要；IPC 用自实现的"单实例 + `WM_COPYDATA`"替代 |

**真正的技术内核只有约 400 行 C++**（`NtdllExtensions` 里的句柄枚举 + 反挂起保护），
其余全是 PowerToys 的基础设施（日志、设置、遥测、打包、UI 框架）。
所以"抽出来做 exe"是个很划算的重构。

---

## 2. 核心原理（保留原设计，未改语义）

1. `NtQuerySystemInformation(SystemExtendedHandleInformation)` 拿到全系统句柄表；
2. 逐个 `DuplicateHandle` 到本进程，用 `NtQueryObject(ObjectTypeInformation)` 判断类型是不是 `File`；
3. 是文件就用 `NtQueryObject(ObjectNameInformation)` 拿到**内核路径**（`\Device\HarddiskVolume3\...`）；
4. `CreateFileW(path, ...)` 打开用户给的路径，同样取内核路径，做**归一化匹配**（目录还会做前缀匹配，于是"某个目录被占用"也能查出来）；
5. 反过来枚举进程（`SystemProcessInformation`）+ 各进程加载的模块（`EnumProcessModules`），模块被占用也算；
6. `OpenProcessToken` + `LookupAccountSid` 拿到占用者用户名。

**关键保护（机制保留，2.0.3 起加固）**：第 3 步的 `NtQueryObject` 在个别句柄上会永久卡死，且没有超时参数。
原实现把这一轮循环丢到独立线程里跑，主线程每 200 ms 检查进度；如果 200 ms 内进度没增长，
就 `TerminateThread` 干掉它并跳过该句柄继续。这是这个工具能在真有问题的机器上跑完的原因，
**不要为了"优雅"把它删掉**。

配套加固（2.0.3）：既然这条路径上会杀线程，工作线程就**不允许写任何共享容器** —— 进程句柄表改成
"起线程前一次性打开（有序 POD 数组 + 只读二分查找）"，结果向量预留容量避开扩容重分配窗口；
`NtQueryObject` 名字缓冲区不足（超长路径）时换局部缓冲区重试，不再静默漏句柄。

---

## 3. 目录结构

```
FileLocksmith-Standalone/
├── CMakeLists.txt              # MSVC / MinGW 通用构建脚本
├── VERSION                     # 版本号单一来源（CI 用它决定 Release tag）
├── CHANGELOG.md
├── toolchain-mingw.cmake       # Linux 交叉编译到 Windows x64 用
├── build-msvc.bat              # Windows 上一键编译（VS 2022 + CMake）
├── .github/workflows/ci.yml    # CI：Windows(MSVC) + Linux(MinGW) 编译，功能自测，自动发 Release
├── README.md
├── LICENSE / LICENSE-PowerToys-MIT.txt
├── res/
│   ├── app.manifest            # ComCtl32 v6、DPI 感知、asInvoker
│   ├── app.ico                 # 复用原版图标
│   ├── version.h.in            # 由 CMake 按 VERSION 生成 version.h（C++ 与 .rc 共用）
│   └── resource.rc             # 图标 + 清单 + 版本信息
├── src/
│   ├── win_common.h            # 公共头 + MinGW 需要的 NT 兼容定义 + load_proc（GetProcAddress 中转）
│   ├── ntdll_base.{h,cpp}      # ntdll 函数指针封装
│   ├── ntdll_extensions.{h,cpp}# 句柄/进程/用户枚举（源自 PowerToys；含反挂起 + 2.0.3 并发加固）
│   ├── file_locksmith.{h,cpp}  # 匹配/解锁/删除等动作（源自 PowerToys 的 find_locks）
│   ├── process_result.h        # 结果结构（源自 PowerToys）
│   ├── app_utils.{h,cpp}       # 控制台/提权/结束进程等 Win32 工具
│   ├── cli.{h,cpp}             # 命令行模式
│   ├── gui.h                   # 图形界面对外入口（gui::run）
│   ├── gui_internal.h          # GUI 内部共享声明：常量、UiState、各文件函数
│   ├── gui_chrome.cpp          # 窗口/控件/布局/字体与 DPI/菜单/图标/状态栏
│   ├── gui_search.cpp          # 扫描线程、路径收集、结果填充
│   ├── gui_actions.cpp         # 结束/解锁/删除/定位/复制/文件对话框
│   ├── gui_main.cpp            # 窗口过程与程序入口
│   ├── ui_state.{h,cpp}        # 窗口位置/大小、列宽持久化（HKCU\Software\FileLocksmith\Ui）
│   ├── shell_integration.{h,cpp} # 资源管理器集成：右键菜单注册 / 「发送到」快捷方式（CLI 与 GUI 共用）
│   └── main.cpp                # 入口：自动决定命令行还是图形界面
└── dist/FileLocksmith.exe      # 本地构建产物（被 .gitignore 忽略，仓库不放二进制）
```

> 想直接拿 exe：到 [Releases](https://github.com/U707T/FileLocksmith-Standalone/releases) 下载
> `FileLocksmith-x64.exe`（CI 用 MSVC 编译，已在 Windows runner 上跑过真实占用检测自测）。

---

## 4. 怎么用

### 图形界面
- 直接双击 `FileLocksmith.exe`；把文件/文件夹**拖进窗口**或**拖到 exe 图标上**；
- **拖入应用快捷方式（.lnk）或 exe**：自动解析出目标程序，把它的**所有运行实例及其子进程**
  列出来，`全部结束` 一次收干净 —— 适合 Chrome / VS Code 这种一主多子的程序。
  注意 `.lnk` 不记录"这次启动对应哪个实例"，启动参数也不参与匹配，所以**同名 exe 的多个实例会被
  一起列出、一起结束**（列表里用 PID 区分）；
- `删除文件` 按钮 —— **最多三道确认**：
  1. 确认删除：逐条列出路径（文件夹会标注"里面的内容会一起删除"），说明进回收站、
     以及"该驱动器禁用回收站时会变成永久删除"；
  2. 若因占用失败 → 单独确认"是否强制关闭占用者的句柄"，**列出将被影响的进程**并写明风险
     （可能报错/崩溃/丢数据，且不会结束进程），不想动它们可以改走「结束进程」；
  3. 仍失败 → 再问一次"是否安排重启后删除"，点明不可还原；

- **「工具」菜单里一键开关资源管理器右键菜单**（勾选项的状态就是当前状态），
  还能添加「发送到」入口、打开「发送到」文件夹；要查的路径用「文件」菜单里的
  **检查文件…（Ctrl+O）/ 检查文件夹…** 加进来，或者用 **从剪贴板粘贴路径（Ctrl+V）**：
  构建日志、资源管理器「复制为路径」、聊天文本里的路径可以一次贴进来（按行拆分、兼容外层引号，
  也支持分号分隔；粘贴是**追加**到当前检查，不是替换）；
- **结果列表**：**进程 / PID / 用户 / 占用方式 / 文件**（进程带图标；「占用方式」区分`句柄 ×N`与`模块映射`）；
  **点击列头可排序**（同一列再点切换升/降序，表头显示箭头；重扫后保持排序，选中项按 PID 保持）；
  **多选**（Ctrl / Shift）后可批量结束、批量定位；**右键菜单**可结束 / 打开检查的文件位置 /
  **打开进程所在位置**（定位占用进程自己的 exe，与"被检查文件"区分）/ 复制进程路径 / 复制 PID / 复制整行 / 全选；
- **检查内容与未检查路径可见**：多路径时副标题只显示「首个路径（等 N 个路径）」，鼠标悬停看完整列表，
  「文件 → 查看检查内容…」列出全部；打不开、实际没被检查的路径，状态栏会给出 1–2 个示例，
  「文件 → 查看未检查的路径…」列出完整清单；
- **按钮分两组**：左边是"对结果的动作"（结束进程 / 全部结束 / 强制解锁 / 删除检查的文件…，都有确认框），
  右边是查看类（重新检查 / 打开所在位置）；**悬停任意按钮会显示它到底做什么**（三个危险动作的区别写在那里）；
- 快捷键：`F5` 重新检查、`Delete` 结束选中的进程、`Ctrl+C` 复制整行、`Ctrl+A` 全选、`Ctrl+O` 检查文件、
  `Ctrl+V` 粘贴路径、`Ctrl+Shift+O` 追加文件；
- 列表里选中进程 → `结束进程`；`全部结束` 一键清理；`强制解锁` → 关句柄不杀进程（见第 5 节）；
  双击某行 → 在资源管理器中定位该文件；没选中时相关按钮是灰的；
- 扫描时会显示已用秒数；**扫描中关窗会先确认一次**（说明"要等这一轮扫描结束才退出"），
  窗口位置/大小（含最大化）与列宽会记住；
 - 「帮助 → 关于」里能看到系统版本、是否管理员、右键菜单与「发送到」的当前状态；
 - 「帮助 → 复制诊断信息」把这些环境信息 + 当前检查的路径/结果计数一次性写进剪贴板（反馈问题时直接粘，B5）；
- 权限不够（系统进程看不到/杀不掉）时点 `以管理员身份重启`。

### 命令行
```powershell
FileLocksmith.exe report.docx               # 文本列出占用者
FileLocksmith.exe report.docx --json        # JSON 输出（方便脚本处理；错误信息一律走 stderr）
FileLocksmith.exe report.docx --unlock      # 强制解除占用（关句柄，不结束进程；关闭前会复核句柄）
FileLocksmith.exe app.lnk --kill            # 拖动快捷方式：结束该程序的所有运行实例（含子进程）
FileLocksmith.exe report.docx --delete      # 删除文件（进回收站；被占用时先解除占用再删）
FileLocksmith.exe report.docx --delete --no-unlock  # 同上，但绝不自动去关占用者的句柄
FileLocksmith.exe locked.sys --delete-reboot # 安排重启后删除（需要管理员）
FileLocksmith.exe C:\build --kill --yes     # 结束所有占用该目录的进程（目录必须显式 --yes）
FileLocksmith.exe setup.exe --wait --timeout 60000   # 等文件解锁，最多 60 秒
FileLocksmith.exe report.docx --kill --dry-run       # 预演：只打印会结束谁，不执行（零副作用）
FileLocksmith.exe report.docx --delete --dry-run --json   # 预演删除计划（JSON 带 "dryRun":true）
FileLocksmith.exe --elevate report.docx     # 提权后重开
FileLocksmith.exe --register                # 添加右键菜单项（仅当前用户 HKCU）
FileLocksmith.exe --unregister              # 移除右键菜单项
FileLocksmith.exe --sendto                  # 加到「发送到」菜单（Win11 一级菜单可见）
```

**目录 = 递归**：路径是目录时，占用检测会匹配目录下所有文件。`--unlock` / `--kill` 因此会作用于
"该目录下所有文件"的句柄/进程，这两个动作对目录必须先加 `--yes`，否则只打印受影响范围并拒绝执行。

**退出码**：`0` 成功；`1` 失败或部分失败（查询/枚举失败、有路径压根没被检查、动作被拒/失败都会返回 1），方便脚本判断。

**`--dry-run` 预演**：配合 `--unlock` / `--kill` / `--delete` / `--delete-reboot` 使用，只打印"会关哪些 PID 的句柄 /
会结束哪些进程 / 哪些路径能删、哪些删不掉及原因"，**不做任何动作**（不关句柄、不结束进程、不删除文件）。
与真动作共用同一套复核/身份校验，因此结论一致。预演本身成功返回 0；查询阶段的警告（例如路径打不开）仍按 1。
预演对目录**不需要 `--yes`**（零副作用，正好用来先看范围）。

### 拖入的语义

**拖放 / 打开方式 / 命令行传参 = 新的一次检查**：会清空上一次的路径与结果再扫描（只想看新的那个文件时最顺手）。
想同时查多个路径时，用「文件 → **追加文件到当前检查…（Ctrl+Shift+O）**」或 **Ctrl+V 粘贴路径**
（两者都是追加），也可以一次多选后一起拖进来。

### 拖不进去？看这里

拖放失效几乎都是这两类原因，2.0.4 已经把管理员模式下的拖放**显式放行**：

| 现象 | 原因 | 怎么办 |
| --- | --- | --- |
| 拖到窗口上没反应（鼠标显示禁止） | 程序**以管理员身份运行**时，Windows 默认禁止从中完整性进程（资源管理器）拖放到提权窗口（UIPI）。2.0.4 起提权窗口会放行 `WM_DROPFILES` / `WM_COPYDATA` / `0x0049` 三个消息，传统拖放路径应当正常工作 | 若仍拖不进来（个别系统 / 策略组合）：用「文件 → 检查文件…（Ctrl+O）/ 检查文件夹…」，或改用命令行传路径 |
| 拖到 exe 图标 / 快捷方式上没反应 | 已有的那个窗口是管理员权限时，转发路径（`WM_COPYDATA`）同样会被 UIPI 拦掉；1.2.1 之前是静默退出 | 2.0.4 起提权窗口也放行了 `WM_COPYDATA`：能送进去就直接出现在已有窗口里；送不进去才自己另开一个窗口显示结果 |

> **为什么别的软件（VS Code、Notepad++ 这类）提权后拖放救不回来？** 它们走的是 OLE drag-drop
> （`RegisterDragDrop`），UIPI 拦在 OLE 层，消息过滤无能为力；本程序走的是传统
> `DragAcceptFiles` + `WM_DROPFILES`，拦在**消息层**，可以显式放行 —— 这就是差距所在。
> 放行的只是消息通道：结束进程 / 强制解锁 / 删除这些破坏性操作仍然逐次弹窗确认，不做任何静默动作。

另外：**窗口任意位置**都能接（列表、按钮、状态栏区域都注册了拖放）；如果查询已经在跑，
拖进来的新文件会排队，等这轮结果回来立刻重查，不会被丢掉。

**模式是怎么决定的**：带任一 CLI 开关，或者父进程有控制台（即在 cmd/PowerShell 里运行）
→ 命令行模式；否则（双击、右键"打开方式"、右键菜单）→ 图形界面。
所以从资源管理器启动永远不会闪黑框。

JSON 输出**只走 stdout**（警告、进度、"已强制关闭 N 个句柄"这类说明全部走 stderr），
所以可以直接 `| ConvertFrom-Json`。`unresolved` 是"打不开、没被检查"的路径；
`handles` / `kind` 表示这个进程是"持有 N 个文件句柄"还是只有"模块映射"（`kind` 为 `handle` / `module`）；
`actions` 是逐 PID 的动作明细（`closed` / `killed` / `skipped` / `failed` + 原因），
脚本可以据此区分"被系统关键进程保护跳过"和"结束/关闭失败"；`dryRun` 在普通查询/动作里为 `false`：

```json
{"processes":[{"pid":1234,"name":"foo.exe","user":"me","handles":2,"kind":"handle","files":["C:\\x\\y.txt"]}],
 "unresolved":[],
 "handlesQueryOk":true,"processesQueryOk":true,"closedHandles":0,"failedHandles":0,
 "killedProcesses":0,"failedProcesses":0,"skippedProcesses":0,"dryRun":false,
 "actions":[{"pid":1234,"result":"killed","reason":""}]}
```

`handlesQueryOk` / `processesQueryOk` 为 `false` 时表示枚举失败（结果不可信，可试 `--elevate`）——
这正是本工具刻意区分"查不到"和"没有占用"的地方，脚本应据此决定是否相信空列表。
`--delete` 的 JSON 形如
`{"action":"delete","paths":2,"skippedMissing":0,"scheduledReboot":false,"dryRun":false,"success":true,"deleted":2,"failed":0,"failures":[]}`，
`skippedMissing` 是"删除前就已经不存在、因此跳过"的路径数；
`--delete-reboot` 则 `action` 为 `deleteReboot`、`scheduledReboot` 为 `true`。

**`--dry-run` 的 JSON** 是独立结构（新开关，只描述"计划"，不写 `success`/`deleted` 这类"已经发生"的字段）：

```json
{"dryRun":true,
 "actions":[{"action":"unlock","pid":1234,"name":"foo.exe","handles":2,"closable":2,"stale":0,"unverifiable":0,"result":"closable","reason":"复核通过，会关掉这些句柄"},
            {"action":"kill","pid":1234,"name":"foo.exe","result":"ok","reason":"可以结束"}],
 "delete":[{"path":"C:\\x\\y.txt","verdict":"blocked","message":"被占用：真动作会先询问并强制关闭占用者的句柄"}],
 "skippedMissing":0}
```

`verdict` 取值：`deletable`（预计能删）/ `blocked`（被占用，真动作会先确认再强制关句柄）/
`failed`（权限、只读属性或映射，预计删不掉）/ `missing`（本来就不存在）。

> ⚠️ **PowerShell 用户注意**：这个 exe 是 Windows 子系统（为了双击不闪黑框），
> PowerShell 7 会把它判定为图形程序 —— `& .\FileLocksmith.exe f.txt --json` 这种写法
> **不会等待、也不会把输出装进变量**（`$LASTEXITCODE` 为空）。要拿输出请改用：
>
> ```powershell
> $json = & cmd /c 'FileLocksmith.exe "f.txt" --json'      # 用 cmd 包一层
> # 或
> Start-Process FileLocksmith.exe -ArgumentList 'f.txt','--json' -Wait -RedirectStandardOutput out.json
> ```
>
> `cmd.exe` 里直接用则没有这个问题（cmd 一律等待子进程）。

---

## 5. 强制解除占用（`--unlock` / 「强制解锁」按钮）

不结束进程，直接把**别的进程持有的、指向该文件的文件句柄**关掉，于是锁被释放。

**原理**：

```cpp
// 复制句柄的同时，把源进程里的那个句柄关掉
DuplicateHandle(hProcess, (HANDLE)remoteHandle, GetCurrentProcess(),
                &duplicate, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
```

需要对该进程有 `PROCESS_DUP_HANDLE` 权限 —— 自己启动的进程普通权限即可，系统进程要管理员。

**关闭前会复核句柄（2.5.0 起）**：句柄数值会被系统复用。如果扫描之后目标进程自己关掉了那个句柄、
数值又被分配给了别的对象，直接按数值关就会关错东西。所以现在每条句柄都会先**单独复制一份引用**、
用 `NtQueryObject` 取出对象名，与扫描时记录的内核路径比对：

- 一致 → 才执行 `DUPLICATE_CLOSE_SOURCE` 关掉源句柄；
- 不一致 / 复制失败（句柄已失效）→ 跳过，计入"已失效/已被复用，跳过"，**不关任何东西**。

代价是每条句柄多两次系统调用；收益是"锁早就释放了/数值被复用了"这种情况不会误伤别的程序。

**能做到什么 / 做不到什么**：

| 情况 | 结果 |
| --- | --- |
| 进程持有文件句柄（读写文件、日志、数据库文件） | ✅ 可以解除 |
| 文件被当成 DLL/EXE **映射**进进程（进程列表里有，但句柄数是 0） | ❌ 没有句柄可关，只能结束进程（界面会提示） |
| 系统进程（需要管理员） | ⚠️ 非管理员会失败并给出错误码，用 `--elevate` 或界面上的「以管理员身份重启」 |

**风险（务必知道）**：

- 关掉别人的句柄 ≈ "不结束程序就直接拔 U 盘"：那个程序之后再访问该句柄会报错，
  严重时崩溃、丢未保存的数据。界面有二次确认并写明这一点；命令行不会替你确认。
- 有些程序会立刻重新打开文件（杀毒、索引服务、同步盘），解锁可能只是暂时的。
- 只对"文件句柄"有效，改动不了别的进程的内存/映射。

**推荐顺序**：`--unlock`（最轻）→ 不行再 `--kill`（结束进程）→ 还不行就说明是映射占用或权限不足。

两个可以组合：`--unlock --kill` 会先尝试关句柄，仍然占用才结束进程。

## 6. 系统要求与兼容性

| 项 | 说明 |
| --- | --- |
| 目标版本 | `_WIN32_WINNT=0x0601`（Windows 7 SP1 起），PE 子系统版本 6.0 |
| **Windows 10** | **支持**。用到的 API 全是 Win7 就有的：`NtQuerySystemInformation`(class 64)、`NtQueryObject`、`DuplicateHandle`、`EnumProcessModules`、`LookupAccountSid`、`OpenProcessToken`；manifest 里声明了 Win8.1/Win10/Win11 的 `supportedOS` GUID |
| Windows 11 | 支持 |
| 架构 | x64（ARM64 设备走 x64 模拟；也可自行用 llvm-mingw 编 ARM64） |
| 运行依赖 | 无。静态链接 CRT，不需要 .NET / Windows App SDK / VC++ 运行时 |
| 实测环境 | Windows Server 2022（10.0.20348，CI 每个版本都跑）+ **Windows 10 22H2（10.0.19045）真机**（2026-10-10，v2.0.4，一键自测 11/11 全过）；`--version` 会打印它所在系统的版本号 |

> CI 已经**不再提供 Windows 10 的 runner**（`windows-2019` 已下线，只剩 Server 2022/2025 和 Win11-ARM），
> 所以"适配 Win10"的依据是：目标版本/子系统版本声明 + 只用 Win7 起的 API + manifest 兼容性声明 +
> **真机验证**（2026-10-10 在 Windows 10 22H2 上跑通 `tools\run-local-tests.ps1` 当时那 11 个用例），
> 并且 CI 会守住 PE/manifest 那几条（`Smoke test` 里断言 PE 机器类型、子系统版本、supportedOS GUID）。
> 真机若在 Win10 上出问题，`--version` 的输出（含系统版本）可以直接贴进 issue。

## 7. 自己编译

### Windows + Visual Studio 2022（推荐，产出 x64）
```bat
build-msvc.bat
:: 或手动
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```
关键点（都已在 `CMakeLists.txt` 里配好）：
- `/utf-8`：`cli.cpp` / `gui.cpp` 里的中文界面字符串是 UTF-8 编码，不加这个 MSVC 会按 GBK 解析；
- `UNICODE` + `_UNICODE`：否则 `ListView_SetItemText` 这类宏会展开成 ANSI 版本；
- `/ENTRY:mainCRTStartup` + `WIN32` 子系统：既能当 GUI 用（双击不闪控制台），又能当 CLI 用；
- `/MT` + `/MANIFEST:NO`：静态链接 CRT（不依赖 VC++ 运行时），并关掉链接器自动生成的
  manifest（我们在 `res/resource.rc` 里已经嵌了完整的一份，否则 CVTRES 会报重复资源）。

### Linux 交叉编译（本仓库就是这么产出 `dist/` 里那个 exe 的）
```bash
sudo apt install g++-mingw-w64-x86-64
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=toolchain-mingw.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
# 产物：build/FileLocksmith.exe（-static，单文件，不依赖 libstdc++/libwinpthread）
```

编译 ARM64 版本：把工具链换成 `llvm-mingw`（`aarch64-w64-mingw32-g++`）即可，源码无需改动。

---

## 8. 关于右键菜单（和原版的最大差别）

**怎么开、怎么关**：打开 exe → 菜单栏「**工具 → 资源管理器右键菜单**」，勾选状态就是当前状态；
再点一次就是关闭。命令行对应 `--register` / `--unregister`。
另外「工具 → 添加到「发送到」菜单」会在 `%APPDATA%\Microsoft\Windows\SendTo` 放一个快捷方式 ——
Win11 的「发送到」在**一级菜单**里，比传统 verb 少点一步。

- 写入的是 `HKCU\Software\Classes\...`（传统 verb），**只影响当前用户、不需要管理员**：
  - `*\shell\FileLocksmith` —— 任意文件
  - `Directory\shell\FileLocksmith` —— 文件夹
  - `Drive\shell\FileLocksmith` —— 驱动器
  - `Directory\Background\shell\FileLocksmith` —— 目录空白处（命令用 `%V` 取当前目录）
- Windows 10 直接可见；**Windows 11 需要点"显示更多选项"（Shift+F10）**才会出现在经典菜单里。
- PowerToys 原版能出现在 Win11 **一级菜单**，靠的是 `IExplorerCommand` + **稀疏 MSIX 包**
  （`FileLocksmithContextMenu/AppxManifest.xml`）。那条路的代价是：
  必须打包签名、必须安装包、必须部署外壳扩展 DLL——一个裸 exe 做不到，
  而且 `IExplorerCommand` 不允许"单文件绿色分发"。想要一级菜单就只能做 MSIX。
- 另一个零成本的替代方案：给 exe 建快捷方式放到 `%APPDATA%\Microsoft\Windows\SendTo`，
  然后在"发送到"里使用。

---

## 9. 体积与依赖对比

| | 原版模块 | 本独立版 |
| --- | --- | --- |
| 界面框架 | WinUI 3 / Windows App SDK（按官方配置是 **self-contained** 部署，运行时几十 MB 起） | Win32 原生控件（系统自带） |
| 运行依赖 | Windows App SDK 运行时、VC++ 运行时、MSIX 外壳扩展 | 仅系统 DLL（kernel32/user32/shell32/advapi32/comctl32），不需要 VC++ 运行时 |
| 分发 | 安装包 + 签名 + 注册外壳扩展 | 单个 exe，拷走就能用 |
| 进程间通信 | 命名管道/临时文件 + 两个进程 | 单实例 + `WM_COPYDATA` |

---

## 10. 已知限制

1. **提权才能看全**：非管理员下，部分系统级进程的句柄 `OpenProcess`/`DuplicateHandle` 会失败，
   结果会偏少。程序启动时会尝试开启 `SeDebugPrivilege`，但不是万能药；界面上有"以管理员身份重启"。
2. **`TerminateThread` 是有意为之**：见第 2 节。它是"不安全的"API，但在 `NtQueryObject` 卡死时
   没有别的办法，原版 PowerToys 就是这么做的。2.0.3 已把"工作线程会碰到的共享状态"压到最小
   （进程句柄预开只读 + 结果向量预留容量），但仍有一个 Windows 固有性质躲不掉：
   线程被杀的那一刻若正持着堆锁，后续内存分配可能阻塞 —— 这是该机制的已知代价。
3. **枚举有开销**：每次查询要遍历全系统句柄表，**并且为了查出"被当成 DLL/EXE 加载"的情况，
   还会对每个进程枚举模块**（`EnumProcessModules` + 逐个取模块路径）。进程多、模块多的机器上可能几秒
   （GUI 里放在后台线程，不会卡界面；2.0.3 起 `--wait` 的轮询会跳过模块枚举，只有判定"解锁"时才完整查一次）。
4. **结束进程 = `TerminateProcess`**：没有"保存数据"的优雅退出，界面上有二次确认。
   「强制解锁」同样有副作用（关别人的句柄），见第 5 节。
5. **图形界面没有自动化测试**：CI 只覆盖命令行与核心逻辑（真机端到端），
   按钮点击、拖放、列表交互这些只能靠手点 —— 「打开所在位置」按钮的 ID 串位 bug 就是这么漏出去的，
   1.1.0 已修（见 CHANGELOG）。
6. **不写配置文件**：没有设置文件、没有日志、没有遥测（这也是它能缩到几百 KB 的原因）。
   唯一持久化的数据是窗口位置/大小与列宽，存在 `HKCU\Software\FileLocksmith\Ui`（`ui_state`），
   删掉它不影响任何功能。
7. **搜索状态机还没有单元测试**：`start_search` / 过期结果丢弃 / 排队重扫这套逻辑目前埋在 GUI 里，
   只能靠时序推演和手点验证 —— 2.0.1 的拖放死锁正是这里漏了一次状态复位造成的
   （编译器与 CI 都抓不到）。计划把它抽成纯函数（输入：新请求/结果到达，输出：是否渲染/是否重扫）
   并加进 CI 用例。
8. **运行时验证**：开发沙箱是 Linux(aarch64)，编不出也跑不了 Windows 程序，所以真机验证
   由两处承担 —— CI 的 `windows-2022` job（21 个端到端用例）与真机一键自测
   （2026-10-10 在 Windows 10 22H2 上跑通当时那套 11 个用例）。GUI 窗口的交互（点击、拖放）两者都覆盖不到，
   有问题请提 issue。
9. **扫描期间关闭窗口要等扫描收尾**：2.4.0 起后台线程由主线程 `join()` 回收（避免线程跨 CRT 析构），
   代价是扫描中关窗后进程会继续跑到这一轮结束（进程多/模块多时可能几十秒）。2.6.0 起关窗前会先弹一次
   确认并说明"要等这一轮结束才退出"，但**没有做"可中途取消"** —— `NtQueryObject` 的卡死只能靠跳杀线程处理，
   提前取消反而更容易踩到未定义行为。
10. **8.3 短路径（含 `~1`）可能匹配不到占用者**：占用匹配用的是内核路径字符串，而经 `~1` 短名打开的
    路径可能拿不到同样的名字。资源管理器拖入、右键菜单、正常手输都是长路径；如果你从脚本/环境变量
    （例如某些机器上的 `%TEMP%`）拿到短路径，请用长路径再试。测试脚本自己会先把工作目录展开成长路径。

---

## 11. CI 与发布

`.github/workflows/ci.yml` 在 push 到 `main` 后自动跑：

| Job | 环境 | 干什么 |
| --- | --- | --- |
| `build-msvc` | `windows-2022` | CMake + VS 2022 编译 x64 → PE/manifest 冒烟断言 → **功能自测** → 上传 `FileLocksmith-x64.exe` |
| `build-mingw` | `ubuntu-latest` | MinGW-w64 交叉编译 → **产物冒烟断言**（x64 / GUI 子系统 6.0 / manifest GUID / 版本资源）→ 上传 `FileLocksmith-x64-mingw.exe` |
| `release` | `ubuntu-latest` | 若 `VERSION` 对应的 tag 还不存在 → 创建 Release 并附上两个 exe；tag 已存在时检查 Release 附件是否齐全，不齐全直接失败 |

**功能自测是真的端到端验证**，用例只有一份：`tools/run-local-tests.ps1`，CI 直接调用它
（`-Exe out\FileLocksmith-x64.exe`），本地和 CI 不会再各写一套断言。一共 **21 个用例**：

1. `--version` 正常、退出码 0；
2. 检出占用者（本进程用 `FileShare::None` 独占打开临时文件 → 断言输出里有该 PID）；
3. `--kill` 结束占用进程；
4. 结束后重新查询：退出码 0、合法 JSON、`processes` 为空、`handlesQueryOk` 为 true（空输出/崩溃也算失败）；
5. `--unlock` 关句柄但不结束进程（断言文件能打开了、进程还活着）；
6. `--json` 的 stdout 只剩一行合法 JSON（`已强制关闭 …` 这类说明全在 stderr）；
7. `--json` + 未知选项：退出码非 0、stdout 为空、错误在 stderr；
8. 右键菜单 4 处注册 / 移除（含 `%V` 与 `%1`、命令行指向被测 exe、退出码）；
9. 「发送到」快捷方式创建（走 IShellLink COM）；
10. 快捷方式 → 展开该程序的所有运行实例 → 全部结束（含子进程，并用 PID 区分同名实例，核对 PID 复用防护没有误杀）；
11. **多路径删除**：一条成功一条被占用 → 用同一份列表重试必须能删掉剩下的（回归：已删除路径不能中止整批）；
12. `--delete --json` 输出结构（`action/success/deleted/failed/failures`）；
13. 目录 + `--unlock/--kill` 的 `--yes` 门禁；
14. 权限（ACL 拒绝）导致的删除失败**不能**被引导成"强制关句柄"；
15. `--delete-reboot` 的 JSON 契约（非管理员下失败原因进 JSON；管理员模式跳过，避免真的写重启删除）；
16. 只重定向 stderr 时中文诊断不能丢（UTF-8 落盘）；
17. 资源管理器多选转发：已开窗口把后续路径**追加**进同一个检查（标题显示 2 个路径、转发实例退出码 0；无交互桌面的环境跳过）；
18. `--delete` 部分成功：文本模式报出"已删除 X/N"，并提示 `--delete-reboot` 是重启后永久删除、不可还原；
19. `--wait`：未占用时立即返回 0；被占用时按 `--timeout` 返回 1（轮询先做廉价占用探测，不再每 200ms 全量枚举句柄表）；
20. `--dry-run` 预演**零副作用**：占用进程仍在、文件仍被占用、文件未被删除，输出含"[预演]"，`--delete --dry-run --json` 带 `"dryRun":true`；
21. JSON 只增字段：`process.handles`/`kind`、顶层 `actions`（含 result）、`--delete` 的 `skippedMissing`/`dryRun`。

另有 `--version` 与 manifest / PE 兼容性断言（MSVC 与 MinGW 两个产物各一套，子系统版本严格 6.0）。

发版流程（与本工作区其他项目一致）：

```bash
# 1. 改版本号（唯一来源）
echo "2.6.0" > VERSION          # 带 -rc 后缀（如 2.6.0-rc1）会自动发成 prerelease
# 2. CHANGELOG.md 顶部加一段
# 3. 推送 → CI 全绿 → 自动创建 Release
git add -A && git commit -m "chore: 发布 2.6.0" && git push origin main
```

tag 已存在时 `release` job 不会重发；但它会校验已有 Release 的两个附件，缺附件会**变红**而不是静默跳过。

## 12. 怎么测试

### 一键自测（与 CI 同一套用例）

```powershell
# 从仓库根执行；产物在 build\Release\ 或 dist\（仓库里不放 exe）
pwsh -File tools\run-local-tests.ps1 -Exe .\build\Release\FileLocksmith.exe
# 若报 "SecurityError: …未进行数字签名"（执行策略为 AllSigned），给这次运行放行：
pwsh -ExecutionPolicy Bypass -File tools\run-local-tests.ps1 -Exe .\build\Release\FileLocksmith.exe
# Windows PowerShell 5.1 也行：
powershell -ExecutionPolicy Bypass -File tools\run-local-tests.ps1 -Exe .\dist\FileLocksmith.exe
```

脚本会自己造"被独占占用的文件"、起测试进程、跑 **21 个用例**（与 CI 同一份脚本），最后打印通过/失败/跳过数；
全部通过退出码 0，有失败退出码 1。它只动自己起的测试进程和 `%TEMP%\fl-local-test`（或 `-WorkDir` 指定的目录）；
右键菜单与「发送到」快捷方式是**先备份、跑完恢复**：原本没装就删掉，原本装了（哪怕指向别的 exe）就写回原值。

> ⚠️ 建议不要用管理员权限跑这个脚本：一是没必要，二是提权后能检测到/能结束的进程范围会变大，
> 部分"权限不足"的预期会变样（脚本会自动跳过"重启后删除"那条用例，避免真的写入系统重启删除列表）。
>
> 只有句柄枚举被环境策略拒绝的受限终端才需要 `-SkipHandleTests` / `-SkipIntegrationTests`
> （前者跳过"需要枚举系统句柄"的用例，后者跳过写 HKCU / 「发送到」的用例）；**CI 不带这两个开关**。

### 手工验证清单

命令行（cmd，`FileLocksmith-x64.exe` 换成你的路径）：

| 步骤 | 命令 | 期望 |
| --- | --- | --- |
| 造一个被占用的文件 | `powershell -NoProfile -Command "$f=[IO.File]::Open('D:\test\locked.txt','Open','ReadWrite','None'); Read-Host '占用中，按回车释放'"` | 窗口挂着不关 |
| 检出占用者 | `FileLocksmith-x64.exe D:\test\locked.txt` | 表格里出现那个 powershell 的 PID |
| 结束占用者 | `FileLocksmith-x64.exe D:\test\locked.txt --kill` | 打印"已结束进程 …"，占用窗口消失 |
| 强制解锁 | 重新造占用后 `FileLocksmith-x64.exe D:\test\locked.txt --unlock` | 打印"已强制关闭 1/1 个文件句柄"，**占用窗口还活着**，文件能打开了 |
| 等待解锁 | `FileLocksmith-x64.exe D:\test\locked.txt --wait --timeout 30000` | 你在另一个窗口按回车释放后，它打印"文件已解锁"；不释放则 30 秒后超时 |
| 无效路径 | `FileLocksmith-x64.exe D:\nope.txt` | 警告 + "没有任何路径被成功检查"（不能说"没有占用"） |
| 脚本友好 | `FileLocksmith-x64.exe D:\test\locked.txt --json \| ConvertFrom-Json` | 能解析成功，说明 stdout 里只有 JSON |
| 预演 | 造占用后 `FileLocksmith-x64.exe D:\test\locked.txt --kill --dry-run` | 打印"[预演] …会结束哪些进程"，**占用进程仍活着、文件仍被占用**（零副作用） |
| 提权 | `FileLocksmith-x64.exe --elevate D:\test\locked.txt` | UAC → 新控制台窗口，且"管理员权限: 是" |

图形界面：

- 双击 exe → 把文件**拖到列表区域**（重点：1.2.1 之前这里没反应）、拖到按钮上、拖到状态栏上都要能接；
- 拖到 **exe 图标 / 快捷方式**上：已有窗口的话应该合并到同一个窗口，没开的话新开一个；
- **管理员模式（2.0.4 起应可用）**：右键 exe →「以管理员身份运行」，再拖文件进窗口应能接住；
  保持该窗口打开，把第二个文件拖到 exe 图标上应合并进已有窗口（而不是新开）；
  若无效请回报系统版本 —— 退路是「文件 → 检查文件…」；
- 「文件 → 检查文件…（Ctrl+O）/ 检查文件夹…」能选多选文件；
- **粘贴路径（Ctrl+V）**：把一行或多行路径（也可带引号）复制到剪贴板，在窗口里按 Ctrl+V，
  应追加进当前检查；贴进非路径文本时应提示"没有可识别的路径"而不是崩溃；
- **列头排序（B1）**：选结果多的场景点各列列头，行应按该列排序、表头显示升降序箭头，
  再点同一列切换方向；排序后原来选中的进程仍处于选中状态；
- **检查内容可见（B2）**：多选 2+ 个路径后，副标题应显示「首个路径（等 N 个路径）」，
  悬停副标题能看到完整列表；「文件 → 查看检查内容…」列出全部；把 1 个不存在的路径混进检查，
  状态栏应给出该路径示例，「文件 → 查看未检查的路径…」列出完整清单；
- **复制诊断信息（B5）**：「帮助 → 复制诊断信息」后状态栏提示"已复制"，粘到记事本应含版本/系统/管理员/
  集成状态与当前路径、结果计数；
- **扫描中关窗（B4）**：拖入一堆路径趁"正在扫描…"未结束时点关闭 → 应弹一条确认说明
  "要等这一轮扫描结束才退出"；点「否」窗口保留，点「是」窗口消失但进程稍后才退出；
- **右键菜单（B6）**：结果行右键应有「打开检查的文件位置」与「打开进程所在位置」两项且行为不同
  （前者定位被检查的文件，后者在资源管理器里选中该进程的 exe）；
- **资源管理器多选**：选中 2 个文件右键 →「什么正在占用这个文件？」，2 个路径都应该出现在**同一个窗口**里
  （标题显示"2 个路径"）；资源管理器按 `MultiSelectModel=Player` 每个文件起一个进程，后续实例把路径
  **追加**进已开窗口。再右键一个文件也会追加，想重新开始一次检查请用拖放 /「检查文件…」（替换语义）；
- 「工具 → 资源管理器右键菜单」勾上后，去资源管理器右键验证（Win10 在一级菜单，Win11 在"显示更多选项"）；
- **悬停按钮**：三个危险动作（结束进程 / 全部结束 / 强制解锁 / 删除检查的文件…）各自弹出说明，
  内容要能区分开；「强制解锁」在没有文件句柄时应该是**灰的**；
- **头部与空态**：图标清晰、标题半粗、副标题灰色；未检查时列表中央有提示文字，
  查完没有占用时提示变成「没有进程占用这些文件」；把文件拖到**提示文字**上也要能接住；
- **高 DPI**：Windows 设置里把缩放调到 150%/200%（或换到另一块不同缩放的屏），
  字体、按钮、行列宽应整体变大且不被裁切，窗口缩到最小也不该挤掉右侧按钮；
- **标题栏**：勾一个文件时应显示文件名；正在扫描时按钮应全部变灰（重新检查除外）；
- 选中进程 → `结束进程` / `强制解锁`（后者会弹风险确认）；
- 「帮助 → 关于」能看到系统版本、是否管理员、两个集成的状态；
- 有第二块屏且缩放比不同的话，把窗口拖过去，字体和布局应该跟着变（1.2.1 修复）。

### 反馈问题时请带上

1. `FileLocksmith-x64.exe --version` 的完整输出（含系统版本与是否管理员），
   或者 GUI「帮助 → 复制诊断信息」粘贴出来的内容（2.6.0 起）；
2. 你执行的完整命令 / 在界面上点的按钮；
3. 看到的现象（报错文字、截图）；
4. 如果是一键脚本失败，直接把脚本输出的**全部内容**贴出来。

## 13. 许可

衍生自 Microsoft PowerToys（MIT License，Copyright (c) Microsoft Corporation），
完整许可证见 `LICENSE-PowerToys-MIT.txt`。保留原版权声明即可自由用于商业/非商业项目。
