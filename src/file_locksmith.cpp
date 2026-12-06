// FileLocksmith standalone
// Portions derived from Microsoft PowerToys (MIT License, (c) Microsoft Corporation).
#include "file_locksmith.h"
#include "ntdll_extensions.h"

#include <shellapi.h>

namespace
{
    bool is_directory(const std::wstring& path)
    {
        DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    }

    constexpr bool starts_with(std::wstring_view whole, std::wstring_view part)
    {
        return whole.size() >= part.size() && whole.substr(0, part.size()) == part;
    }

    // 内核路径比较：同一个对象两次取到的名字大小写应当一致，但系统偶尔会有
    // 大小写差异（不同打开路径），比较时忽略大小写更稳。
    bool same_kernel_name(const std::wstring& left, const std::wstring& right)
    {
        return !left.empty() && !right.empty() && _wcsicmp(left.c_str(), right.c_str()) == 0;
    }

    bool path_equals_ci(const std::wstring& left, const std::wstring& right)
    {
        return _wcsicmp(left.c_str(), right.c_str()) == 0;
    }

    // candidate 是不是 directory 本身或它下面的东西。
    bool path_is_under(const std::wstring& candidate, const std::wstring& directory)
    {
        std::wstring prefix = directory;
        // 去掉结尾的分隔符；根目录 "C:\" 只有 3 个字符，必须保留，否则前缀为空。
        while (prefix.size() > 3 && (prefix.back() == L'\\' || prefix.back() == L'/'))
        {
            prefix.pop_back();
        }
        if (prefix.empty() || candidate.size() < prefix.size() ||
            _wcsnicmp(candidate.c_str(), prefix.c_str(), prefix.size()) != 0)
        {
            return false;
        }
        if (prefix.back() == L'\\' || prefix.back() == L'/')
        {
            return true;   // 前缀本身以分隔符结尾（例如 "C:\"）：已经是边界
        }
        if (candidate.size() == prefix.size())
        {
            return true;   // 就是目录本身
        }
        const wchar_t next = candidate[prefix.size()];
        return next == L'\\' || next == L'/';
    }

    bool path_matches_any_target(const std::wstring& path, const std::vector<std::wstring>& targets)
    {
        for (const auto& target : targets)
        {
            if (path_equals_ci(path, target))
            {
                return true;
            }
            // 目录传进来时，句柄的 path 是"目录\文件"：按前缀匹配。
            // 目标早已被删掉时按文件处理（只接受精确匹配）。
            if (is_directory(target) && path_is_under(path, target))
            {
                return true;
            }
        }
        return false;
    }
}

LocksmithResult find_locks(const std::vector<std::wstring>& paths, bool include_modules)
{
    NtdllExtensions nt_ext;

    LocksmithResult result;

    // This maps kernel names of files within `paths` to their normal paths.
    std::map<std::wstring, std::wstring> kernel_names_files;

    // This maps kernel names of directories within `paths` to their normal paths.
    std::map<std::wstring, std::wstring> kernel_names_dirs;

    for (const auto& path : paths)
    {
        auto kernel_path = nt_ext.path_to_kernel_name(path.c_str());
        if (!kernel_path.empty())
        {
            (is_directory(path) ? kernel_names_dirs : kernel_names_files)[kernel_path] = path;
        }
        else
        {
            // 打不开就永远匹配不到句柄，必须让调用方知道这个路径压根没被检查
            result.unresolved_paths.push_back(path);
        }
    }

    std::map<ULONG_PTR, std::set<std::wstring>> pid_files;

    // Returns a normal path of the file specified by kernel_name, if it matches
    // the search criteria. Otherwise, return an empty string.
    auto kernel_paths_contain = [&](const std::wstring& kernel_name) -> std::wstring
    {
        // Normal equivalence
        if (auto it = kernel_names_files.find(kernel_name); it != kernel_names_files.end())
        {
            return it->second;
        }

        if (auto it = kernel_names_dirs.find(kernel_name); it != kernel_names_dirs.end())
        {
            return it->second;
        }

        for (const auto& [dir_kernel_name, dir_path] : kernel_names_dirs)
        {
            if (starts_with(kernel_name, dir_kernel_name + (dir_kernel_name.length() > 0 && dir_kernel_name[dir_kernel_name.length() - 1] != L'\\' ? L"\\" : L"")))
            {
                return dir_path + kernel_name.substr(dir_kernel_name.size());
            }
        }

        return {};
    };

    for (const auto& handle_info : nt_ext.handles(&result.handles_query_ok))
    {
        auto path = kernel_paths_contain(handle_info.kernel_file_name);
        if (!path.empty())
        {
            pid_files[handle_info.pid].insert(path);
            result.handles.push_back(LockedHandle{
                static_cast<DWORD>(handle_info.pid),
                handle_info.handle,
                path,
                handle_info.kernel_file_name });
        }
    }

    // Check all modules used by processes.
    // include_modules=false 时连模块枚举都不做：processes_ex 会跳过 EnumProcessModules +
    // 每模块一次 GetModuleFileNameExW —— 那才是这一步慢的原因，--wait 的轮询靠它做廉价检查。
    auto processes = nt_ext.processes_ex(&result.processes_query_ok, include_modules);

    if (include_modules)
    {
        for (const auto& process : processes)
        {
            for (const auto& path : process.modules)
            {
                auto kernel_name = nt_ext.path_to_kernel_name(path.c_str());

                auto found_path = kernel_paths_contain(kernel_name);
                if (!found_path.empty())
                {
                    pid_files[process.pid].insert(std::move(found_path));
                }
            }
        }
    }

    for (const auto& process_info : processes)
    {
        if (auto it = pid_files.find(process_info.pid); it != pid_files.end())
        {
            result.processes.push_back(ProcessResult{
                process_info.name,
                process_info.pid,
                process_info.user,
                std::vector(it->second.begin(), it->second.end()),
                process_info.image_path,
                process_info.create_time });
        }
    }

    return result;
}

