// FileLocksmith standalone - command line interface
// Portions derived from Microsoft PowerToys (MIT License, (c) Microsoft Corporation).
#include "cli.h"
#include "app_utils.h"
#include "file_locksmith.h"
#include "shell_integration.h"

#include <version.h>

namespace
{
    constexpr wchar_t ProductName[] = L"FileLocksmith";

    std::wstring product_version()
    {
        return app::to_wstring(FL_VERSION_STRING) + L" (standalone extraction of PowerToys FileLocksmith)";
    }

    std::wstring usage()
    {
        std::wstring text;
        text += L"FileLocksmith - 查看/结束正在占用文件的进程\n";
        text += L"版本 " + app::to_wstring(FL_VERSION_STRING) + L"，由 PowerToys FileLocksmith 模块独立提取而来\n\n";
        text += L"用法: FileLocksmith.exe [选项] <文件或目录> [更多路径...]\n\n";
        text += L"选项:\n";
        text += L"  --json             以 JSON 输出结果（诊断信息一律走 stderr）\n";
        text += L"  --kill             结束所有占用这些文件的进程\n";
        text += L"  --unlock           强制解除占用（关闭别的进程持有的文件句柄，不结束进程）\n";
        text += L"  --wait             等待直到文件被解锁\n";
        text += L"  --timeout <毫秒>   --wait 的超时时间\n";
        text += L"  --gui              强制打开图形界面\n";
        text += L"  --cli              强制使用命令行模式\n";
        text += L"  --elevate          以管理员身份重新启动\n";
        text += L"  --register         添加右键菜单项（仅当前用户）\n";
        text += L"  --unregister       移除右键菜单项\n";
        text += L"  --sendto           加到「发送到」菜单（Win11 一级右键菜单可见）\n";
        text += L"  --delete           删除这些路径（进回收站；被占用时先解除占用再重试）\n";
        text += L"  --no-unlock        配合 --delete：不要自动强制关闭占用者的句柄，失败就失败\n";
        text += L"  --delete-reboot    安排重启后删除（不进回收站，需要管理员）\n";
        text += L"  --yes              允许对目录执行 --unlock / --kill（会递归作用于目录下所有文件）\n";
        text += L"  --dry-run          配合 --unlock / --kill / --delete 使用：只打印会做什么，不执行任何动作\n";
        text += L"                     （预演零副作用：不关句柄、不结束进程、不删除文件）\n";
        text += L"  --version          显示版本\n";
        text += L"  -h, --help         显示本帮助\n\n";
        text += L"退出码: 0 = 成功；1 = 失败或部分失败（查询失败、动作被拒/失败都会返回 1）。\n";
        text += L"注意: 路径是目录时，占用检测会递归匹配其下所有文件；因此 --unlock / --kill\n";
        text += L"      对目录会作用于该目录下所有文件的句柄/进程，需要额外加 --yes。\n";
        return text;
    }

    std::wstring json_escape(const std::wstring& text)
    {
        std::wstring result;
        result.reserve(text.size() + 8);
        for (wchar_t ch : text)
        {
            switch (ch)
            {
            case L'"': result += L"\\\""; break;
            case L'\\': result += L"\\\\"; break;
            case L'\b': result += L"\\b"; break;
            case L'\f': result += L"\\f"; break;
            case L'\n': result += L"\\n"; break;
            case L'\r': result += L"\\r"; break;
            case L'\t': result += L"\\t"; break;
            default:
                if (ch < 0x20)
                {
                    const wchar_t* hex = L"0123456789abcdef";
                    result += L"\\u";
                    result.push_back(hex[(static_cast<unsigned>(ch) >> 12) & 0xF]);
                    result.push_back(hex[(static_cast<unsigned>(ch) >> 8) & 0xF]);
                    result.push_back(hex[(static_cast<unsigned>(ch) >> 4) & 0xF]);
                    result.push_back(hex[static_cast<unsigned>(ch) & 0xF]);
                }
                else
                {
                    result.push_back(ch);
                }
            }
        }
        return result;
    }

    // 会随动作变化的统计：脚本可以据此判断"真的关掉/结束了几个、失败几个"。
    // 2.6.0 起动作明细（逐 PID 的 result/reason）也在这里收集，序列化进 JSON 的 "actions"。
    struct ActionRecord
    {
        DWORD pid = 0;
        std::wstring result;   // closed / killed / skipped / failed / unverifiable / closable / stale
        std::wstring reason;
    };

    struct ActionStats
    {
        bool handles_query_ok = true;
        bool processes_query_ok = true;
        size_t closed_handles = 0;
        size_t failed_handles = 0;
        size_t killed_processes = 0;
        size_t failed_processes = 0;
        size_t skipped_processes = 0;
        bool dry_run = false;
        std::vector<ActionRecord> actions;
    };

