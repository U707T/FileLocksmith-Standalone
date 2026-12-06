// FileLocksmith standalone
// Portions derived from Microsoft PowerToys (MIT License, (c) Microsoft Corporation).
#pragma once
#include "process_result.h"

// 一个指向被查询文件的文件句柄（用于"强制解除占用"）。
struct LockedHandle
{
    DWORD pid = 0;
    ULONG_PTR handle = 0;
    std::wstring path;         // 归一化后的用户路径
    std::wstring kernel_name;  // 内核路径（\Device\...）：关句柄前用它复核对象还是不是扫描时那个
};

struct LocksmithResult
{
    std::vector<ProcessResult> processes;
    // 指向目标文件的句柄。"强制解除占用"会逐个关掉它们。
    std::vector<LockedHandle> handles;
    // 枚举是否成功。false 表示"查不到"，而不是"没有占用" —— 调用方必须区别对待。
    bool handles_query_ok = false;
    bool processes_query_ok = false;
    // 传进来但没法解析的路径（不存在 / 没权限 / 不是本地磁盘上的对象）。
    // 这些路径不可能匹配到任何句柄，必须单独报出来，否则用户会以为"没有占用"。
    std::vector<std::wstring> unresolved_paths;
};

// Second version, checks handles towards files and all subfiles and folders of given dirs, if any.
//
// include_modules=false 时跳过"枚举每个进程的模块"这一步：慢的那部分就是它。
// --wait 的轮询用它做廉价检查，真正判定解锁前再跑一次完整的。
LocksmithResult find_locks(const std::vector<std::wstring>& paths, bool include_modules = true);

// 兼容接口：只要进程列表。
std::vector<ProcessResult> find_processes_recursive(const std::vector<std::wstring>& paths);

// 强制解除占用：把**别的进程**里指向目标文件的句柄关掉，但不结束那个进程。
//
// 原理是 DuplicateHandle(..., DUPLICATE_CLOSE_SOURCE)：把源进程的句柄复制到本进程
// 的同时关掉源句柄，于是文件锁被释放。需要对该进程有 PROCESS_DUP_HANDLE 权限。
// 代价：目标进程里那个句柄会变成悬空值，它下次使用该句柄时可能出错甚至崩溃。
//
// 关闭之前会复核句柄仍然指向扫描时的那个对象：句柄数值可能已经被目标进程关闭、
// 再被系统复用给别的对象，直接按数值关会关错东西（因此 skipped 单独计数）。
//
// 返回成功关闭的句柄数；failures 里是每个失败的原因；skipped（可空）是
// "句柄已失效/已被复用，因此没有关闭"的条数 —— 这些不算失败。
// summary（可空）按 PID 汇总关闭/跳过/失败情况，给 CLI 的 JSON 动作明细用；
// GUI 不需要，传 nullptr 即可。
struct HandleReleaseSummary
{
    DWORD pid = 0;
    size_t closed = 0;
    size_t stale = 0;      // 已失效/已被复用，没有关闭
    bool failed = false;
    std::wstring reason;   // 失败原因（同一个 PID 只记一次）
};
size_t release_handles(const std::vector<LockedHandle>& handles, std::vector<std::wstring>& failures, size_t* skipped = nullptr,
                       std::vector<HandleReleaseSummary>* summary = nullptr);

// 只读复核（零副作用）：逐条判断"如果现在强制解锁，这条句柄会被关闭 / 会被跳过 / 无法判断"。
// 与 release_handles 共用同一套"复制独立引用 + NtQueryObject 对象名比对"逻辑，但不关闭任何
// 源句柄，也不结束/影响任何进程 —— 只用于 --dry-run 预演。
// failure 非空表示无法打开目标进程（同一个 PID 只在第一条句柄上报一次，与 release_handles 一致）。
struct HandleProbe
{
    DWORD pid = 0;
    bool would_close = false;
    bool stale = false;
    std::wstring failure;
};
std::vector<HandleProbe> probe_handles_for_release(const std::vector<LockedHandle>& handles, size_t* stale = nullptr);