std::vector<ProcessResult> find_processes_recursive(const std::vector<std::wstring>& paths)
{
    return find_locks(paths).processes;
}

namespace
{
    std::wstring to_hex(ULONG_PTR value)
    {
        const wchar_t* digits = L"0123456789abcdef";
        std::wstring text;
        bool started = false;
        for (int shift = static_cast<int>(sizeof(ULONG_PTR) * 8) - 4; shift >= 0; shift -= 4)
        {
            auto nibble = static_cast<unsigned>((value >> shift) & 0xF);
            if (nibble != 0 || started || shift == 0)
            {
                started = true;
                text.push_back(digits[nibble]);
            }
        }
        return L"0x" + text;
    }
}

namespace
{
    enum class HandleProbeState
    {
        ready,   // 复核通过：现在还指向扫描时的那个对象
        stale,   // 已失效 / 已被复用：真动作会跳过
    };

    // 复核单条句柄是否仍指向扫描时的对象。只读：复制一份独立引用取名字，**不关闭源句柄**。
    // release_handles 与 probe_handles_for_release 共用，保证"预演"和"真动作"的判断一致。
    HandleProbeState probe_locked_handle(NtdllExtensions& nt_ext, HANDLE process, const LockedHandle& item)
    {
        HANDLE probe = nullptr;
        if (!DuplicateHandle(process,
                             reinterpret_cast<HANDLE>(item.handle),
                             GetCurrentProcess(),
                             &probe,
                             0,
                             FALSE,
                             DUPLICATE_SAME_ACCESS))
        {
            // 复制失败说明那个句柄已经不存在（目标进程自己关掉了它）—— 锁其实已经释放
            return HandleProbeState::stale;
        }

        const std::wstring current_name = nt_ext.file_handle_to_kernel_name(probe);
        CloseHandle(probe);
        return same_kernel_name(current_name, item.kernel_name) ? HandleProbeState::ready : HandleProbeState::stale;
    }

    // 同一个 PID 的多个句柄只需要打开一次进程；打开失败也只报一次原因。
    struct ProcessHandleCache
    {
        NtdllExtensions nt_ext;
        std::map<DWORD, HANDLE> processes;
        std::map<DWORD, DWORD> open_errors;

        HANDLE open(DWORD pid, std::wstring& failure)
        {
            HANDLE process = nullptr;
            if (auto it = processes.find(pid); it != processes.end())
            {
                process = it->second;
            }
            else
            {
                process = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
                processes[pid] = process;
                if (process == nullptr)
                {
                    open_errors[pid] = GetLastError();
                }
            }

            if (process == nullptr)
            {
                if (auto it = open_errors.find(pid); it != open_errors.end() && it->second != 0)
                {
                    failure = L"PID " + std::to_wstring(pid) + L": 无法打开进程 (错误码 " +
                              std::to_wstring(it->second) + L")，需要管理员权限？";
                    it->second = 0;   // 同一个 PID 只报一次，避免刷屏
                }
            }
            return process;
        }

