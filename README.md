# FileLocksmith 独立版

**[English](README.en.md)** · [下载](https://github.com/U707T/FileLocksmith-Standalone/releases) · [更新日志](CHANGELOG.md) · [详细文档](docs/details-zh.md)

[![ci](https://github.com/U707T/FileLocksmith-Standalone/actions/workflows/ci.yml/badge.svg)](https://github.com/U707T/FileLocksmith-Standalone/actions/workflows/ci.yml)
[![release](https://img.shields.io/github/v/release/U707T/FileLocksmith-Standalone?include_prereleases)](https://github.com/U707T/FileLocksmith-Standalone/releases)

「谁在占用这个文件？」—— 把 PowerToys 的 FileLocksmith 抽成**单文件 exe**：
能查占用者、能结束进程、能强制解锁、能删除。约 550 KB，只用系统 DLL
（不需要 PowerToys / Windows App SDK / .NET / VC++ 运行时）。

## 快速开始

**图形界面**：从 Release 下载 `FileLocksmith-x64.exe` → 双击 → 把文件/文件夹**拖进窗口**
（也可以拖到 exe 图标上，或右键菜单）。

**命令行**（常用）：

| 命令 | 作用 |
| --- | --- |
| `FileLocksmith.exe report.docx` | 列出占用者 |
| `FileLocksmith.exe report.docx --json` | JSON 输出（脚本友好，stdout 只有一行 JSON；错误信息一律走 stderr） |
| `FileLocksmith.exe report.docx --unlock` | 强制解锁：关句柄，**不结束进程**（关闭前会复核句柄没被系统复用） |
| `FileLocksmith.exe report.docx --kill` | 结束占用进程（结束前会核对 PID 的镜像路径与创建时间，避免 PID 复用杀错） |
| `FileLocksmith.exe app.lnk --kill` | 结束该程序的**所有运行实例**及其子进程（Chrome / VS Code 这种一主多子；同名 exe 的其它实例也会一起结束） |
| `FileLocksmith.exe report.docx --delete` | 删除（进回收站；被占用时先单独确认再解锁） |
| `FileLocksmith.exe report.docx --delete --no-unlock` | 同上，但绝不自动去关占用者的句柄 |
| `FileLocksmith.exe report.docx --kill --dry-run` | **预演**：只打印会结束哪些进程/关哪些句柄/哪些路径删不掉，**不执行任何动作**（零副作用） |
| `FileLocksmith.exe --register` | 添加资源管理器右键菜单（HKCU，不需要管理员） |

> 路径是**目录**时，占用检测会递归匹配其下所有文件。因此 `--unlock` / `--kill` 对目录会作用于
> "该目录下所有文件"的句柄/进程 —— 这种用法必须额外加 `--yes`，否则只提示受影响范围、不执行。
>
> 退出码：`0` 成功；`1` 失败或部分失败（查询/枚举失败、有路径压根没被检查、动作被拒/失败都会返回 1）。

全部参数见 `FileLocksmith.exe --help`。

## 功能

- 占用者列表：进程 / PID / 用户 / 占用方式（`句柄 ×N` 还是 `模块映射`）/ 文件，支持多选与右键菜单；
- **点击列头排序**（同一列再点切换升/降序；排序列会显示箭头，重扫后保持，选中项按 PID 保持）；
- **粘贴路径（Ctrl+V / 文件 → 从剪贴板粘贴路径）**：构建日志、资源管理器「复制为路径」、聊天文本里的路径
  可以一次贴进来追加检查（按行拆分，兼容外层引号；也可以直接贴单个路径）；
- **检查内容可见**：多路径时副标题显示「首个路径（等 N 个路径）」、悬停看完整列表，
  「文件 → 查看检查内容…」列出全部；打不开的路径不再只有一个数字，状态栏给示例，
  「文件 → 查看未检查的路径…」列出完整清单；
- **帮助 → 复制诊断信息**：一键把版本/系统/管理员/集成状态 + 当前检查路径与结果计数写进剪贴板（反馈问题时直接粘）；
- `强制解锁`：关掉别人的文件句柄而不结束进程（有风险确认，只对选中的进程生效；关闭前逐个复核对象，
  句柄数值被系统复用/已失效的会被跳过而不是误关）；
- `删除文件`：最多三道确认（删除 → 强制关句柄 → 重启后删除），被占用的文件也能删；
  **多条路径逐条删除**：一条失败不会中止其余路径，删完之后重试也只处理仍然存在的文件；
- 拖入 `.lnk` / `.exe`：展开该程序的**所有运行实例**及其子进程，一键全部结束（`.lnk` 的启动参数
  不参与匹配，所以同名 exe 的多个实例会一起结束；列表里用 PID 区分）；
- 右键菜单 +「发送到」入口；**管理员模式下拖放同样可用**（2.0.4 起）；右键「打开进程所在位置」
  可直接定位占用进程自己的 exe（与「打开检查的文件位置」区分）；
- 破坏性动作的结果（结束了几个 / 关了几个句柄 / 删了几个）会显示在状态栏，不会被紧接着的重扫状态覆盖；
- **扫描中关窗会先确认一次**，并说明"要等这一轮扫描结束才退出"（不会再像以前那样窗口消失、进程还在跑）；
- 记住窗口位置/大小与列宽；保存的位置如果落在已拔掉的显示器上会自动回到默认位置；
- 无设置文件、无日志、无遥测。

## 系统要求

Windows 10 / 11 x64（按 API 声明支持 Win7 SP1 起）；实测 Windows 10 22H2 与 Server 2022；无运行依赖。

## 自己编译

```bat
build-msvc.bat        :: Windows + VS 2022
```
```bash
# Linux 交叉编译（就是产出 Release 里 mingw 版的方式）
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=toolchain-mingw.cmake -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

## 本地自测（与 CI 同一套 21 个用例）

```powershell
# 从仓库根执行；产物在 build\Release\ 或 dist\（仓库里不放 exe）
pwsh -ExecutionPolicy Bypass -File tools\run-local-tests.ps1 -Exe .\build\Release\FileLocksmith.exe
```

## 已知限制

- 非管理员看不到/动不了部分系统进程（界面有「以管理员身份重启」）；
- 强制解锁 ≈「不结束程序直接拔 U 盘」：占用者之后可能报错、崩溃或丢未保存的数据 —— 有确认，但请自行判断；
- 结束进程 = 强杀，没有「保存数据」的优雅退出；
- 图形界面没有自动化测试（CI 只覆盖命令行与核心逻辑），拖放/按钮类问题请提 issue；
- 扫描期间关闭窗口会先弹一次确认，确认后仍要等这一轮扫描收尾（最长可能几十秒，进程多/模块多时更明显），
  窗口会先消失；本版不支持中途取消（`NtQueryObject` 挂死只能靠结束线程兜底，提前取消更容易踩未定义行为）；
- 8.3 短路径（含 `~1` 的写法）可能匹配不到占用者，请用完整长路径（拖放/右键菜单给的都是长路径）。

## 更多

原理（句柄枚举 + 反挂起）、目录结构、兼容性依据、CI 细节、完整测试清单 → **[详细文档](docs/details-zh.md)**。

衍生自 Microsoft PowerToys（MIT，见 `LICENSE-PowerToys-MIT.txt`），完整许可见 `LICENSE`。
