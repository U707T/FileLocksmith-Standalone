#include "gui_internal.h"

namespace gui::detail
{
    namespace
    {
        std::vector<std::wstring> existing_only(const std::vector<std::wstring>& paths)
        {
            std::vector<std::wstring> present;
            for (const auto& path : paths)
            {
                if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
                {
                    present.push_back(path);
                }
            }
            return present;
        }

        bool read_clipboard_text(std::wstring& text)
        {
            // 剪贴板可能正被别的程序（剪贴板管理器 / 输入法）短暂占用：重试几次再放弃。
            for (int attempt = 0; attempt < 5; ++attempt)
            {
                if (!OpenClipboard(ui().window))
                {
                    Sleep(20);
                    continue;
                }

                bool ok = false;
                if (IsClipboardFormatAvailable(CF_UNICODETEXT))
                {
                    if (HANDLE data = GetClipboardData(CF_UNICODETEXT))
                    {
                        if (const wchar_t* raw = static_cast<const wchar_t*>(GlobalLock(data)))
                        {
                            text.assign(raw);
                            GlobalUnlock(data);
                            ok = true;
                        }
                    }
                }
                CloseClipboard();
                return ok;
            }
            return false;
        }

        std::wstring trim_whitespace(const std::wstring& text)
        {
            size_t begin = 0;
            size_t end = text.size();
            while (begin < end &&
                   (text[begin] == L' ' || text[begin] == L'\t' || text[begin] == L'\r' || text[begin] == L'\n'))
            {
                ++begin;
            }
            while (end > begin &&
                   (text[end - 1] == L' ' || text[end - 1] == L'\t' || text[end - 1] == L'\r' || text[end - 1] == L'\n'))
            {
                --end;
            }
            return text.substr(begin, end - begin);
        }

        std::wstring strip_quotes(std::wstring text)
        {
            text = trim_whitespace(text);
            if (text.size() >= 2)
            {
                const wchar_t first = text.front();
                const wchar_t last = text.back();
                if ((first == L'"' && last == L'"') || (first == L'\'' && last == L'\''))
                {
                    text = trim_whitespace(text.substr(1, text.size() - 2));
                }
            }
            return text;
        }

        // 剪贴板文本 → 路径列表（A1）：
        //   * 按行切分（\r\n / \n / \r），兼容资源管理器「复制为路径」的带引号多行；
        //   * 去掉外层引号与首尾空白；
        //   * 兼容 `;` 分隔（环境变量风格）：只在整行不是一个已经存在的路径时才切，
        //     避免把文件名里合法带分号的单个路径拆坏。
        std::vector<std::wstring> parse_clipboard_paths(const std::wstring& text)
        {
            std::vector<std::wstring> paths;
            auto add = [&](const std::wstring& candidate) {
                std::wstring path = strip_quotes(candidate);
                if (!path.empty())
                {
                    paths.push_back(std::move(path));
                }
            };

            std::wstring line;
            auto flush = [&]() {
                std::wstring current = strip_quotes(line);
                line.clear();
                if (current.empty())
                {
                    return;
                }
                if (GetFileAttributesW(current.c_str()) == INVALID_FILE_ATTRIBUTES &&
                    current.find(L';') != std::wstring::npos)
                {
                    size_t start = 0;
                    while (start <= current.size())
                    {
                        const size_t end = current.find(L';', start);
                        const std::wstring part = end == std::wstring::npos ? current.substr(start)
                                                                            : current.substr(start, end - start);
                        add(part);
                        if (end == std::wstring::npos)
                        {
                            break;
                        }
                        start = end + 1;
                    }
                }
                else
                {
                    add(current);
                }
            };

            for (wchar_t ch : text)
            {
                if (ch == L'\r' || ch == L'\n')
                {
                    flush();
                }
                else if (ch != L'\uFEFF')   // 有些程序复制文本时带 BOM
                {
                    line.push_back(ch);
                }
            }
            flush();
            return paths;
        }

        std::wstring describe_failures(const std::vector<DeleteFailure>& failures, size_t max_shown)
        {
            std::wstring text;
            size_t shown = 0;
            for (const auto& failure : failures)
            {
                if (shown >= max_shown)
                {
                    text += L"  …还有 " + std::to_wstring(failures.size() - shown) + L" 个\n";
                    break;
                }
                text += L"  " + failure.path + L"：" + failure.message + L"\n";
                ++shown;
            }
            return text;
        }