        ~ProcessHandleCache()
        {
            for (auto& entry : processes)
            {
                if (entry.second != nullptr)
                {
                    CloseHandle(entry.second);
                }
            }
        }
    };
}

size_t release_handles(const std::vector<LockedHandle>& handles, std::vector<std::wstring>& failures, size_t* skipped,
                       std::vector<HandleReleaseSummary>* summary)
{
    size_t closed = 0;
    size_t forgotten = 0;

    ProcessHandleCache cache;
    std::map<DWORD, HandleReleaseSummary> by_pid;

    for (const auto& item : handles)
    {
        std::wstring failure;
        HANDLE process = cache.open(item.pid, failure);
        if (!failure.empty())
        {
            failures.push_back(failure);
            auto& entry = by_pid[item.pid];
            entry.pid = item.pid;
            entry.failed = true;
            entry.reason = failure;
        }
        if (process == nullptr)
        {
            continue;
        }

        // 第一步：复核句柄是否仍指向扫描时的那个对象（只读，不关任何东西）。
        // 句柄数值会被系统复用，隔了一段时间再按数值关，可能关掉目标进程里另一个不相干的句柄。
        if (probe_locked_handle(cache.nt_ext, process, item) == HandleProbeState::stale)
        {
            ++forgotten;
            auto& entry = by_pid[item.pid];
            entry.pid = item.pid;
            ++entry.stale;
            continue;
        }

        // 第二步：复核通过，复制的同时关掉源进程里的那个句柄。
        // DUPLICATE_CLOSE_SOURCE 会在复制的同时关掉源进程里的那个句柄，
        // 于是它持有的文件锁就被释放了 —— 进程本身不受影响（但那个句柄值作废）。
        HANDLE duplicate = nullptr;
        if (DuplicateHandle(process,
                            reinterpret_cast<HANDLE>(item.handle),
                            GetCurrentProcess(),
                            &duplicate,
                            0,
                            FALSE,
                            DUPLICATE_CLOSE_SOURCE))
        {
            if (duplicate != nullptr)
            {
                CloseHandle(duplicate);
            }
            ++closed;
            auto& entry = by_pid[item.pid];
            entry.pid = item.pid;
            ++entry.closed;
        }
        else
        {
            const std::wstring text = L"PID " + std::to_wstring(item.pid) + L" 句柄 " + to_hex(item.handle) +
                                      L": 关闭失败 (错误码 " + std::to_wstring(GetLastError()) + L")";
            failures.push_back(text);
            auto& entry = by_pid[item.pid];
            entry.pid = item.pid;
            entry.failed = true;
            if (entry.reason.empty())
            {
                entry.reason = text;
            }
        }
    }

    if (skipped != nullptr)
    {
        *skipped = forgotten;
    }
    if (summary != nullptr)
    {
        summary->clear();
        summary->reserve(by_pid.size());
        for (auto& entry : by_pid)
        {
            summary->push_back(entry.second);
        }
    }
    return closed;
}

std::vector<HandleProbe> probe_handles_for_release(const std::vector<LockedHandle>& handles, size_t* stale)
{
    std::vector<HandleProbe> probes;
    probes.reserve(handles.size());
    size_t forgotten = 0;

    ProcessHandleCache cache;
    for (const auto& item : handles)
    {
        HandleProbe probe;
        probe.pid = item.pid;
        std::wstring failure;
        HANDLE process = cache.open(item.pid, failure);
        probe.failure = failure;
        if (process != nullptr)
        {
            // 只读复核：绝不 DuplicateHandle(DUPLICATE_CLOSE_SOURCE)。
            if (probe_locked_handle(cache.nt_ext, process, item) == HandleProbeState::ready)
            {
                probe.would_close = true;
            }
            else
            {
                probe.stale = true;
                ++forgotten;
            }
        }
        probes.push_back(std::move(probe));
    }

    if (stale != nullptr)
    {
        *stale = forgotten;
    }
    return probes;
}

std::map<DWORD, int> count_handles_by_pid(const std::vector<LockedHandle>& handles)
{
    std::map<DWORD, int> counts;
    for (const auto& handle : handles)
    {
        ++counts[handle.pid];
    }
    return counts;
}

std::vector<LockedHandle> filter_handles_by_paths(const std::vector<LockedHandle>& handles, const std::vector<std::wstring>& targets)
{
    std::vector<LockedHandle> filtered;
    filtered.reserve(handles.size());
    for (const auto& handle : handles)
    {
        if (path_matches_any_target(handle.path, targets))
        {
            filtered.push_back(handle);
        }
    }
    return filtered;
}

