// FileLocksmith standalone
// Portions derived from Microsoft PowerToys (MIT License, (c) Microsoft Corporation).
#pragma once
#include "win_common.h"

struct ProcessResult
{
    std::wstring name;
    DWORD pid;
    std::wstring user;
    std::vector<std::wstring> files;
    // 进程自己的可执行文件完整路径（取图标、复制进程路径用）
    std::wstring image_path;
    // 进程创建时间（FILETIME 的 64 位值）。PID 会被系统复用：执行"结束进程"之前
    // 用镜像路径 + 创建时间确认还是扫描时的那个进程，避免杀错。
    long long create_time = 0;
};