        std::wstring handle_kind_text(DWORD pid)
        {
            int count = 0;
            for (const auto& handle : ui().handles)
            {
                if (handle.pid == pid)
                {
                    ++count;
                }
            }
            return count > 0 ? L"句柄 ×" + std::to_wstring(count) : L"模块映射";
        }

        std::wstring process_list_text(const std::vector<ProcessResult>& targets, size_t max_shown)
        {
            std::wstring list;
            for (size_t i = 0; i < targets.size() && i < max_shown; ++i)
            {
                list += L"  " + targets[i].name + L" (PID " + std::to_wstring(targets[i].pid) + L")\n";
            }
            if (targets.size() > max_shown)
            {
                list += L"  …还有 " + std::to_wstring(targets.size() - max_shown) + L" 个\n";
            }
            return list;
        }

        // reasons 是"原因文案 → 次数"。跳过有两种语义（进程已退出/PID 复用、
        // 系统关键进程保护），GUI 必须保留原因，不能一律说成"已退出"：
        // 那会把"拒绝执行"误导成"目标已经不在"。
        std::wstring describe_reason_counts(const std::map<std::wstring, size_t>& reasons)
        {
            std::wstring text;
            for (const auto& [reason, count] : reasons)
            {
                if (!text.empty())
                {
                    text += L"；";
                }
                text += reason;
                if (count > 1)
                {
                    text += L" ×" + std::to_wstring(count);
                }
            }
            return text;
        }

        // 删除动作结束后刷新模型：把"已经删掉的"和"已经安排重启后删除的"从检查列表里移除，
        // 剩下的（失败还在的）继续保留并重扫。action_note 会由重扫完成消息合并进状态栏。
        void refresh_after_delete(const std::vector<std::wstring>& handled)
        {
            auto& list = ui().paths;
            list.erase(std::remove_if(list.begin(), list.end(), [&](const std::wstring& path) {
                           if (std::find(handled.begin(), handled.end(), path) != handled.end())
                           {
                               return true;
                           }
                           // 不在 handled 里但文件已经不存在的（并发删除 / 别的程序删了）也移除
                           return GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
                       }),
                       list.end());
            ++ui().input_generation;
            rebuild_app_targets();
            update_header();

            if (list.empty())
            {
                ui().results.clear();
                ui().handles.clear();
                ui().handles_query_ok = false;
                ui().processes_query_ok = false;
                ui().result_valid = false;
                fill_list();
                update_button_states();
                update_menu_state();
                // 没有重扫就不会有完成消息来合并 action_note：直接显示。
                if (!ui().action_note.empty())
                {
                    set_status(ui().action_note);
                    ui().action_note.clear();
                }
            }
            else
            {
                start_search();
            }
        }

        bool operation_still_current(uint64_t generation, const wchar_t* action)
        {
            if (generation == ui().input_generation)
            {
                return true;
            }
            set_status(std::wstring(action) + L"：检查内容已经变了（有新路径加入），请重新检查后再操作。");
            return false;
        }
    }