    std::wstring to_json(const std::vector<ProcessResult>& results, const std::vector<std::wstring>& unresolved,
                         const std::vector<LockedHandle>& handles, const ActionStats& stats)
    {
        // 每个进程"怎么占用的"：句柄数 > 0 是句柄，0 说明只是模块映射（文件被当成 DLL/EXE 加载）。
        // 与 GUI 的"占用方式"列共用同一个算法（count_handles_by_pid）。
        const std::map<DWORD, int> handle_counts = count_handles_by_pid(handles);

        std::wstring out = L"{\"processes\":[";
        bool first_process = true;
        for (const auto& result : results)
        {
            if (!first_process)
            {
                out += L',';
            }
            first_process = false;

            const int handle_count = handle_counts.count(result.pid) != 0 ? handle_counts.at(result.pid) : 0;

            out += L"{\"pid\":" + std::to_wstring(result.pid);
            out += L",\"name\":\"" + json_escape(result.name) + L"\"";
            out += L",\"user\":\"" + json_escape(result.user) + L"\"";
            out += L",\"handles\":" + std::to_wstring(handle_count);
            out += L",\"kind\":\"" + std::wstring(handle_count > 0 ? L"handle" : L"module") + L"\"";
            out += L",\"files\":[";
            bool first_file = true;
            for (const auto& file : result.files)
            {
                if (!first_file)
                {
                    out += L',';
                }
                first_file = false;
                out += L"\"" + json_escape(file) + L"\"";
            }
            out += L"]}";
        }
        out += L"],\"unresolved\":[";
        bool first_unresolved = true;
        for (const auto& path : unresolved)
        {
            if (!first_unresolved)
            {
                out += L',';
            }
            first_unresolved = false;
            out += L"\"" + json_escape(path) + L"\"";
        }
        out += L"]";
        // 只增字段，保持向后兼容：老脚本忽略新字段也照常工作。
        out += L",\"handlesQueryOk\":" + std::wstring(stats.handles_query_ok ? L"true" : L"false");
        out += L",\"processesQueryOk\":" + std::wstring(stats.processes_query_ok ? L"true" : L"false");
        out += L",\"closedHandles\":" + std::to_wstring(stats.closed_handles);
        out += L",\"failedHandles\":" + std::to_wstring(stats.failed_handles);
        out += L",\"killedProcesses\":" + std::to_wstring(stats.killed_processes);
        out += L",\"failedProcesses\":" + std::to_wstring(stats.failed_processes);
        out += L",\"skippedProcesses\":" + std::to_wstring(stats.skipped_processes);
        out += L",\"dryRun\":" + std::wstring(stats.dry_run ? L"true" : L"false");
        // 动作明细：区分"被系统关键进程保护跳过"与"结束/关闭失败"（只增字段）。
        out += L",\"actions\":[";
        bool first_action = true;
        for (const auto& action : stats.actions)
        {
            if (!first_action)
            {
                out += L',';
            }
            first_action = false;
            out += L"{\"pid\":" + std::to_wstring(action.pid) +
                   L",\"result\":\"" + json_escape(action.result) +
                   L"\",\"reason\":\"" + json_escape(action.reason) + L"\"}";
        }
        out += L"]}";
        return out;
    }

    std::wstring to_text(const std::vector<ProcessResult>& results, bool any_path_checked)
    {
        if (results.empty())
        {
            // 一个路径都没查成功的时候，说"没有占用"是误导
            return any_path_checked ? L"没有找到占用该文件的进程。\n"
                                    : L"没有任何路径被成功检查（见上面的警告）。\n";
        }

        std::wstring out = L"PID\t用户\t进程\n";
        for (const auto& result : results)
        {
            out += std::to_wstring(result.pid) + L"\t" + result.user + L"\t" + result.name + L"\n";
        }
        return out;
    }

    bool is_directory_path(const std::wstring& path)
    {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    }

    // ------------------------------------------------------------------
    //  资源管理器集成（实现见 shell_integration.cpp，GUI 走同一套）
    // ------------------------------------------------------------------
    int register_context_menu()
    {
        if (!shell_integration::install_context_menu())
        {
            app::err(L"写入注册表失败。\n");
            return 1;
        }

        app::out(L"已添加右键菜单项（文件 / 文件夹 / 驱动器 / 目录空白处，仅当前用户）。\n"
                 L"提示: Windows 11 要在“显示更多选项”(Shift+F10) 里查看；\n"
                 L"      想出现在 Win11 一级菜单，可以再加 --sendto 装到「发送到」里。\n");
        return 0;
    }

    int unregister_context_menu()
    {
        if (!shell_integration::uninstall_context_menu())
        {
            app::err(L"移除右键菜单项失败。\n");
            return 1;
        }

        app::out(L"已移除右键菜单项。\n");
        return 0;
    }

    int install_sendto()
    {
        if (!shell_integration::install_sendto_shortcut())
        {
            app::err(L"创建「发送到」快捷方式失败。\n");
            return 1;
        }

        app::out(L"已添加到「发送到」菜单: " + shell_integration::sendto_folder() + L"\n");
        return 0;
    }

    // 全部开关只有这一份名单：既给"是不是命令行模式"判断用（is_cli_flag），
    // 也给"未知开关要报错"用。以前解析链里另有一份隐式名单，加开关时漏掉一处，
    // 就会出现"模式判断和解析行为不一致"。
    constexpr const wchar_t* kKnownFlags[] = {
        L"--json", L"--kill", L"--unlock", L"--wait", L"--timeout",
        L"--sendto", L"--delete", L"--delete-reboot", L"--no-unlock", L"--yes",
        L"--dry-run", L"--help", L"-h", L"--version", L"--cli", L"--gui",
        L"--register", L"--unregister", L"--elevate",
    };

    bool is_known_flag(const std::wstring& arg)
    {
        for (const auto* flag : kKnownFlags)
        {
            if (arg == flag)
            {
                return true;
            }
        }
        return false;
    }

    bool is_cli_flag(const std::wstring& arg)
    {
        // --gui 不算：它的作用就是"别进命令行模式"
        return arg != L"--gui" && is_known_flag(arg);
    }
}

namespace cli
{
    bool has_cli_arguments(const std::vector<std::wstring>& args)
    {
        for (const auto& arg : args)
        {
            if (is_cli_flag(arg))
            {
                return true;
            }
        }
        return false;
    }
}