// 按 PID 统计句柄数（GUI 的"占用方式"列与 CLI JSON 的 "handles"/"kind" 字段共用同一算法）。
std::map<DWORD, int> count_handles_by_pid(const std::vector<LockedHandle>& handles);

// 只保留落在 targets 里的句柄：targets 是文件时按路径精确比较，是目录时按前缀比较
// （目录下文件的句柄 path 是"目录\文件"）。
//
// 删除失败后的"强制关句柄"只能动失败路径的占用者：一次扫描收集到的句柄里还包括
// 已删除成功路径、权限类失败路径的占用者，照全量集合关会超出用户在确认框里看到的
// 范围（"拔 U 盘"副作用扩大到无关程序）。
std::vector<LockedHandle> filter_handles_by_paths(const std::vector<LockedHandle>& handles, const std::vector<std::wstring>& targets);

// 把一个 exe 路径展开成"这个程序的所有进程"：镜像路径匹配的进程，
// include_children=true 时再加上它们的子进程、孙进程……
// ok 非空时回写"进程枚举是否成功"：失败时返回空列表，但调用方不能把它当成
// "这个程序没在运行"（受限环境里枚举可能被拒绝）。与 LocksmithResult 的
// processes_query_ok 语义一致。
std::vector<ProcessResult> find_application_processes(const std::wstring& executable, bool include_children, bool* ok = nullptr);

// 把 extra 里的进程合并进 into（按 PID 去重，files 取并集）
void merge_process_results(std::vector<ProcessResult>& into, const std::vector<ProcessResult>& extra);

// ---- 删除 ----------------------------------------------------------------
struct DeleteFailure
{
    std::wstring path;
    int code = 0;
    std::wstring message;
};

struct DeleteReport
{
    std::vector<std::wstring> done;   // 已经删掉 / 已经安排重启后删除的路径
    std::vector<DeleteFailure> failures;
    bool ok() const { return failures.empty(); }
};

// 逐条删除（进回收站）：每个路径单独调用 SHFileOperation，一条失败不会让
// 整批中止。返回"实际删掉的"和"每条失败的原因"。
//
// 之所以必须逐条：SHFileOperation 的语义是"列表里有一条无效路径就整单失败"，
// 而"先删掉一部分、剩下被占用"正是本工具最常见的场景 —— 用同一份列表重试会
// 一直报 ERROR_FILE_NOT_FOUND，剩下的文件再也删不掉。
DeleteReport delete_paths_report(const std::vector<std::wstring>& paths);

// 兼容接口：全部成功才返回 true；error / error_code 取第一条失败。
bool delete_paths(const std::vector<std::wstring>& paths, std::wstring& error, int* error_code = nullptr);

// 删除失败的错误码属于哪一类。只有 ERROR_SHARING_VIOLATION 才算"真的被占用"
// （强制关句柄可能有用）；权限/属性问题（拒绝访问、只读、被当成 DLL 映射）
// 去关别人的句柄没有任何用，不该引导用户做破坏性操作。
bool is_file_locked_error(int code);
bool is_permission_error(int code);

// 以 DELETE 权限试打开一次，判断"删除被占用挡住"还是"被权限挡住"：
//   *ERROR_SHARING_VIOLATION = 真的有进程占用（强制解锁可能有用）
//   *ERROR_ACCESS_DENIED     = 权限/映射导致（强制解锁没用，只能提权/结束进程）
// 返回 true 表示确实被占用。
bool probe_delete_blocked_by_holder(const std::wstring& path, int* error_code = nullptr);

bool is_path_present(const std::wstring& path);

// 安排"重启后删除"（不进回收站；需要管理员权限）。逐条安排，一条失败不中止其余。
DeleteReport delete_on_reboot_report(const std::vector<std::wstring>& paths);
bool delete_on_reboot(const std::vector<std::wstring>& paths, std::wstring& error);