    void kill_selected()
    {
        if (!ensure_result_action(L"结束进程"))
        {
            return;
        }

        const auto rows = selected_rows();
        if (rows.empty())
        {
            set_status(L"请先在列表里选中进程（按住 Ctrl / Shift 可以多选）。");
            return;
        }

        // 快照：确认框打开期间如果收到的新的扫描结果/新的拖入，按快照执行而不是按行号
        std::vector<ProcessResult> targets;
        for (int row : rows)
        {
            if (const auto* process = result_at(row))
            {
                targets.push_back(*process);
            }
        }
        if (targets.empty())
        {
            set_status(L"选中的行已经没有对应的进程了，请重新检查。");
            return;
        }

        const std::wstring question = L"确定要结束下面 " + std::to_wstring(targets.size()) + L" 个进程吗？\n\n" +
                                      process_list_text(targets, 8) + L"\n进程里的未保存数据会丢失。";
        const uint64_t generation = ui().input_generation;
        if (MessageBoxW(ui().window, question.c_str(), L"结束进程", MB_YESNO | MB_ICONWARNING) != IDYES)
        {
            return;
        }
        if (!operation_still_current(generation, L"结束进程"))
        {
            return;
        }

        size_t killed = 0;
        size_t skipped = 0;
        size_t failed = 0;
        std::map<std::wstring, size_t> skip_reasons;
        std::wstring reasons;
        for (const auto& process : targets)
        {
            std::wstring reason;
            switch (app::terminate_process_checked(process.pid, process.image_path, process.create_time, reason))
            {
            case app::TerminateResult::ok:
                ++killed;
                break;
            case app::TerminateResult::skipped:
                ++skipped;
                ++skip_reasons[reason];
                break;
            case app::TerminateResult::failed:
                ++failed;
                if (reasons.size() < 400)
                {
                    reasons += L"  " + process.name + L" (PID " + std::to_wstring(process.pid) + L")：" + reason + L"\n";
                }
                break;
            }
        }

        std::wstring note = L"已结束 " + std::to_wstring(killed) + L" 个进程";
        if (skipped > 0)
        {
            note += L"，" + std::to_wstring(skipped) + L" 个已跳过：" + describe_reason_counts(skip_reasons);
        }
        if (failed > 0)
        {
            note += L"，" + std::to_wstring(failed) + L" 个无法结束：" + reasons;
        }
        note += L"；";
        ui().action_note = note;
        start_search();
    }

    void kill_all()
    {
        if (!ensure_result_action(L"结束全部进程"))
        {
            return;
        }

        if (ui().results.empty())
        {
            return;
        }

        std::vector<ProcessResult> targets = ui().results;   // 快照
        // 一次可能结束几十个进程（.lnk/.exe 展开会把该程序的运行实例与子进程一起并入），
        // 只给数量的确认框不足以让用户判断 —— 和「结束进程」一样列出前几个名字/PID。
        std::wstring question = L"确定要结束全部 " + std::to_wstring(targets.size()) + L" 个进程吗？\n\n" +
                                process_list_text(targets, 8);
        if (!ui().app_targets.empty())
        {
            question += L"\n其中 " + std::to_wstring(ui().app_targets.size()) +
                        L" 个程序按 .lnk/.exe 展开成了「所有运行实例及子进程」（启动参数不参与匹配，同名 exe 的其它实例也在其中）。\n";
        }
        question += L"\n进程里的未保存数据会丢失。";
        const uint64_t generation = ui().input_generation;
        if (MessageBoxW(ui().window, question.c_str(), L"结束全部进程", MB_YESNO | MB_ICONWARNING) != IDYES)
        {
            return;
        }
        if (!operation_still_current(generation, L"结束全部进程"))
        {
            return;
        }

        size_t killed = 0;
        size_t skipped = 0;
        size_t failed = 0;
        std::map<std::wstring, size_t> skip_reasons;
        std::map<std::wstring, size_t> fail_reasons;
        for (const auto& process : targets)
        {
            std::wstring reason;
            switch (app::terminate_process_checked(process.pid, process.image_path, process.create_time, reason))
            {
            case app::TerminateResult::ok: ++killed; break;
            case app::TerminateResult::skipped: ++skipped; ++skip_reasons[reason]; break;
            case app::TerminateResult::failed: ++failed; ++fail_reasons[reason]; break;
            }
        }

        std::wstring note = L"已结束 " + std::to_wstring(killed) + L" 个进程";
        if (skipped > 0)
        {
            note += L"，" + std::to_wstring(skipped) + L" 个已跳过：" + describe_reason_counts(skip_reasons);
        }
        if (failed > 0)
        {
            note += L"，无法结束 " + std::to_wstring(failed) + L" 个：" + describe_reason_counts(fail_reasons);
        }
        note += L"；";
        ui().action_note = note;
        start_search();
    }

