// FileLocksmith standalone - small Win32 helpers (no PowerToys dependency)
#pragma once
#include "win_common.h"

namespace app
{
    // ---- console / output -------------------------------------------------
    // Tries to make stdout usable. Returns true if there is a console or a
    // redirected stdout we can write to.
    bool setup_output();
    // Creates a console if there is none (used when a CLI flag is passed while
    // the process was started without a console).
    bool ensure_own_console();
    // True when the process had to create its own console (so we should pause
    // before exiting, otherwise the window vanishes).
    bool own_console_created();
    // Writes a wide string either to the console (proper Unicode) or as UTF-8
    // bytes when stdout is redirected to a file/pipe.
    void out(const std::wstring& text);
    // 同上，但写 stderr。诊断信息（警告 / 进度）走这里，好让 --json 的 stdout
    // 保持"只有一行 JSON"，脚本可以直接解析。
    void err(const std::wstring& text);

    // ---- process helpers --------------------------------------------------
    bool is_process_elevated();
    bool enable_debug_privilege();
    bool terminate_process(DWORD pid);
    // 结束进程前先确认"还是扫描结果里的那个进程"：PID 会被系统复用，扫描到点击之间
    // 那个 PID 可能已经属于另一个新进程。镜像路径与创建时间任一不符就跳过（不杀）。
    enum class TerminateResult
    {
        ok,
        skipped,   // 进程已退出或 PID 已被复用 —— 目标其实已经不在，不算失败
        failed,    // 打不开/没有权限/结束失败
    };
    TerminateResult terminate_process_checked(DWORD pid, const std::wstring& image_path, long long create_time, std::wstring& reason);

    // 只读预演：判断"如果现在结束这个进程，会成功 / 被跳过 / 失败"以及原因，**不结束任何进程**。
    // 与 terminate_process_checked 共用同一套系统关键进程保护与身份校验（镜像路径 + 创建时间），
    // 保证 --dry-run 的结论与真动作一致。返回 ok 仅表示"真动作预计能结束它"。
    TerminateResult probe_terminate_process(DWORD pid, const std::wstring& image_path, long long create_time, std::wstring& reason);

    // 系统关键进程保护：结束这些进程会让系统蓝屏 / 强制注销 / 丢失未保存工作。
    // 管理员模式下本工具能 TerminateProcess 它们，所以必须在动作前拦住。
    bool is_protected_process(DWORD pid, const std::wstring& image_path);
    std::wstring executable_path();
    std::wstring quote_arg(const std::wstring& arg);
    bool relaunch_elevated(const std::vector<std::wstring>& args);

    // ---- 操作系统版本（--version 与排障用）---------------------------------
    std::wstring os_version_string();  // 例如 "10.0.19045"
    std::wstring os_friendly_name();   // 例如 "Windows 10 22H2"

    // ---- misc -------------------------------------------------------------
    std::string to_utf8(const std::wstring& text);
    std::wstring to_wstring(const char* utf8_text);
}