int cli_main(const std::vector<std::wstring>& args)
{
    bool json_output = false;
    bool kill = false;
    bool unlock = false;
    bool wait = false;
    bool elevate = false;
    bool delete_files = false;
    bool delete_reboot = false;
    bool no_unlock = false;
    bool assume_yes = false;
    bool dry_run = false;
    int timeout_ms = -1;
    std::vector<std::wstring> paths;

    for (size_t i = 0; i < args.size(); ++i)
    {
        const auto& arg = args[i];
        if (arg == L"--json")
        {
            json_output = true;
        }
        else if (arg == L"--kill")
        {
            kill = true;
        }
        else if (arg == L"--unlock")
        {
            unlock = true;
        }
        else if (arg == L"--wait")
        {
            wait = true;
        }
        else if (arg == L"--elevate")
        {
            elevate = true;
        }
        else if (arg == L"--delete")
        {
            delete_files = true;
        }
        else if (arg == L"--delete-reboot")
        {
            delete_reboot = true;
        }
        else if (arg == L"--no-unlock")
        {
            no_unlock = true;
        }
        else if (arg == L"--yes")
        {
            assume_yes = true;
        }
        else if (arg == L"--dry-run")
        {
            dry_run = true;
        }
        else if (arg == L"--timeout")
        {
            if (i + 1 >= args.size())
            {
                app::err(L"错误: --timeout 需要一个参数。\n");
                return 1;
            }
            try
            {
                timeout_ms = std::stoi(args[++i]);
            }
            catch (...)
            {
                app::err(L"错误: --timeout 的值无效。\n");
                return 1;
            }
        }
        else if (arg == L"--help" || arg == L"-h")
        {
            app::out(usage());
            return 0;
        }
        else if (arg == L"--version")
        {
            app::out(std::wstring(ProductName) + L" " + product_version() + L"\n");
            app::out(L"运行环境: " + app::os_friendly_name() + L" (" + app::os_version_string() + L")\n");
            app::out(std::wstring(L"管理员权限: ") + (app::is_process_elevated() ? L"是" : L"否") + L"\n");
            return 0;
        }
        else if (arg == L"--register")
        {
            return register_context_menu();
        }
        else if (arg == L"--unregister")
        {
            return unregister_context_menu();
        }
        else if (arg == L"--sendto")
        {
            return install_sendto();
        }
        else if (arg == L"--cli" || arg == L"--gui")
        {
            // Handled by main().
        }
        else if (!arg.empty() && arg[0] == L'-')
        {
            // 未知开关不再悄悄当成路径：`--jsoon` 这种笔误以前会变成"打不开这个文件"，
            // 让人一头雾水。现在直接报错退出（并且走 stderr：--json 时 stdout 必须干净）。
            app::err(L"错误: 未知选项 " + arg + L"\n\n" + usage());
            return 1;
        }
        else
        {
            paths.push_back(arg);
        }
    }

    if (elevate)
    {
        if (app::is_process_elevated())
        {
            app::out(L"当前已经是管理员权限。\n");
            return 0;
        }
        // 提权后要执行的是同一件事：只摘掉 --elevate，其余开关全部保留
        std::vector<std::wstring> new_args;
        for (const auto& arg : args)
        {
            if (arg != L"--elevate")
            {
                new_args.push_back(arg);
            }
        }
        if (new_args.empty())
        {
            new_args.push_back(L"--gui");
        }
        else
        {
            // 提权后的进程拿不到原来的控制台：补 --cli 让它自己开一个窗口回显结果，
            // 否则会退化成打开图形界面，和用户在命令行里的预期不符。
            new_args.push_back(L"--cli");
        }
        if (!app::relaunch_elevated(new_args))
        {
            app::err(L"提权失败或被取消（可能点了 UAC 的“否”）。\n");
            return 1;
        }
        return 0;
    }

    if (paths.empty())
    {
        app::err(L"错误: 没有指定任何路径。\n\n" + usage());
        return 1;
    }

    // --dry-run 是"预演"：必须配合一个动作才有意义（否则和普通查询没有区别，用户容易
    // 误以为动作已经执行过）。
    if (dry_run && !unlock && !kill && !delete_files && !delete_reboot)
    {
        app::err(L"错误: --dry-run 需要配合 --unlock / --kill / --delete / --delete-reboot 使用。\n\n" + usage());
        return 1;
    }
    if (dry_run && wait)
    {
        app::err(L"错误: --dry-run 不能与 --wait 一起使用（--wait 会在解锁前一直轮询）。\n");
        return 1;
    }

    app::enable_debug_privilege();

    if (wait)
    {
        if (json_output)
        {
            json_output = false;
            app::err(L"警告: --wait 与 --json 不能同时使用，已忽略 --json。\n");
        }

        app::err(L"正在等待文件被解锁...\n");

        auto start_time = std::chrono::steady_clock::now();
        bool first_pass = true;
        bool warned_enum = false;
        for (;;)
        {
            // 每 200ms 做一次全量枚举（遍历系统句柄表 + 逐句柄 DuplicateHandle/NtQueryObject
            // + 每个进程取镜像路径与用户名）太贵：--wait --timeout 60000 会这样持续一分钟。
            // 先做廉价探测：以 DELETE 权限试打开一次，只要还有路径被占用（共享冲突），
            // 就说明"尚未解锁"，直接跳过这一轮全量枚举；探测显示都不挡住了，才跑完整枚举
            // 确认（有的进程以 FILE_SHARE_DELETE 打开文件，探测能通过但仍持有句柄）。
            // 首轮必须完整枚举：要发现"压根打不开的路径"，不能拿探测结果当结论。
            bool still_blocked = false;
            if (!first_pass)
            {
                for (const auto& path : paths)
                {
                    if (probe_delete_blocked_by_holder(path))
                    {
                        still_blocked = true;
                        break;
                    }
                }
            }

            if (!still_blocked)
            {
                LocksmithResult locks;
                try
                {
                    // 轮询时跳过模块扫描（那是最慢的一步），判定解锁前再完整查一次
                    locks = find_locks(paths, /* include_modules */ false);
                }
                catch (const std::exception& ex)
                {
                    app::err(L"枚举失败: " + app::to_wstring(ex.what()) + L"\n");
                    return 1;
                }

                // 打不开的路径永远等不到解锁，直接报错（否则会立刻打印"文件已解锁"）
                if (first_pass && !locks.unresolved_paths.empty())
                {
                    for (const auto& path : locks.unresolved_paths)
                    {
                        app::err(L"错误: 打不开 " + path + L"（不存在 / 没权限）\n");
                    }
                    return 1;
                }
                // 枚举失败时不能把"查不到"当成"已经解锁" —— 宁可报错退出。
                if (!locks.handles_query_ok || !locks.processes_query_ok)
                {
                    if (!warned_enum)
                    {
                        warned_enum = true;
                        app::err(L"警告: 枚举失败（可能权限不足），无法判断文件是否仍被占用；可试试 --elevate。\n");
                    }
                }
                first_pass = false;

                if (locks.processes.empty() && locks.handles_query_ok && locks.processes_query_ok)
                {
                    bool still_locked = false;
                    bool full_ok = true;
                    try
                    {
                        const auto full = find_locks(paths, /* include_modules */ true);
                        full_ok = full.handles_query_ok && full.processes_query_ok;
                        still_locked = !full.processes.empty();
                    }
                    catch (const std::exception&)
                    {
                        full_ok = false;
                    }

                    if (full_ok && !still_locked)
                    {
                        app::out(L"文件已解锁。\n");
                        return 0;
                    }
                }
            }

            if (timeout_ms >= 0)
            {
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_time).count();
                if (elapsed > timeout_ms)
                {
                    app::err(L"等待超时: 文件仍被占用。\n");
                    return 1;
                }
            }

            Sleep(200);
        }
    }

    // 诊断信息（警告 / 进度 / 结果说明）走 stderr：
    // --json 模式下 stdout 必须只有一行 JSON，脚本才能直接解析。
    auto note = [json_output](const std::wstring& text) {
        if (json_output)
        {
            app::err(text);
        }
        else
        {
            app::out(text);
        }
    };

    // 快捷方式 / 可执行文件按"这个程序的所有运行实例（含子进程）"处理，其余按文件占用查。
    //
    // 注意这里**不按实例区分**：.lnk 不记录"拖进来的那次启动对应哪个进程"，
    // 所以同名 exe 的多个实例会一起被列出来、一起被结束。文档与确认框都必须这么写，
    // 不能让用户以为是"只结束我拖进来的那一个"。
    std::vector<std::wstring> file_paths;
    std::vector<std::wstring> app_targets;
    for (const auto& path : paths)
    {
        if (shell_integration::is_shortcut(path))
        {
            std::wstring target;
            std::wstring arguments;
            if (shell_integration::resolve_shortcut(path, target, arguments))
            {
                note(L"快捷方式 " + path + L"\n  → 目标 " + target + L"\n");
                if (!arguments.empty())
                {
                    // 匹配用的是镜像路径，启动参数无法参与匹配：带参数的启动器
                    // （javaw -jar x.jar / game.exe -profile B）会连宿主进程的其它实例一起命中。
                    note(L"  提示: 启动参数被忽略（" + arguments +
                         L"）；按可执行文件匹配，该程序的所有运行实例都会被列出。\n");
                }
                app_targets.push_back(target);
            }
            else
            {
                note(L"警告: 解析快捷方式失败，按普通文件处理: " + path + L"\n");
                file_paths.push_back(path);
            }
        }
        else if (shell_integration::is_executable(path))
        {
            app_targets.push_back(path);
        }
        else
        {
            file_paths.push_back(path);
        }
    }

    // 一次完整查询 = 文件占用 + 快捷方式/exe 展开出的"该程序所有运行实例及子进程"。
    // --unlock / --kill 之后刷新结果也走这里：之前刷新只拿原始 paths 重查（里面混着
    // .lnk / .exe），展开出来的进程整块丢失，输出会变成误导性的"没有找到占用"。
    auto query_locks = [&](bool include_modules, bool verbose) {
        LocksmithResult combined;
        combined.handles_query_ok = true;
        combined.processes_query_ok = true;
        if (!file_paths.empty())
        {
            combined = find_locks(file_paths, include_modules);
        }

        for (const auto& target : app_targets)
        {
            bool extra_ok = true;
            auto extra = find_application_processes(target, /* include_children */ true, &extra_ok);
            if (!extra_ok)
            {
                // .lnk/.exe 展开失败不能当成"程序没在运行"：把失败汇入查询状态，
                // 退出码与 JSON processesQueryOk 都要反映出来。
                combined.processes_query_ok = false;
            }
            if (verbose)
            {
                note(!extra_ok ? L"警告: 无法枚举进程列表，不能确认程序是否正在运行: " + target + L"\n"
                     : extra.empty() ? L"没有找到正在运行的程序: " + target + L"\n"
                                     : L"程序 " + target + L": 找到 " + std::to_wstring(extra.size()) +
                                           L" 个进程（该程序的所有运行实例及子进程）\n");
            }
            merge_process_results(combined.processes, extra);
        }
        return combined;
    };

    LocksmithResult locks;
    try
    {
        locks = query_locks(/* include_modules */ true, /* verbose */ true);
    }
    catch (const std::exception& ex)
    {
        app::err(L"枚举失败: " + app::to_wstring(ex.what()) + L"\n");
        return 1;
    }

    std::vector<ProcessResult> results = locks.processes;
    ActionStats stats;
    stats.handles_query_ok = locks.handles_query_ok;
    stats.processes_query_ok = locks.processes_query_ok;
    int exit_code = 0;
    // 动作之后的复核是否失败过：失败时"没有占用/没有进程要结束"都不能算结论。
    bool query_lost = false;
    // --delete 是动作型命令：成败只看删除结果，查询阶段的告警不该把退出码带成失败。
    const bool action_delete = delete_files || delete_reboot;

    if (!locks.unresolved_paths.empty() && !action_delete)
    {
        std::wstring warning = L"警告: 下面 " + std::to_wstring(locks.unresolved_paths.size()) +
                               L" 个路径打不开（不存在 / 没权限 / 不是本地对象），没有被检查:\n";
        for (const auto& path : locks.unresolved_paths)
        {
            warning += L"  ? " + path + L"\n";
        }
        note(warning);
        // 有路径压根没被检查过，"查询成功"就是假结论：脚本按退出码判断会以为文件没被占用。
        // `--wait` 分支对同一情形返回 1，这里保持一致（动作型命令仍只看动作结果）。
        exit_code = 1;
    }

    if (!locks.handles_query_ok && !action_delete)
    {
        note(L"警告: 句柄枚举失败，“没有占用”这个结论不可信（可试试 --elevate）。\n");
        exit_code = 1;
    }
    if (!locks.processes_query_ok && !action_delete)
    {
        note(L"警告: 进程枚举失败，结果不完整（可试试 --elevate）。\n");
        exit_code = 1;
    }

    // 目录 + 破坏性动作：作用范围会递归到目录下所有文件，必须先让用户知道。
    // 预演（--dry-run）本身零副作用，不需要 --yes 门禁：它正好用来先看范围。
    if ((unlock || kill) && !assume_yes && !dry_run)
    {
        std::vector<std::wstring> dirs;
        for (const auto& path : paths)
        {
            if (is_directory_path(path))
            {
                dirs.push_back(path);
            }
        }
        if (!dirs.empty())
        {
            std::wstring message = L"注意: 参数里有 " + std::to_wstring(dirs.size()) +
                                   L" 个目录；--unlock / --kill 会递归作用于目录下的所有文件（当前匹配到 " +
                                   std::to_wstring(locks.handles.size()) + L" 个文件句柄、" +
                                   std::to_wstring(results.size()) + L" 个进程）。\n";
            for (const auto& dir : dirs)
            {
                message += L"  ? " + dir + L"\n";
            }
            message += L"如确认要这样做，请加 --yes 再执行一次。\n";
            app::err(message);
            return 1;
        }
    }

    // ------------------------------------------------------------------
    //  --dry-run：预演。只做只读检查 + 打印计划，**不执行任何动作**。
    //  与真动作共用同一套复核逻辑（probe_handles_for_release / probe_terminate_process /
    //  probe_delete_blocked_by_holder），所以结论和真执行一致；这里绝不调用
    //  DuplicateHandle(DUPLICATE_CLOSE_SOURCE) / TerminateProcess / SHFileOperation /
    //  MoveFileEx(...DELAY_UNTIL_REBOOT)。
    // ------------------------------------------------------------------
    if (dry_run)
    {
        auto display_name = [&](DWORD pid) -> std::wstring {
            for (const auto& process : results)
            {
                if (process.pid == pid)
                {
                    return process.name;
                }
            }
            return {};
        };

        // 每个 PID 的预演结果：句柄按"可关闭 / 已失效 / 无法判断"分类
        struct UnlockPlan
        {
            size_t handles = 0;
            size_t closable = 0;
            size_t stale = 0;
            size_t unverifiable = 0;
            std::wstring reason;
        };
        struct KillPlan
        {
            DWORD pid = 0;
            std::wstring name;
            std::wstring result;   // ok / skipped / failed
            std::wstring reason;
        };
        struct DeletePlan
        {
            std::wstring path;
            std::wstring verdict;   // deletable / blocked / failed / missing
            std::wstring message;
        };

        std::map<DWORD, UnlockPlan> unlock_plan;
        std::vector<KillPlan> kill_plan;
        std::vector<DeletePlan> delete_plan;
        size_t closable_total = 0;
        size_t stale_total = 0;
        size_t unverifiable_total = 0;
        size_t skipped_missing = 0;

        std::wstring text = L"[预演] 只报告计划，不执行任何动作。\n";

        if ((unlock || kill) && !assume_yes)
        {
            std::vector<std::wstring> dirs;
            for (const auto& path : paths)
            {
                if (is_directory_path(path))
                {
                    dirs.push_back(path);
                }
            }
            if (!dirs.empty())
            {
                text += L"\n注意: 参数里有 " + std::to_wstring(dirs.size()) +
                        L" 个目录；真动作会递归作用于目录下的所有文件（预演不需要 --yes）。\n";
            }
        }

        if (unlock)
        {
            if (locks.handles.empty())
            {
                text += L"\n--unlock：没有找到可强制关闭的文件句柄。\n";
            }
            else
            {
                size_t stale_handles = 0;
                const auto probes = probe_handles_for_release(locks.handles, &stale_handles);
                for (const auto& probe : probes)
                {
                    auto& plan = unlock_plan[probe.pid];
                    ++plan.handles;
                    if (probe.would_close)
                    {
                        ++plan.closable;
                        ++closable_total;
                    }
                    else if (probe.stale)
                    {
                        ++plan.stale;
                    }
                    else
                    {
                        ++plan.unverifiable;
                        ++unverifiable_total;
                        if (plan.reason.empty() && !probe.failure.empty())
                        {
                            plan.reason = probe.failure;
                        }
                    }
                }
                stale_total = stale_handles;

                text += L"\n--unlock：将关闭 " + std::to_wstring(locks.handles.size()) + L" 个文件句柄（按 PID）：\n";
                for (const auto& entry : unlock_plan)
                {
                    text += L"  PID " + std::to_wstring(entry.first);
                    const std::wstring name = display_name(entry.first);
                    if (!name.empty())
                    {
                        text += L" (" + name + L")";
                    }
                    text += L"：" + std::to_wstring(entry.second.handles) + L" 个 — ";
                    if (entry.second.unverifiable > 0)
                    {
                        text += L"无法判断（" +
                                (entry.second.reason.empty() ? std::wstring(L"无法打开进程，需要管理员权限？")
                                                             : entry.second.reason) +
                                L"）";
                    }
                    else if (entry.second.closable > 0)
                    {
                        text += L"复核通过，会关闭";
                    }
                    else
                    {
                        text += L"已失效/已被复用，会跳过";
                    }
                    text += L"\n";
                }
                text += L"  小计：可关闭 " + std::to_wstring(closable_total) +
                        L"、已失效/已被复用 " + std::to_wstring(stale_total) +
                        L"、无法判断 " + std::to_wstring(unverifiable_total) + L"。\n";
            }
        }

        if (kill)
        {
            if (results.empty())
            {
                text += L"\n--kill：没有需要结束的进程。\n";
            }
            else
            {
                text += L"\n--kill：将结束 " + std::to_wstring(results.size()) + L" 个进程：\n";
                for (const auto& process : results)
                {
                    KillPlan row;
                    row.pid = process.pid;
                    row.name = process.name;
                    std::wstring reason;
                    // 只读预演：与 terminate_process_checked 共用保护与身份校验，不结束进程。
                    switch (app::probe_terminate_process(process.pid, process.image_path, process.create_time, reason))
                    {
                    case app::TerminateResult::ok:
                        row.result = L"ok";
                        row.reason = L"可以结束";
                        break;
                    case app::TerminateResult::skipped:
                        row.result = L"skipped";
                        row.reason = L"会跳过：" + reason;
                        break;
                    case app::TerminateResult::failed:
                        row.result = L"failed";
                        row.reason = L"会失败：" + reason;
                        break;
                    }
                    text += L"  PID " + std::to_wstring(row.pid) + L" (" + row.name + L")：" + row.reason + L"\n";
                    kill_plan.push_back(std::move(row));
                }
            }
        }

        if (delete_files || delete_reboot)
        {
            const wchar_t* action = delete_reboot ? L"--delete-reboot" : L"--delete";
            text += std::wstring(L"\n") + action + L"：将处理 " + std::to_wstring(paths.size()) +
                    L" 个路径（不执行任何删除）：\n";
            for (const auto& path : paths)
            {
                DeletePlan row;
                row.path = path;
                if (!is_path_present(path))
                {
                    row.verdict = L"missing";
                    row.message = L"本来就不存在，会跳过";
                    ++skipped_missing;
                }
                else
                {
                    // probe_delete_blocked_by_holder 只读：以 DELETE 权限试打开一次，随即关闭。
                    int code = 0;
                    if (probe_delete_blocked_by_holder(path, &code))
                    {
                        row.verdict = L"blocked";
                        row.message = L"被占用：真动作会先询问并强制关闭占用者的句柄";
                    }
                    else if (code != 0)
                    {
                        row.verdict = L"failed";
                        row.message = delete_reboot
                                          ? L"可能失败：错误码 " + std::to_wstring(code) + L"（重启后删除需要管理员权限）"
                                          : L"可能失败：错误码 " + std::to_wstring(code) + L"（权限 / 只读属性 / 被当成 DLL 映射）";
                    }
                    else
                    {
                        row.verdict = L"deletable";
                        row.message = delete_reboot ? L"可以安排重启后删除（不进回收站、不可还原）"
                                                    : L"可以删除（进回收站）";
                    }
                }
                text += L"  " + row.path + L" — " + row.message + L"\n";
                delete_plan.push_back(std::move(row));
            }
        }

        text += L"\n未执行任何动作（--dry-run）。\n";
        note(text);

        if (json_output)
        {
            // 预演有独立的 JSON 结构（新开关，没有旧脚本兼容问题）：只描述计划，
            // 不写 success/deleted 这类"已经发生"的字段，避免脚本误判。
            std::wstring out = L"{\"dryRun\":true,\"actions\":[";
            bool first = true;
            for (const auto& entry : unlock_plan)
            {
                if (!first)
                {
                    out += L',';
                }
                first = false;
                const std::wstring name = display_name(entry.first);
                std::wstring result;
                std::wstring reason;
                if (entry.second.unverifiable > 0)
                {
                    result = L"unverifiable";
                    reason = entry.second.reason.empty() ? L"无法打开进程，需要管理员权限？" : entry.second.reason;
                }
                else if (entry.second.closable > 0)
                {
                    result = L"closable";
                    reason = L"复核通过，会关掉这些句柄";
                }
                else
                {
                    result = L"stale";
                    reason = L"已失效/已被复用，会跳过";
                }
                out += L"{\"action\":\"unlock\",\"pid\":" + std::to_wstring(entry.first) +
                       L",\"name\":\"" + json_escape(name) + L"\"";
                out += L",\"handles\":" + std::to_wstring(entry.second.handles);
                out += L",\"closable\":" + std::to_wstring(entry.second.closable);
                out += L",\"stale\":" + std::to_wstring(entry.second.stale);
                out += L",\"unverifiable\":" + std::to_wstring(entry.second.unverifiable);
                out += L",\"result\":\"" + json_escape(result) + L"\"";
                out += L",\"reason\":\"" + json_escape(reason) + L"\"}";
            }
            for (const auto& row : kill_plan)
            {
                if (!first)
                {
                    out += L',';
                }
                first = false;
                out += L"{\"action\":\"kill\",\"pid\":" + std::to_wstring(row.pid) +
                       L",\"name\":\"" + json_escape(row.name) + L"\"";
                out += L",\"result\":\"" + json_escape(row.result) + L"\"";
                out += L",\"reason\":\"" + json_escape(row.reason) + L"\"}";
            }
            out += L"],\"delete\":[";
            first = true;
            for (const auto& row : delete_plan)
            {
                if (!first)
                {
                    out += L',';
                }
                first = false;
                out += L"{\"path\":\"" + json_escape(row.path) +
                       L"\",\"verdict\":\"" + json_escape(row.verdict) +
                       L"\",\"message\":\"" + json_escape(row.message) + L"\"}";
            }
            out += L"],\"skippedMissing\":" + std::to_wstring(skipped_missing) + L"}";
            app::out(out + L"\n");
        }

        return exit_code;
    }

    // 1) 先尝试强制解除占用（关句柄，不结束进程）
    if (unlock)
    {
        if (locks.handles.empty())
        {
            note(L"没有找到可强制关闭的文件句柄。\n");
        }
        else
        {
            std::vector<std::wstring> failures;
            size_t skipped = 0;
            std::vector<HandleReleaseSummary> summary;
            const auto closed = release_handles(locks.handles, failures, &skipped, &summary);
            std::wstring summary_text = L"已强制关闭 " + std::to_wstring(closed) + L"/" + std::to_wstring(locks.handles.size()) +
                                   L" 个文件句柄";
            if (skipped > 0)
            {
                summary_text += L"（" + std::to_wstring(skipped) + L" 个已失效/已被复用，跳过）";
            }
            summary_text += L"（进程没有被结束，但持有它的程序可能出现异常，请自行确认）。\n";
            note(summary_text);
            for (const auto& failure : failures)
            {
                note(L"  ! " + failure + L"\n");
            }
            // 动作明细（JSON 的 "actions"）：逐 PID 区分"关闭成功 / 跳过 / 失败"，
            // 脚本不用再解析中文失败文案。
            for (const auto& entry : summary)
            {
                std::wstring reason_text = L"关闭 " + std::to_wstring(entry.closed) + L" 个句柄";
                if (entry.stale > 0)
                {
                    reason_text += L"，跳过 " + std::to_wstring(entry.stale) + L" 个已失效/已被复用";
                }
                if (entry.failed)
                {
                    stats.actions.push_back(ActionRecord{ entry.pid, L"failed", entry.reason });
                }
                else if (entry.closed > 0)
                {
                    stats.actions.push_back(ActionRecord{ entry.pid, L"closed", reason_text });
                }
                else
                {
                    stats.actions.push_back(ActionRecord{ entry.pid, L"skipped", reason_text });
                }
            }
            stats.closed_handles = closed;
            stats.failed_handles = failures.size();
            if (!failures.empty())
            {
                exit_code = 1;
            }
        }

        try
        {
            locks = query_locks(/* include_modules */ true, /* verbose */ false);
            results = locks.processes;
            stats.handles_query_ok = locks.handles_query_ok;
            stats.processes_query_ok = locks.processes_query_ok;
        }
        catch (const std::exception&)
        {
            results.clear();
            stats.handles_query_ok = false;
            stats.processes_query_ok = false;
            query_lost = true;
        }
        // 注意：这里只做中间播报，不结算退出码 —— `--unlock --kill` 组合里
        // unlock 之后仍被占用是正常的（下一步的 kill 才负责结束它们），
        // 立刻把 exit_code 置 1 会把最终成功报成失败。
        // 退出码在 unlock/kill 两个阶段都跑完之后统一复核、统一结算（见下面）。
        if (!stats.handles_query_ok || !stats.processes_query_ok)
        {
            query_lost = true;
        }
        else if (!results.empty() && kill)
        {
            note(L"仍有 " + std::to_wstring(results.size()) + L" 个进程占用，继续按 --kill 结束…\n");
        }
    }

    // 2) 删除文件：动作型命令，成功后直接退出（不再打印过期的查询结果）
    if (delete_files || delete_reboot)
    {
        const auto& targets = paths;
        bool success = false;
        bool reboot_scheduled = false;

        // 先只处理"还在"的路径：多路径里已经删掉的那些不能再传给下一次尝试，
        // 否则 SHFileOperation 会因为一条无效路径把整批删操作中止。
        std::vector<std::wstring> pending;
        for (const auto& target : targets)
        {
            if (is_path_present(target))
            {
                pending.push_back(target);
            }
        }
        // 原本就存在、但删除前已经不在的路径数：JSON 的 "skippedMissing"（只增字段）。
        const size_t skipped_missing = targets.size() - pending.size();
        if (skipped_missing > 0)
        {
            note(L"提示: " + std::to_wstring(skipped_missing) + L" 个路径已经不存在，跳过。\n");
        }

        DeleteReport report;
        if (delete_reboot)
        {
            report = delete_on_reboot_report(pending);
            reboot_scheduled = !report.done.empty();
            if (!report.done.empty())
            {
                note(L"已安排 " + std::to_wstring(report.done.size()) +
                     L" 个路径在重启后删除（重启时生效，不进回收站，无法还原）。\n");
            }
            for (const auto& failure : report.failures)
            {
                note(L"  ! 无法安排重启后删除: " + failure.path + L"（" + failure.message + L"）\n");
            }
        }
        else
        {
            // 逐条删除。第一轮失败里"真的被占用"的路径，在强制关句柄后再单独试一次；
            // 只重试仍存在的路径，绝不把已经删掉的路径再传一遍。
            report = delete_paths_report(pending);

            std::vector<std::wstring> retryable;
            std::vector<DeleteFailure> others;
            for (const auto& failure : report.failures)
            {
                if (!is_path_present(failure.path))
                {
                    continue;   // 已经不在了：视为已完成
                }
                if (is_file_locked_error(failure.code) || probe_delete_blocked_by_holder(failure.path))
                {
                    retryable.push_back(failure.path);
                }
                else
                {
                    others.push_back(failure);
                }
            }

            if (no_unlock && !retryable.empty())
            {
                note(L"（--no-unlock：不会替你去关占用者的句柄）\n");
            }
            else if (!retryable.empty() && !locks.handles.empty())
            {
                // 只关"删除失败且仍然存在的路径"的占用者：整次扫描的 locks.handles 里
                // 还有已删除成功路径、权限类失败路径的句柄，一起关会超出用户需要，
                // 也会让已删掉的路径在复核时被误报成"句柄已失效/被复用"。
                const auto release_targets = filter_handles_by_paths(locks.handles, retryable);
                if (release_targets.empty())
                {
                    note(L"没有找到这些删除失败路径对应的可关闭文件句柄（可能占用来自模块映射），"
                         L"可改用 --kill 结束进程，或 --delete-reboot。\n");
                }
                else
                {
                    // 强制关别人的句柄是有影响的：先把占用者列出来，别让它悄悄发生。
                    // 只列真正持有这些失败路径句柄的进程（不是整次扫描的所有占用者）。
                    std::set<DWORD> holder_pids;
                    for (const auto& handle : release_targets)
                    {
                        holder_pids.insert(handle.pid);
                    }
                    std::wstring holders;
                    for (const auto& process : results)
                    {
                        if (holder_pids.count(process.pid) != 0)
                        {
                            holders += L"  " + process.name + L" (PID " + std::to_wstring(process.pid) + L")\n";
                        }
                    }
                    note(L"占用者（只含让上面这些路径删不掉的进程）：\n" + holders);

                    std::vector<std::wstring> release_failures;
                    size_t skipped = 0;
                    const auto closed = release_handles(release_targets, release_failures, &skipped);
                    note(L"已强制关闭 " + std::to_wstring(closed) + L"/" + std::to_wstring(release_targets.size()) +
                         L" 个句柄" +
                         (skipped > 0 ? L"（" + std::to_wstring(skipped) + L" 个已失效/已被复用，跳过）" : L"") +
                         L"（只处理删除失败路径的占用者），重试删除…\n");
                    for (const auto& failure : release_failures)
                    {
                        note(L"  ! " + failure + L"\n");
                    }
                    stats.closed_handles = closed;
                    stats.failed_handles = release_failures.size();

                    std::vector<std::wstring> retry;
                    for (const auto& path : retryable)
                    {
                        if (is_path_present(path))
                        {
                            retry.push_back(path);
                        }
                    }
                    const DeleteReport retried = delete_paths_report(retry);
                    report.done.insert(report.done.end(), retried.done.begin(), retried.done.end());
                    // 重试只覆盖"被占用"的那几条；其余失败（权限等）必须保留，否则会把
                    // "部分成功"误判成全部成功。
                    report.failures = retried.failures;
                    for (const auto& failure : others)
                    {
                        report.failures.push_back(failure);
                    }
                }
            }
            else if (!retryable.empty())
            {
                note(locks.handles_query_ok
                         ? L"没有可关闭的文件句柄（文件可能被当成 DLL/EXE 映射），可改用 --kill 结束进程，或 --delete-reboot。\n"
                         : L"句柄枚举失败，无法自动解除占用（可试试 --elevate，或 --delete-reboot）。\n");
            }

            // 权限类失败：强制解锁没有任何用，直接说明原因，别引导用户做破坏性动作。
            bool permission_like = false;
            for (const auto& failure : report.failures)
            {
                if (is_permission_error(failure.code))
                {
                    permission_like = true;
                }
            }
            if (permission_like)
            {
                note(L"提示: 删除失败里有“拒绝访问”，这不是“被占用”能解释的问题（权限 / 只读属性 / 文件被当成 DLL 映射），强制解锁没有用；可试试 --elevate 或检查文件属性。\n");
            }
        }

        success = report.ok();
        if (success)
        {
            if (!delete_reboot)
            {
                note(L"已删除 " + std::to_wstring(report.done.size()) +
                     L" 个路径（进回收站；不支持回收站的卷或网络路径会永久删除）\n");
            }
        }
        else
        {
            const std::wstring reason = report.failures.empty() ? L"未知原因" : report.failures.front().message;
            // 部分成功时必须报出已经删掉的数量：只报"删除失败"会让用户以为一个都没删，
            // 从而重复排查/重跑（GUI 与 JSON 一直都有这个数字，文本模式缺了它）。
            if (!report.done.empty() && !delete_reboot)
            {
                note(L"已删除 " + std::to_wstring(report.done.size()) + L"/" + std::to_wstring(targets.size()) +
                     L" 个路径（进回收站；不支持回收站的卷或网络路径会永久删除）\n");
            }
            // 引导去 --delete-reboot 时必须说明它是永久删除（不进回收站、不可还原），
            // 不能让用户在不知情的情况下把"可还原的删除"换成"不可还原的删除"。
            note(std::wstring(delete_reboot ? L"安排重启后删除失败 " : L"删除失败 ") +
                 std::to_wstring(report.failures.size()) + L" 个路径: " + reason +
                 (delete_reboot ? L"（这项操作需要管理员权限，可试试 --elevate 提权后重试）\n"
                                : L"（可试试 --delete-reboot（重启后永久删除，不进回收站、不可还原），"
                                  L"或 --elevate 提权后重试）\n"));
        }
        if (!success)
        {
            exit_code = 1;
        }

        if (json_output)
        {
            std::wstring out = L"{\"action\":\"" + std::wstring(delete_reboot ? L"deleteReboot" : L"delete") +
                               L"\",\"paths\":" + std::to_wstring(targets.size()) +
                               L",\"skippedMissing\":" + std::to_wstring(skipped_missing) +
                               L",\"scheduledReboot\":" + (reboot_scheduled ? L"true" : L"false") +
                               L",\"dryRun\":false" +
                               L",\"success\":" + (success ? L"true" : L"false") +
                               L",\"deleted\":" + std::to_wstring(report.done.size()) +
                               L",\"failed\":" + std::to_wstring(report.failures.size()) +
                               L",\"failures\":[";
            bool first = true;
            for (const auto& failure : report.failures)
            {
                if (!first)
                {
                    out += L',';
                }
                first = false;
                out += L"{\"path\":\"" + json_escape(failure.path) +
                       L"\",\"code\":" + std::to_wstring(failure.code) +
                       L",\"message\":\"" + json_escape(failure.message) + L"\"}";
            }
            out += L"]}";
            app::out(out + L"\n");
        }

        return success ? 0 : 1;
    }

    // 3) 仍然占用时，按需结束进程
    if (kill)
    {
        if (results.empty())
        {
            // 上一次复核失败（query_lost）或枚举本身不可信时，不打印"没有找到" ——
            // 那是查不到而不是没有。
            if (!query_lost && stats.handles_query_ok && stats.processes_query_ok)
            {
                note(L"没有找到需要结束的进程。\n");
            }
        }
        else
        {
            std::wstring text;
            for (const auto& result : results)
            {
                std::wstring reason;
                switch (app::terminate_process_checked(result.pid, result.image_path, result.create_time, reason))
                {
                case app::TerminateResult::ok:
                    ++stats.killed_processes;
                    text += L"已结束进程 " + std::to_wstring(result.pid) + L" (" + result.name + L")\n";
                    stats.actions.push_back(ActionRecord{ result.pid, L"killed", std::wstring() });
                    break;
                case app::TerminateResult::skipped:
                    ++stats.skipped_processes;
                    text += L"已跳过进程 " + std::to_wstring(result.pid) + L" (" + result.name + L")：" + reason + L"\n";
                    stats.actions.push_back(ActionRecord{ result.pid, L"skipped", reason });
                    break;
                case app::TerminateResult::failed:
                    ++stats.failed_processes;
                    text += L"无法结束进程 " + std::to_wstring(result.pid) + L" (" + result.name + L")：" + reason + L"\n";
                    stats.actions.push_back(ActionRecord{ result.pid, L"failed", reason });
                    break;
                }
            }
            note(text);
            if (stats.failed_processes > 0)
            {
                exit_code = 1;
            }
        }

        try
        {
            locks = query_locks(/* include_modules */ true, /* verbose */ false);
            results = locks.processes;
            stats.handles_query_ok = locks.handles_query_ok;
            stats.processes_query_ok = locks.processes_query_ok;
        }
        catch (const std::exception&)
        {
            results.clear();
            stats.handles_query_ok = false;
            stats.processes_query_ok = false;
            query_lost = true;
        }
        query_lost = query_lost || !stats.handles_query_ok || !stats.processes_query_ok;
    }

    // 动作后统一复核 + 退出码结算（unlock / kill 两个阶段都跑完之后）。
    // 这样 `--unlock --kill` 不会在 unlock 阶段就把"仍被占用"写成失败：
    // kill 之后文件可能已经解锁，"仍有占用"只按最后一次复核结算。
    // 单条动作的硬失败（关句柄失败 / 结束进程失败）已在各自阶段计入 exit_code。
    if ((unlock || kill) && !action_delete)
    {
        if (query_lost)
        {
            note(L"警告: 动作之后重新查询失败，无法确认文件是否已解锁（可试试 --elevate）。\n");
            exit_code = 1;
        }
        else if (!results.empty())
        {
            note(kill ? L"仍然被 " + std::to_wstring(results.size()) +
                            L" 个进程占用（见上面的跳过/失败原因；可试试 --elevate 提权后重试）。\n"
                      : L"仍然被 " + std::to_wstring(results.size()) +
                            L" 个进程占用（可用 --kill 结束它们，或用 --elevate 提权后重试）。\n");
            exit_code = 1;
        }
        else if (unlock)
        {
            note(L"文件已经解锁。\n");
        }
    }

    if (json_output)
    {
        app::out(to_json(results, locks.unresolved_paths, locks.handles, stats) + L"\n");
    }
    else
    {
        std::wstring text = to_text(results, locks.unresolved_paths.size() < paths.size());
        if (!results.empty() && !app::is_process_elevated())
        {
            text += L"\n提示: 部分系统级进程需要管理员权限才能看到或结束，可使用 --elevate。\n";
        }
        app::out(text);
    }
    return exit_code;
}