    void force_unlock()
    {
        if (!ensure_result_action(L"强制解锁"))
        {
            return;
        }

        // 选中了进程就只关这些进程的句柄，没选才动全部（多选之后必须区分，否则会误伤）
        std::vector<LockedHandle> targets;
        const auto rows = selected_rows();
        if (rows.empty())
        {
            targets = ui().handles;
        }
        else
        {
            std::set<DWORD> selected_pids;
            for (int row : rows)
            {
                if (const auto* process = result_at(row))
                {
                    selected_pids.insert(process->pid);
                }
            }
            for (const auto& handle : ui().handles)
            {
                if (selected_pids.count(handle.pid) != 0)
                {
                    targets.push_back(handle);
                }
            }
        }

        if (targets.empty())
        {
            set_status(ui().results.empty() ? L"没有可解锁的占用。"
                                            : (rows.empty() ? L"只找到模块映射（文件被当成 DLL/EXE 加载进去了），这种情况没法强制解除，只能结束进程。"
                                                            : L"选中的进程只持有模块映射（文件被当成 DLL/EXE 加载），没有可关闭的句柄 —— 只能结束进程。"));
            return;
        }

        const std::wstring scope = rows.empty()
                                       ? L"全部进程"
                                       : L"选中的 " + std::to_wstring(rows.size()) + L" 个进程";

        std::wstring question = L"强制解除占用？\n\n"
                                L"将关闭" + scope + L"持有的 " + std::to_wstring(targets.size()) + L" 个文件句柄，不会结束任何进程。\n\n"
                                L"⚠ 这相当于“不结束程序就直接拔掉 U 盘”：持有该句柄的程序之后可能报错、\n"
                                L"   显示异常甚至崩溃，未保存的数据也可能丢失。\n\n"
                                L"请先保存工作；能结束进程时优先用“结束进程”。\n\n确定继续吗？";
        const uint64_t generation = ui().input_generation;
        if (MessageBoxW(ui().window, question.c_str(), L"强制解除占用", MB_YESNO | MB_ICONWARNING) != IDYES)
        {
            return;
        }
        if (!operation_still_current(generation, L"强制解除占用"))
        {
            return;
        }

        std::vector<std::wstring> failures;
        size_t skipped = 0;
        const auto closed = release_handles(targets, failures, &skipped);

        std::wstring note = L"已强制关闭 " + std::to_wstring(closed) + L"/" + std::to_wstring(targets.size()) + L" 个句柄";
        if (skipped > 0)
        {
            note += L"（" + std::to_wstring(skipped) + L" 个已失效/已被复用，跳过）";
        }
        if (!failures.empty())
        {
            note += L"（" + std::to_wstring(failures.size()) + L" 个失败，多半是权限不足）";
        }
        note += L"；";
        ui().action_note = note;

        // 关过句柄之后这批数值一律作废：重扫会重新采集，期间不允许再拿旧值操作。
        ui().handles.clear();
        ui().handles_query_ok = false;
        ui().result_valid = false;
        update_button_states();
        update_menu_state();
        start_search();
    }