std::vector<ProcessResult> find_application_processes(const std::wstring& executable, bool include_children, bool* ok)
{
    std::vector<ProcessResult> result;

    NtdllExtensions nt_ext;
    bool query_ok = false;
    auto processes = nt_ext.processes_ex(&query_ok, /* include_modules */ false);
    if (ok != nullptr)
    {
        *ok = query_ok;
    }
    if (!query_ok)
    {
        // 枚举失败 ≠ 这个程序没在运行：调用方必须把 ok=false 汇入查询状态，
        // 否则受限环境里 `FileLocksmith.exe app.exe --kill` 会报"没有找到需要结束的进程"。
        return result;
    }

    auto same_path = [](const std::wstring& left, const std::wstring& right) {
        return !left.empty() && _wcsicmp(left.c_str(), right.c_str()) == 0;
    };

    std::set<DWORD> pids;
    for (const auto& process : processes)
    {
        if (same_path(process.image_path, executable))
        {
            pids.insert(process.pid);
        }
    }

    if (include_children && !pids.empty())
    {
        // 反复扫直到不再增长（进程树通常只有两三层，O(n^2) 在几百个进程规模下无所谓）
        bool grew = true;
        while (grew)
        {
            grew = false;
            for (const auto& process : processes)
            {
                if (pids.count(process.parent_pid) != 0 && pids.count(process.pid) == 0)
                {
                    pids.insert(process.pid);
                    grew = true;
                }
            }
        }
    }

    for (const auto& process : processes)
    {
        if (pids.count(process.pid) != 0)
        {
            result.push_back(ProcessResult{ process.name, process.pid, process.user, { process.image_path }, process.image_path, process.create_time });
        }
    }

    return result;
}

void merge_process_results(std::vector<ProcessResult>& into, const std::vector<ProcessResult>& extra)
{
    for (const auto& item : extra)
    {
        auto it = std::find_if(into.begin(), into.end(), [&](const ProcessResult& existing) { return existing.pid == item.pid; });
        if (it == into.end())
        {
            into.push_back(item);
            continue;
        }

        for (const auto& file : item.files)
        {
            if (std::find(it->files.begin(), it->files.end(), file) == it->files.end())
            {
                it->files.push_back(file);
            }
        }
    }
}

namespace
{
    // SHFileOperation 和 MoveFileEx 都要求完整路径：相对路径在 SHFileOperation 里没有
    // 明确定义的行为（README 的示例恰好就是 `FileLocksmith.exe report.docx --delete`
    // 这种相对写法）。统一在这里补成绝对路径。
    std::wstring absolute_path(const std::wstring& path)
    {
        std::vector<wchar_t> buffer(MAX_PATH * 2);
        for (;;)
        {
            const DWORD length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
            if (length == 0)
            {
                return path;  // 解析失败：原样返回，让系统调用给出它自己的错误码
            }
            if (length < buffer.size())
            {
                return std::wstring(buffer.data(), length);
            }
            buffer.resize(length);   // 缓冲区太小时返回的是"含结尾 \0 的所需长度"
        }
    }

    std::wstring describe_shell_error(int code)
    {
        switch (code)
        {
        case 0: return {};
        case ERROR_FILE_NOT_FOUND: return L"文件不存在";
        case ERROR_PATH_NOT_FOUND: return L"路径不存在";
        case ERROR_ACCESS_DENIED: return L"拒绝访问（权限不足或被只读属性挡住）";
        case ERROR_SHARING_VIOLATION: return L"文件正被占用";
        case ERROR_DIR_NOT_EMPTY: return L"目录不是空的";
        case ERROR_DISK_FULL: return L"磁盘空间不足";
        case 0x75: return L"操作被取消";               // DE_OPCANCELLED
        case 0x78: return L"拒绝访问";                 // DE_ACCESSDENIEDSRC
        case 0x7C: return L"文件或路径无效";            // DE_INVALIDFILES
        case 0x7E: return L"目标位置被一个同名文件挡住";  // DE_FLDDESTISFILE
        case 0x81: return L"文件名太长";                // DE_FILENAMETOOLONG
        default: break;
        }

        wchar_t buffer[128];
        swprintf(buffer, 128, L"错误码 %d (0x%X)", code, code);
        return buffer;
    }