    void run_delete(const std::vector<std::wstring>& requested, bool already_released_handles)
    {
        const std::vector<std::wstring> present = existing_only(requested);
        if (present.empty())
        {
            ui().action_note = L"这些路径已经不存在；";
            refresh_after_delete(requested);
            return;
        }

        DeleteReport report = delete_paths_report(present);

        std::vector<std::wstring> locked;
        std::vector<DeleteFailure> other;
        for (const auto& failure : report.failures)
        {
            if (!is_path_present(failure.path))
            {
                continue;   // 已经不在了：当作完成
            }
            // 共享冲突，或者"以 DELETE 权限试打开"确实撞上别人的占用，都算"被占用"。
            // 后者用来兜住 SHFileOperation 把"被占用"报成"拒绝访问"的情况。
            if (is_file_locked_error(failure.code) || probe_delete_blocked_by_holder(failure.path))
            {
                locked.push_back(failure.path);
            }
            else
            {
                other.push_back(failure);
            }
        }

        if (!locked.empty() && !already_released_handles && !ui().handles.empty())
        {
            // 只关"删除失败且仍然存在的路径"的占用者。整次扫描的 ui().handles 里还有
            // 已删除成功路径、权限类失败路径的句柄：对它们动手既超出确认框承诺的范围，
            // 又会让已删掉的路径在复核时被误报成"句柄已失效/被复用"。
            const auto release_targets = filter_handles_by_paths(ui().handles, locked);
            if (release_targets.empty())
            {
                // 失败路径没有对应的可关闭句柄（占用可能来自模块映射，或枚举不完整）：
                // 不要引导用户去关别的路径的句柄，走后面的"重启后删除"确认。
                ui().action_note = L"删除失败：" +
                                   (report.failures.empty() ? L"文件正被占用" : report.failures.front().message) + L"；";
            }
            else
            {
                // 第 2 道确认：强制关别人的句柄会影响别的程序，不能替用户点头
                std::set<DWORD> holder_pids;
                for (const auto& handle : release_targets)
                {
                    holder_pids.insert(handle.pid);
                }
                std::wstring holders;
                size_t holder_count = 0;
                for (const auto& process : ui().results)
                {
                    if (holder_pids.count(process.pid) == 0)
                    {
                        continue;
                    }
                    ++holder_count;
                    if (holder_count > 8)
                    {
                        continue;
                    }
                    holders += L"  " + process.name + L" (PID " + std::to_wstring(process.pid) + L")\n";
                }
                if (holder_count > 8)
                {
                    holders += L"  …还有 " + std::to_wstring(holder_count - 8) + L" 个进程\n";
                }

                const std::wstring reason = report.failures.empty() ? L"文件正被占用" : report.failures.front().message;
                const std::wstring question =
                    L"删除失败：" + reason + L"\n\n"
                    L"要强制关闭占用者的文件句柄后再删一次吗？\n\n"
                    L"将关闭 " + std::to_wstring(release_targets.size()) + L" 个句柄（只涉及让上面这些路径删不掉的进程）：\n" + holders +
                    L"\n⚠ 风险：这相当于不结束程序就直接拔 U 盘 —— 它们之后可能报错、崩溃，\n"
                    L"   或者丢掉未保存的数据。这一步不会结束任何进程。\n\n"
                    L"如果不想动它们，点「否」，改用「结束进程」或「全部结束」。";

                if (MessageBoxW(ui().window, question.c_str(), L"删除文件 — 需要强制解除占用", MB_YESNO | MB_ICONEXCLAMATION) != IDYES)
                {
                    // 第一轮可能已经删掉了别的路径：取消也要把那些从检查列表里移除，
                    // 但删除失败、仍在磁盘上的路径必须留下（传 report.done，不是 requested）。
                    ui().action_note = L"已取消删除（文件仍被占用）：" + reason + L"；";
                    refresh_after_delete(report.done);
                    return;
                }

                std::vector<std::wstring> release_failures;
                size_t skipped = 0;
                const auto closed = release_handles(release_targets, release_failures, &skipped);

                // 关过的句柄值一律作废：重试失败、取消重启删除之后都不能再拿它们操作。
                ui().handles.clear();
                ui().handles_query_ok = false;
                ui().result_valid = false;
                update_button_states();
                update_menu_state();

                std::vector<std::wstring> retry;
                for (const auto& path : locked)
                {
                    if (is_path_present(path))
                    {
                        retry.push_back(path);
                    }
                }
                const DeleteReport retried = retry.empty() ? DeleteReport{} : delete_paths_report(retry);
                report.done.insert(report.done.end(), retried.done.begin(), retried.done.end());
                report.failures = retried.failures;
                for (const auto& failure : other)
                {
                    report.failures.push_back(failure);
                }

                ui().action_note = L"已强制关闭 " + std::to_wstring(closed) + L"/" + std::to_wstring(release_targets.size()) +
                                   L" 个句柄" +
                                   (skipped > 0 ? L"（" + std::to_wstring(skipped) + L" 个已失效/已被复用，跳过）" : L"") +
                                   L"（只关闭了删除失败路径的占用者）；";
            }
        }
        else if (!other.empty() && locked.empty())
        {
            // 权限/属性类失败：强制关句柄不会有任何用，不要引导用户做破坏性动作。
            ui().action_note = L"删除失败：" + other.front().message +
                               L"（这不是“被占用”能解决的问题：可能是权限 / 只读属性 / 文件被当成 DLL 映射；"
                               L"可试「以管理员身份重启」或检查文件属性）；";
            // 已删掉的成功路径要从检查列表移除，失败且仍在的路径必须留下。
            refresh_after_delete(report.done);
            return;
        }

        if (report.ok())
        {
            ui().action_note += L"已删除 " + std::to_wstring(report.done.size()) + L" 个路径；";
            refresh_after_delete(requested);
            return;
        }

        // 第 3 道确认：重启后删除（只处理仍然存在的失败路径）
        std::vector<std::wstring> leftovers;
        for (const auto& failure : report.failures)
        {
            if (is_path_present(failure.path))
            {
                leftovers.push_back(failure.path);
            }
        }
        if (leftovers.empty())
        {
            ui().action_note += L"已删除 " + std::to_wstring(report.done.size()) + L" 个路径；";
            refresh_after_delete(requested);
            return;
        }

        const std::wstring reason = report.failures.empty() ? L"未知原因" : report.failures.front().message;
        const std::wstring question =
            L"删除失败：" + reason + L"\n\n"
            L"要不要安排「重启后删除」？\n\n"
            L"• 会写进系统的 PendingFileRenameOperations，重启时自动删除\n"
            L"• 不进回收站 —— 删掉就找不回来了\n"
            L"• 需要管理员权限，而且重启之前文件仍然在\n\n"
            L"将处理下面这些路径：\n" + describe_failures(report.failures, 8);

        if (MessageBoxW(ui().window, question.c_str(), L"删除文件 — 重启后删除（不可还原）", MB_YESNO | MB_ICONWARNING) != IDYES)
        {
            ui().action_note = L"删除已取消：" + reason + L"（已删除的路径不受影响）；";
            // 只移除真正删掉的路径：取消重启后删除时失败路径还在磁盘上，
            // 传 requested 会把它们也从检查列表清空，用户以为没在处理任何文件。
            refresh_after_delete(report.done);
            return;
        }

        const DeleteReport scheduled = delete_on_reboot_report(leftovers);
        std::vector<std::wstring> handled = report.done;
        handled.insert(handled.end(), scheduled.done.begin(), scheduled.done.end());

        std::wstring note = L"已安排 " + std::to_wstring(scheduled.done.size()) + L" 个路径在重启后删除";
        if (!scheduled.failures.empty())
        {
            note += L"，" + std::to_wstring(scheduled.failures.size()) + L" 个失败：" + describe_failures(scheduled.failures, 4);
        }
        note += L"；";
        ui().action_note += note;
        refresh_after_delete(handled);
    }

    std::wstring describe_paths_for_dialog(const std::vector<std::wstring>& paths)
    {
        constexpr size_t max_shown = 10;
        std::wstring text;
        const size_t count = std::min(paths.size(), max_shown);
        for (size_t i = 0; i < count; ++i)
        {
            const auto& path = paths[i];
            const DWORD attributes = GetFileAttributesW(path.c_str());
            const bool is_directory = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            text += L"  " + path + L"\n";
            if (is_directory)
            {
                text += L"      ↑ 文件夹：里面的内容会一起删除\n";
            }
        }
        if (paths.size() > count)
        {
            text += L"  …以及另外 " + std::to_wstring(paths.size() - count) + L" 个路径\n";
        }
        return text;
    }

    void delete_checked_paths()
    {
        if (!ensure_path_action(L"删除检查的文件"))
        {
            return;
        }

        const std::vector<std::wstring> requested = ui().paths;   // 快照：确认后按它删除

        const std::wstring question =
            L"确定要删除下面 " + std::to_wstring(requested.size()) + L" 个路径吗？\n\n" +
            describe_paths_for_dialog(requested) +
            L"\n删除后它们会进入回收站，可以从回收站还原。\n"
            L"（如果该驱动器禁用了回收站，则会变成永久删除）\n\n"
            L"若文件正被程序占用，下一步会单独问你一次 —— 那一步才会去动别人的句柄。";

        const uint64_t generation = ui().input_generation;
        if (MessageBoxW(ui().window, question.c_str(), L"删除文件 — 确认删除", MB_YESNO | MB_ICONWARNING) != IDYES)
        {
            set_status(L"已取消删除。");
            return;
        }
        if (!operation_still_current(generation, L"删除文件"))
        {
            return;
        }

        run_delete(requested, false);
    }