    // 单条 SHFileOperation：列表只有一个路径，失败不会牵连别的路径。
    bool delete_one(const std::wstring& path, int& code)
    {
        const std::wstring full = absolute_path(path);
        std::vector<wchar_t> list(full.begin(), full.end());
        list.push_back(L'\0');
        list.push_back(L'\0');

        SHFILEOPSTRUCTW operation{};
        operation.wFunc = FO_DELETE;
        operation.pFrom = list.data();
        // FOF_ALLOWUNDO：进回收站（可撤销）；其余标志位是"别弹系统 UI，我们自己确认过"
        operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;

        const int status = SHFileOperationW(&operation);
        if (status == 0 && !operation.fAnyOperationsAborted)
        {
            code = 0;
            return true;
        }
        code = operation.fAnyOperationsAborted ? 0x75 : status;
        return false;
    }

    std::wstring failure_message(int code)
    {
        std::wstring message = describe_shell_error(code);
        return message.empty() ? L"未知错误" : message;
    }
}

DeleteReport delete_paths_report(const std::vector<std::wstring>& paths)
{
    DeleteReport report;
    for (const auto& path : paths)
    {
        int code = 0;
        if (delete_one(path, code))
        {
            report.done.push_back(path);
        }
        else
        {
            report.failures.push_back(DeleteFailure{ path, code, failure_message(code) });
        }
    }
    return report;
}

bool delete_paths(const std::vector<std::wstring>& paths, std::wstring& error, int* error_code)
{
    const DeleteReport report = delete_paths_report(paths);
    if (report.ok())
    {
        if (error_code != nullptr)
        {
            *error_code = 0;
        }
        error.clear();
        return true;
    }

    if (error_code != nullptr)
    {
        *error_code = report.failures.front().code;
    }
    error = report.failures.front().message;
    return false;
}

DeleteReport delete_on_reboot_report(const std::vector<std::wstring>& paths)
{
    DeleteReport report;
    for (const auto& path : paths)
    {
        // MOVEFILE_DELAY_UNTIL_REBOOT 会把删除操作写进 PendingFileRenameOperations，
        // 需要管理员权限；而且不进回收站。
        const std::wstring full = absolute_path(path);
        if (MoveFileExW(full.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
        {
            report.done.push_back(path);
            continue;
        }

        const auto code = static_cast<int>(GetLastError());
        std::wstring message = failure_message(code);
        if (code == ERROR_ACCESS_DENIED)
        {
            message += L"（“重启后删除”需要管理员权限）";
        }
        report.failures.push_back(DeleteFailure{ path, code, message });
    }
    return report;
}

bool delete_on_reboot(const std::vector<std::wstring>& paths, std::wstring& error)
{
    const DeleteReport report = delete_on_reboot_report(paths);
    if (report.ok())
    {
        error.clear();
        return true;
    }
    error = report.failures.front().message;
    return false;
}

bool is_file_locked_error(int code)
{
    // 只有"共享冲突"才是明确的"文件被别的进程占用、关句柄可能有用"。
    // 权限/属性/映射导致的失败去关句柄没有任何用（见 is_permission_error）。
    return code == ERROR_SHARING_VIOLATION;
}

bool is_permission_error(int code)
{
    return code == ERROR_ACCESS_DENIED ||     // 5：ACL / 只读属性 / 被映射
           code == 0x78 ||                    // DE_ACCESSDENIEDSRC
           code == 0x7E;                      // DE_FLDDESTISFILE（目标被同名文件挡住）
}

bool probe_delete_blocked_by_holder(const std::wstring& path, int* error_code)
{
    if (error_code != nullptr)
    {
        *error_code = 0;
    }

    // 以 DELETE 权限试打开：目标被别的进程独占占用时 CreateFileW 会返回共享冲突；
    // 而 ACL 拒绝 / 文件被当成 DLL 映射时返回的是拒绝访问 —— 后者强制关句柄没有用。
    const std::wstring full = absolute_path(path);
    HANDLE handle = CreateFileW(full.c_str(),
                                DELETE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr,
                                OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS,
                                nullptr);
    if (handle != INVALID_HANDLE_VALUE)
    {
        CloseHandle(handle);
        return false;   // 能拿到 DELETE 权限：失败原因不是"被占用"
    }

    const DWORD code = GetLastError();
    if (error_code != nullptr)
    {
        *error_code = static_cast<int>(code);
    }
    return code == ERROR_SHARING_VIOLATION;
}

bool is_path_present(const std::wstring& path)
{
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}