    void open_file_location()
    {
        if (!ensure_result_action(L"打开所在位置"))
        {
            return;
        }

        // 多选时按顺序打开每一个（资源管理器会自己并成窗口）
        const auto rows = selected_rows();
        bool opened = false;
        for (int row : rows)
        {
            const auto* process = result_at(row);
            if (process == nullptr || process->files.empty())
            {
                continue;
            }

            std::wstring parameters = L"/select,\"" + process->files.front() + L"\"";
            ShellExecuteW(ui().window, L"open", L"explorer.exe", parameters.c_str(), nullptr, SW_SHOWNORMAL);
            opened = true;
        }

        if (!opened)
        {
            set_status(L"选中的行里没有可定位的文件。");
        }
    }

    void open_process_location()
    {
        if (!ensure_result_action(L"打开进程所在位置"))
        {
            return;
        }

        // 与「打开检查的文件位置」区分：这里定位的是选中进程自己的 exe（B6）。
        const auto rows = selected_rows();
        bool opened = false;
        for (int row : rows)
        {
            const auto* process = result_at(row);
            if (process == nullptr || process->image_path.empty())
            {
                continue;
            }

            std::wstring parameters = L"/select,\"" + process->image_path + L"\"";
            ShellExecuteW(ui().window, L"open", L"explorer.exe", parameters.c_str(), nullptr, SW_SHOWNORMAL);
            opened = true;
        }

        if (!opened)
        {
            set_status(L"选中的行里没有可定位的进程路径（拿不到镜像路径，可能是受保护进程）。");
        }
    }

    void copy_selected(bool exe_path, bool pid_only, bool whole_row)
    {
        if (!ensure_result_action(L"复制结果"))
        {
            return;
        }

        const auto rows = selected_rows();
        std::wstring text;
        for (int row : rows)
        {
            const auto* process = result_at(row);
            if (process == nullptr)
            {
                continue;
            }

            if (!text.empty())
            {
                text += L"\r\n";
            }

            if (exe_path)
            {
                text += process->image_path.empty() ? process->name : process->image_path;
            }
            else if (pid_only)
            {
                text += std::to_wstring(process->pid);
            }
            else
            {
                text += process->name + L"\t" + std::to_wstring(process->pid) + L"\t" + process->user + L"\t" +
                        handle_kind_text(process->pid) + L"\t" + join(process->files, L"; ");
            }
        }

        if (text.empty())
        {
            set_status(L"没有可复制的内容（先选中几行）。");
            return;
        }

        if (copy_to_clipboard(text))
        {
            set_status(L"已复制 " + std::to_wstring(rows.size()) + L" 行到剪贴板。");
        }
        else
        {
            set_status(L"复制失败：剪贴板正被其它程序占用，请稍后重试。");
        }
    }

    bool copy_to_clipboard(const std::wstring& text)
    {
        if (text.empty() || !OpenClipboard(ui().window))
        {
            return false;
        }

        bool ok = false;
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes))
        {
            if (void* target = GlobalLock(memory))
            {
                memcpy(target, text.c_str(), bytes);
                GlobalUnlock(memory);
                // 成功后所有权归系统
                ok = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
                if (!ok)
                {
                    GlobalFree(memory);
                }
            }
            else
            {
                GlobalFree(memory);
            }
        }
        CloseClipboard();
        return ok;
    }

    void show_list_menu()
    {
        const bool has_selection = !selected_rows().empty();
        const bool result_actions_enabled = !is_search_busy() && ui().result_valid &&
                                            ui().handles_query_ok && ui().processes_query_ok;

        HMENU menu = CreatePopupMenu();
        if (menu == nullptr)
        {
            return;
        }

        const UINT state = (result_actions_enabled && has_selection) ? MF_ENABLED : MF_GRAYED;
        AppendMenuW(menu, MF_STRING | state, IDM_LIST_KILL, L"结束选中的进程(&K)");
        // 「文件」与「进程」两个位置分开写清楚：以前只有"打开所在位置"，用户分不清
        // 定位的是被检查的文件还是进程自己的 exe（B6）。
        AppendMenuW(menu, MF_STRING | state, IDM_LIST_LOCATE, L"打开检查的文件位置(&L)");
        AppendMenuW(menu, MF_STRING | state, IDM_LIST_OPEN_PROCESS_LOCATION, L"打开进程所在位置(&E)");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | state, IDM_LIST_COPY_EXE, L"复制进程路径(&P)");
        AppendMenuW(menu, MF_STRING | state, IDM_LIST_COPY_PID, L"复制 PID(&I)");
        AppendMenuW(menu, MF_STRING | state, IDM_LIST_COPY_ROW, L"复制整行(&R)");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_LIST_SELECT_ALL, L"全选(&A)");

        POINT cursor{};
        GetCursorPos(&cursor);
        const int command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, cursor.x, cursor.y, 0, ui().window, nullptr);
        DestroyMenu(menu);

        if (command != 0)
        {
            SendMessageW(ui().window, WM_COMMAND, static_cast<WPARAM>(command), 0);
        }
    }

    bool pick_files(std::vector<std::wstring>& chosen)
    {
        // 多选时缓冲区格式是 "目录\0文件1\0文件2\0\0"；单选时就是完整路径
        std::vector<wchar_t> buffer(32 * 1024, L'\0');

        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = ui().window;
        dialog.lpstrFilter = L"所有文件\0*.*\0\0";
        dialog.lpstrFile = buffer.data();
        dialog.nMaxFile = static_cast<DWORD>(buffer.size());
        dialog.lpstrTitle = L"选择要检查的文件（可多选）";
        dialog.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

        if (!GetOpenFileNameW(&dialog))
        {
            return false;
        }

        const std::wstring first(buffer.data());
        const wchar_t* item = buffer.data() + first.size() + 1;
        if (*item == L'\0')
        {
            chosen.push_back(first);
            return true;
        }

        while (*item != L'\0')
        {
            const std::wstring name(item);
            chosen.push_back(first + L"\\" + name);
            item += name.size() + 1;
        }
        return true;
    }

    bool pick_folder(std::wstring& chosen)
    {
        // BIF_NEWDIALOGSTYLE 需要调用线程已初始化 COM
        const HRESULT com_status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        BROWSEINFOW browse{};
        browse.hwndOwner = ui().window;
        browse.lpszTitle = L"选择要检查的文件夹";
        browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;

        bool ok = false;
        if (LPITEMIDLIST item = SHBrowseForFolderW(&browse))
        {
            wchar_t path[MAX_PATH * 2]{};
            if (SHGetPathFromIDListW(item, path))
            {
                chosen = path;
                ok = true;
            }
            CoTaskMemFree(item);
        }

        if (SUCCEEDED(com_status))
        {
            CoUninitialize();
        }
        return ok;
    }

    void add_files_via_dialog(bool replace)
    {
        std::vector<std::wstring> chosen;
        if (pick_files(chosen))
        {
            add_paths(chosen, replace);
        }
    }

    void add_folder_via_dialog(bool replace)
    {
        std::wstring chosen;
        if (pick_folder(chosen))
        {
            add_paths({ chosen }, replace);
        }
    }

    void paste_paths_from_clipboard()
    {
        std::wstring text;
        if (!read_clipboard_text(text))
        {
            set_status(L"粘贴失败：剪贴板里没有文本，或正被其它程序占用（稍后再试一次）。");
            return;
        }

        const auto paths = parse_clipboard_paths(text);
        if (paths.empty())
        {
            set_status(L"剪贴板里没有可识别的路径（每行一个路径，也支持带引号或分号分隔）。");
            return;
        }

        // 追加而不是替换：粘贴通常是为了在现有检查上补几个路径；想重新开始用拖放/检查文件。
        add_paths(paths, /* replace */ false);
        set_status(L"已从剪贴板追加 " + std::to_wstring(paths.size()) + L" 个路径（打不开的路径会在结果里列出）。");
    }

    void restart_elevated()
    {
        auto args = ui().paths;
        if (args.empty())
        {
            args.push_back(L"--gui");
        }
        if (!app::relaunch_elevated(args))
        {
            set_status(L"提权被取消，或无法获取管理员权限。");
            return;
        }
        PostMessageW(ui().window, WM_CLOSE, 0, 0);
    }
}
