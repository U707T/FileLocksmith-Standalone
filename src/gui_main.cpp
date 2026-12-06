#include "gui.h"
#include "gui_internal.h"

namespace gui::detail
{
    namespace
    {
        // 状态栏里的"打不开的路径"示例：最多两个，末尾给完整列表的入口（B2）。
        // 只给数量时用户不知道是哪个路径没被检查 —— 那可能正是他关心的那个。
        std::wstring unresolved_examples(const std::vector<std::wstring>& paths)
        {
            std::wstring text;
            const size_t shown = std::min<size_t>(paths.size(), 2);
            for (size_t i = 0; i < shown; ++i)
            {
                if (!text.empty())
                {
                    text += L"、";
                }
                text += paths[i];
            }
            if (paths.size() > shown)
            {
                text += L" 等";
            }
            return text;
        }
    }

    HWND find_other_instance()
    {
        struct Context
        {
            DWORD current_pid;
            HWND found;
        } context{ GetCurrentProcessId(), nullptr };

        EnumWindows(
            [](HWND hwnd, LPARAM param) -> BOOL {
                auto ctx = reinterpret_cast<Context*>(param);
                wchar_t class_name[64]{};
                if (GetClassNameW(hwnd, class_name, 64) == 0 || wcscmp(class_name, WndClassName) != 0)
                {
                    return TRUE;
                }

                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (pid != ctx->current_pid)
                {
                    ctx->found = hwnd;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&context));

        return context.found;
    }

    bool send_paths_to_instance(HWND target, const std::vector<std::wstring>& paths, bool append)
    {
        auto payload = join(paths, L"\n");
        COPYDATASTRUCT data{};
        data.dwData = append ? FL_COPYDATA_MAGIC_APPEND : FL_COPYDATA_MAGIC;
        data.cbData = static_cast<DWORD>((payload.size() + 1) * sizeof(wchar_t));
        data.lpData = const_cast<wchar_t*>(payload.c_str());
        return SendMessageW(target, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data)) != 0;
    }

    void handle_search_done(SearchPayload* raw_payload)
    {
        std::unique_ptr<SearchPayload> payload(raw_payload);
        if (payload == nullptr || payload->job_id != ui().active_job_id)
        {
            return;
        }

        // 破坏性动作的结果说明（"已结束 N 个进程"…）在动作之后立刻进入重扫，
        // 会被"正在扫描…"覆盖；这里把它拼到最终状态文字前面，保证用户看得到。
        auto apply_action_note = [](std::wstring text) {
            if (!ui().action_note.empty())
            {
                text = ui().action_note + text;
                ui().action_note.clear();
            }
            return text;
        };

        // worker 在投递完成消息后仍然是 joinable；在主线程消费 payload 时回收它，
        // 不让后台线程跨越窗口/CRT 的生命周期。
        if (ui().worker.joinable())
        {
            ui().worker.join();
        }
        ui().worker_running.store(false);
        KillTimer(ui().window, BUSY_TIMER_ID);
        set_busy(false);

        const bool current_input = payload->input_generation == ui().input_generation;
        if (!current_input)
        {
            // 路径模型已经变了：旧任务的结果一律作废，不能把旧文件的结果留在列表里。
            ui().results.clear();
            ui().handles.clear();
            ui().handles_query_ok = false;
            ui().processes_query_ok = false;
            ui().result_valid = false;
            ui().unresolved_paths.clear();
            fill_list();
            update_menu_state();

            if (ui().search_pending)
            {
                ui().search_pending = false;
                start_search();   // action_note 留给新一轮完成消息合并
            }
            else if (!ui().action_note.empty())
            {
                set_status(ui().action_note);
                ui().action_note.clear();
            }
            return;
        }

        const bool query_ok = payload->error.empty() &&
                              payload->locks.handles_query_ok &&
                              payload->locks.processes_query_ok;
        if (!query_ok)
        {
            // 异常或任一查询阶段失败时，清掉旧结果和旧句柄。旧句柄值不能继续用于
            // 强制解锁，否则 PID/句柄复用后可能操作到错误资源。
            ui().results.clear();
            ui().handles.clear();
            ui().handles_query_ok = payload->locks.handles_query_ok;
            ui().processes_query_ok = payload->locks.processes_query_ok;
            ui().result_valid = false;
            ui().unresolved_paths.clear();
            fill_list();
            update_menu_state();

            if (!payload->error.empty())
            {
                set_status(apply_action_note(payload->error));
            }
            else if (!payload->locks.handles_query_ok)
            {
                set_status(apply_action_note(L"句柄枚举失败：结果不可信，请在「工具」菜单里选「以管理员身份重启」后重试。"));
            }
            else
            {
                set_status(apply_action_note(L"进程枚举失败：结果不完整，请重新检查或在「工具」菜单里选「以管理员身份重启」。"));
            }
        }
        else
        {
            ui().results = payload->locks.processes;
            ui().handles = payload->locks.handles;
            // 路径模型就绪后才有一份可信的"未检查路径"清单：状态栏给示例，完整列表在
            // 「文件 → 查看未检查的路径…」（B2）。
            ui().unresolved_paths = payload->locks.unresolved_paths;
            ui().handles_query_ok = true;
            ui().processes_query_ok = true;
            ui().result_valid = true;
            fill_list();

            const auto unresolved = payload->locks.unresolved_paths.size();
            if (ui().results.empty())
            {
                set_status(apply_action_note(
                    unresolved == 0
                        ? L"没有进程正在占用这些文件。"
                        : L"没有进程占用 —— 但有 " + std::to_wstring(unresolved) +
                              L" 个路径打不开（不存在或没权限），实际没有被检查：" +
                              unresolved_examples(payload->locks.unresolved_paths) +
                              L"（文件 → 查看未检查的路径…）"));
            }
            else
            {
                std::wstring text = L"找到 " + std::to_wstring(ui().results.size()) + L" 个进程正在占用" +
                                    L"（可强制关闭的文件句柄 " + std::to_wstring(ui().handles.size()) + L" 个）";
                if (!payload->app_note.empty())
                {
                    text += L"；" + payload->app_note;
                }
                if (unresolved > 0)
                {
                    text += L"；另有 " + std::to_wstring(unresolved) + L" 个路径打不开，已跳过（" +
                            unresolved_examples(payload->locks.unresolved_paths) +
                            L"；文件 → 查看未检查的路径…）";
                }
                if (!app::is_process_elevated())
                {
                    text += L"，系统进程可能因权限不足而看不到";
                }
                set_status(apply_action_note(text));
            }
            update_menu_state();
        }

        if (ui().search_pending)
        {
            ui().search_pending = false;
            start_search();
        }
    }

    LRESULT CALLBACK wnd_proc(HWND hwnd, UINT message, WPARAM w_param, LPARAM l_param)
    {
        switch (message)
        {
        case WM_CREATE:
            ui().window = hwnd;
            ui().post_target.store(hwnd);
            ui().dpi = window_dpi(hwnd);
            ui().font = create_ui_font(ui().dpi);
            ui().headline_font = create_ui_font(ui().dpi, FW_SEMIBOLD);

            // 头部三件套：图标（exe 资源里就有 32px 那档）+ 半粗标题 + 灰色副标题
            ui().header_icon = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_ICON | SS_CENTERIMAGE,
                                            0, 0, 0, 0, hwnd, control_id(IDC_HEADER_ICON), ui().instance, nullptr);
            ui().headline = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
                                            0, 0, 0, 0, hwnd, control_id(IDC_HEADLINE), ui().instance, nullptr);
            ui().header_icon_handle = reinterpret_cast<HICON>(LoadImageW(ui().instance, MAKEINTRESOURCEW(101),
                                                                        IMAGE_ICON, scale(32), scale(32), LR_DEFAULTCOLOR));
            if (ui().header_icon_handle != nullptr)
            {
                SendMessageW(ui().header_icon, STM_SETICON, reinterpret_cast<WPARAM>(ui().header_icon_handle), 0);
            }

            ui().subline = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
                                           0, 0, 0, 0, hwnd, control_id(IDC_SUBLINE), ui().instance, nullptr);

            ui().list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                                     WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SHOWSELALWAYS,
                                     0, 0, 0, 0, hwnd, control_id(IDC_LIST), ui().instance, nullptr);
            ListView_SetExtendedListViewStyle(ui().list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
            {
                const wchar_t* titles[COLUMN_COUNT] = { L"进程", L"PID", L"用户", L"占用方式", L"文件" };
                for (int i = 0; i < COLUMN_COUNT; ++i)
                {
                    LVCOLUMNW column{};
                    column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
                    column.pszText = const_cast<wchar_t*>(titles[i]);
                    column.cx = 120;
                    column.iSubItem = i;
                    ListView_InsertColumn(ui().list, i, &column);
                }
                init_icons();
            }

            // 空态提示画在列表的 WM_PAINT 里（见 drop_subclass_proc），这里不用建额外控件

            for (int i = 0; i < BUTTON_COUNT; ++i)
            {
                // BS_OWNERDRAW：按钮是自绘的圆角（见 gui_chrome.cpp 的 draw_button）
                ui().buttons[i] = CreateWindowExW(0, L"BUTTON", kButtonSpec[i].text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                               0, 0, 0, 0, hwnd, control_id(kButtonSpec[i].id), ui().instance, nullptr);
            }
            init_button_rendering();
            init_tooltips(hwnd);
            init_list_extras();
            compute_button_widths();

            ui().status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
                                       0, 0, 0, 0, hwnd, control_id(IDC_STATUS), ui().instance, nullptr);

            apply_ui_font();

            build_menu(hwnd);
            // 提权模式下这些窗口也要能收到资源管理器的拖放（见 allow_unelevated_drop 的说明）
            allow_unelevated_drop(hwnd);
            DragAcceptFiles(hwnd, TRUE);
            for (HWND child : { ui().list, ui().headline, ui().subline, ui().header_icon, ui().status })
            {
                SetWindowSubclass(child, drop_subclass_proc, DROP_SUBCLASS_ID, 0);
                allow_unelevated_drop(child);
                DragAcceptFiles(child, TRUE);
            }
            for (int i = 0; i < BUTTON_COUNT; ++i)
            {
                SetWindowSubclass(ui().buttons[i], drop_subclass_proc, DROP_SUBCLASS_ID, 0);
                allow_unelevated_drop(ui().buttons[i]);
                DragAcceptFiles(ui().buttons[i], TRUE);
            }
            update_header();
            layout(hwnd);
            // 空窗口启动时没有扫描/没有结果：初始按钮状态必须自己算一次，
            // 否则"结束进程/强制解锁/删除"会全部亮着（和文档承诺相反）。
            update_button_states();
            return 0;

        case WM_GETMINMAXINFO:
        {
            // 按钮是固定宽度横排的，窗口缩得太小右侧按钮会被裁掉 —— 直接限制最小宽度。
            // 宽度算法与 layout() 共用 buttons_row_width()，不会再出现"两处算法漂移"。
            auto* info = reinterpret_cast<MINMAXINFO*>(l_param);
            if (ui().button_widths[0] == 0)
            {
                compute_button_widths();   // WM_GETMINMAXINFO 可能早于 WM_CREATE 到达
            }
            info->ptMinTrackSize.x = buttons_row_width();
            info->ptMinTrackSize.y = scale(300);
            return 0;
        }

        case WM_SIZE:
            layout(hwnd);
            return 0;

        case kDpiChangedMessage:
        {
            // 拖到另一块不同缩放比的显示器：按新 DPI 重建字体、更新布局缩放，并按系统建议调整窗口大小
            const UINT new_dpi = HIWORD(w_param);
            if (new_dpi != 0)
            {
                ui().dpi = new_dpi;
            }
            if (ui().font != nullptr)
            {
                DeleteObject(ui().font);
                ui().font = nullptr;
            }
            if (ui().headline_font != nullptr)
            {
                DeleteObject(ui().headline_font);
                ui().headline_font = nullptr;
            }
            ui().font = create_ui_font(ui().dpi);
            ui().headline_font = create_ui_font(ui().dpi, FW_SEMIBOLD);
            apply_ui_font();
            compute_button_widths();

            const RECT* suggested = reinterpret_cast<const RECT*>(l_param);
            if (suggested != nullptr)
            {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            layout(hwnd);
            return 0;
        }

        case WM_COMMAND:
            switch (LOWORD(w_param))
            {
            case IDC_KILL_SELECTED: kill_selected(); return 0;
            case IDC_KILL_ALL: kill_all(); return 0;
            case IDC_FORCE_UNLOCK: force_unlock(); return 0;
            case IDC_DELETE_FILES: delete_checked_paths(); return 0;
            case IDC_REFRESH: start_search(); return 0;
            case IDC_OPEN_LOCATION: open_file_location(); return 0;

            case IDM_LIST_KILL: kill_selected(); return 0;
            case IDM_LIST_LOCATE: open_file_location(); return 0;
            case IDM_LIST_OPEN_PROCESS_LOCATION: open_process_location(); return 0;
            case IDM_LIST_COPY_EXE: copy_selected(true, false, false); return 0;
            case IDM_LIST_COPY_PID: copy_selected(false, true, false); return 0;
            case IDM_LIST_COPY_ROW: copy_selected(false, false, true); return 0;
            case IDM_LIST_SELECT_ALL:
                ListView_SetItemState(ui().list, -1, LVIS_SELECTED, LVIS_SELECTED);
                update_button_states();
                return 0;

            case IDM_TOGGLE_CONTEXT_MENU: toggle_context_menu(); return 0;
            case IDM_INSTALL_SENDTO: add_sendto_menu(); return 0;
            case IDM_OPEN_SENDTO:
                if (!shell_integration::open_sendto_folder())
                {
                    set_status(L"打不开「发送到」文件夹。");
                }
                return 0;
            case IDM_ADD_FILES: add_files_via_dialog(true); return 0;
            case IDM_ADD_FOLDER: add_folder_via_dialog(true); return 0;
            case IDM_APPEND_FILES: add_files_via_dialog(false); return 0;
            case IDM_PASTE_PATHS: paste_paths_from_clipboard(); return 0;
            case IDM_SHOW_CHECKED_PATHS: show_checked_paths(); return 0;
            case IDM_SHOW_UNRESOLVED_PATHS: show_unresolved_paths(); return 0;
            case IDM_DELETE_FILES: delete_checked_paths(); return 0;
            case IDM_REFRESH: start_search(); return 0;
            case IDM_ELEVATE: restart_elevated(); return 0;
            case IDM_COPY_DIAGNOSTICS: copy_diagnostics(); return 0;
            case IDM_ABOUT: show_about(); return 0;
            case IDM_HOMEPAGE:
                ShellExecuteW(ui().window, L"open", L"https://github.com/U707T/FileLocksmith-Standalone", nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            case IDM_EXIT: PostMessageW(hwnd, WM_CLOSE, 0, 0); return 0;

            default: break;
            }
            break;

        case WM_DROPFILES:
        {
            HDROP drop = reinterpret_cast<HDROP>(w_param);
            UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> dropped;
            for (UINT i = 0; i < count; ++i)
            {
                const UINT length = DragQueryFileW(drop, i, nullptr, 0);
                if (length == 0)
                {
                    continue;
                }
                // 缓冲区长出一格再按查询到的长度截断：直接写 data()[size()] 属于越界写
                std::wstring path(static_cast<size_t>(length) + 2, L'\0');
                if (DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size())) != 0)
                {
                    path.resize(length);
                    dropped.push_back(path);
                }
            }
            DragFinish(drop);
            add_paths(dropped, /* replace */ true);
            return 0;
        }

        case WM_COPYDATA:
        {
            auto data = reinterpret_cast<const COPYDATASTRUCT*>(l_param);
            if (data == nullptr || (data->dwData != FL_COPYDATA_MAGIC && data->dwData != FL_COPYDATA_MAGIC_APPEND) ||
                data->lpData == nullptr)
            {
                return FALSE;
            }

            auto text = reinterpret_cast<const wchar_t*>(data->lpData);
            // 发送方把结尾的 '\0' 也算进了 cbData：按 NUL 截断，否则每个路径都会带上
            // 一个内嵌的 '\0'（标题栏显示、去重比较都会变得古怪）。
            const size_t capacity = data->cbData / sizeof(wchar_t);
            const size_t length = wcsnlen(text, capacity);
            std::wstring joined(text, length);

            std::vector<std::wstring> incoming;
            size_t start = 0;
            while (start < joined.size())
            {
                auto end = joined.find(L'\n', start);
                if (end == std::wstring::npos)
                {
                    end = joined.size();
                }
                if (end > start)
                {
                    incoming.push_back(joined.substr(start, end - start));
                }
                start = end + 1;
            }

            SetForegroundWindow(ui().window);
            // 资源管理器多选转发：追加（每个文件一个进程，逐条到达）。
            // 旧 magic 保持"替换"语义，兼容旧实例转发过来的路径。
            add_paths(incoming, /* replace */ data->dwData != FL_COPYDATA_MAGIC_APPEND);
            return TRUE;
        }

        case WM_DRAWITEM:
        {
            auto item = reinterpret_cast<const DRAWITEMSTRUCT*>(l_param);
            if (item != nullptr && item->CtlType == ODT_BUTTON)
            {
                draw_button(*item);
                return TRUE;
            }
            break;
        }

        case WM_CTLCOLORSTATIC:
        {
            // 所有 STATIC 统一"透明背景 + 窗口底色"：默认会画 COLOR_3DFACE，在白底上留灰带。
            // 副标题（未检查时的引导语）与空态提示用灰色弱化，其余用正文色。
            auto dc = reinterpret_cast<HDC>(w_param);
            auto control = reinterpret_cast<HWND>(l_param);
            const bool muted = control == ui().subline && ui().paths.empty();
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, GetSysColor(muted ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }

        case WM_INITMENUPOPUP:
            // 菜单勾选状态每次弹出时重读注册表（可能在外部被改动）。
            // 不判断 l_param 是哪个子菜单：update_menu_state 用的是存下来的子菜单句柄，不依赖下标。
            update_menu_state();
            return 0;

        case WM_KEYDOWN:
            if (w_param == VK_F5)
            {
                start_search();
                return 0;
            }
            break;

        case WM_TIMER:
            if (w_param == BUSY_TIMER_ID)
            {
                if (SearchPayload* fallback = ui().completion_fallback.exchange(nullptr))
                {
                    handle_search_done(fallback);
                    return 0;
                }
                if (ui().searching)
                {
                    const auto elapsed = (GetTickCount() - ui().busy_started) / 1000;
                    if (elapsed >= 1)
                    {
                        set_status(L"正在扫描系统句柄…已 " + std::to_wstring(elapsed) + L" 秒"
                                   L"（进程多、模块多的时候会久一点）");
                    }
                    return 0;
                }
            }
            break;

        case WM_NOTIFY:
        {
            auto header = reinterpret_cast<NMHDR*>(l_param);
            if (header->hwndFrom != ui().list)
            {
                break;
            }

            if (header->code == LVN_COLUMNCLICK)
            {
                // B1：点击列头排序；同一列再点切换升/降序，选中项按 PID 保持。
                auto* column_click = reinterpret_cast<NMLISTVIEW*>(l_param);
                if (column_click != nullptr)
                {
                    sort_results_by_column(column_click->iSubItem);
                }
                return 0;
            }

            if (header->code == NM_DBLCLK)
            {
                open_file_location();
                return 0;
            }

            if (header->code == NM_RCLICK)
            {
                // 右键先选中光标下那一行（Windows 的通用习惯），再弹菜单
                POINT cursor{};
                GetCursorPos(&cursor);
                POINT client = cursor;
                ScreenToClient(ui().list, &client);
                LVHITTESTINFO hit{};
                hit.pt = client;
                const int row = ListView_HitTest(ui().list, &hit);
                if (row >= 0)
                {
                    if ((ListView_GetItemState(ui().list, row, LVIS_SELECTED) & LVIS_SELECTED) == 0)
                    {
                        ListView_SetItemState(ui().list, -1, 0, LVIS_SELECTED);
                        ListView_SetItemState(ui().list, row, LVIS_SELECTED, LVIS_SELECTED);
                    }
                    update_button_states();
                }
                show_list_menu();
                return 0;
            }

            if (header->code == LVN_ITEMCHANGED)
            {
                update_button_states();
                return 0;
            }

            break;
        }

        case WM_FL_SEARCH_DONE:
            handle_search_done(reinterpret_cast<SearchPayload*>(l_param));
            return 0;

        case WM_CLOSE:
        {
            // 扫描中关窗只是"静默等待"：窗口先消失，进程还要等这一轮扫描跑完
            //（进程多/模块多时可能几十秒），用户会以为"关了又没关"。关之前确认一次，
            // 让等待变透明（B4）；不改变"不能中途取消"的既有取舍。
            if (!ui().closing && is_search_busy())
            {
                const auto elapsed = ui().searching ? (GetTickCount() - ui().busy_started) / 1000 : 0;
                const std::wstring question =
                    L"正在扫描系统句柄（已 " + std::to_wstring(elapsed) + L" 秒）。\n\n"
                    L"关闭窗口会等这一轮扫描结束才退出（进程多、模块多时可能几十秒），\n"
                    L"这期间窗口会先消失。\n\n仍要关闭吗？";
                if (MessageBoxW(hwnd, question.c_str(), L"正在扫描 — 关闭窗口",
                                MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
                {
                    return 0;
                }
            }

            // 记住窗口位置/大小与列宽（同类工具都会记）
            ui().closing = true;
            ui().post_target.store(nullptr);
            ui_state::WindowState state;
            WINDOWPLACEMENT placement{};
            placement.length = sizeof(placement);
            if (GetWindowPlacement(hwnd, &placement))
            {
                state.maximized = placement.showCmd == SW_SHOWMAXIMIZED;
                state.x = placement.rcNormalPosition.left;
                state.y = placement.rcNormalPosition.top;
                state.width = placement.rcNormalPosition.right - placement.rcNormalPosition.left;
                state.height = placement.rcNormalPosition.bottom - placement.rcNormalPosition.top;
            }
            if (ui().list != nullptr)
            {
                state.column_count = COLUMN_COUNT;
                for (int i = 0; i < COLUMN_COUNT; ++i)
                {
                    state.columns[i] = ListView_GetColumnWidth(ui().list, i);
                }
            }
            ui_state::save(state);

            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY:
            if (ui().font)
            {
                DeleteObject(ui().font);
                ui().font = nullptr;
            }
            if (ui().headline_font)
            {
                DeleteObject(ui().headline_font);
                ui().headline_font = nullptr;
            }
            if (ui().header_icon_handle)
            {
                DestroyIcon(ui().header_icon_handle);
                ui().header_icon_handle = nullptr;
            }
            shutdown_button_rendering();
            ui().post_target.store(nullptr);
            ui().window = nullptr;
            PostQuitMessage(0);
            return 0;

        default:
            break;
        }

        return DefWindowProcW(hwnd, message, w_param, l_param);
    }
}

namespace gui
{
    int run(const std::vector<std::wstring>& paths)
    {
        // 界面实现都在 gui::detail 里，这里引进来省得每处都写前缀
        using namespace detail;

        ui().instance = GetModuleHandleW(nullptr);
        ui().closing = false;
        ui().search_pending = false;
        ui().action_note.clear();
        initialize_paths(paths);

        // Multi-select from the shell starts one process per file (MultiSelectModel=Player):
        // hand the paths over to the instance that is already running instead of opening a
        // pile of windows. 转发必须用"追加"语义：否则窗口只保留最后到达的 1 个路径，
        // 其余选中文件从未被检查（而且没有任何提示）。
        // （提权窗口现在也放行了 WM_COPYDATA，所以"拖到 exe 图标"在管理员模式下同样能转发成功；
        //   只有送不进去时才退化成自己开一个窗口——绝不允许静默退出。）
        if (!paths.empty())
        {
            if (HWND other = detail::find_other_instance())
            {
                if (detail::send_paths_to_instance(other, paths, /* append */ true))
                {
                    return 0;
                }
                // 送不出去（对方提权 / UIPI 拦截）就自己开一个窗口，
                // 不能静默退出 —— 否则用户看到的就是"拖进来完全没反应"。
            }
        }

        INITCOMMONCONTROLSEX controls{};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES;   // BAR：tooltip（按钮悬停提示）等
        InitCommonControlsEx(&controls);

        WNDCLASSEXW window_class{};
        window_class.cbSize = sizeof(window_class);
        window_class.style = CS_HREDRAW | CS_VREDRAW;
        window_class.lpfnWndProc = wnd_proc;
        window_class.hInstance = ui().instance;
        window_class.hIcon = LoadIconW(ui().instance, MAKEINTRESOURCEW(101));
        window_class.hIconSm = window_class.hIcon;
        window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        window_class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        window_class.lpszClassName = WndClassName;
        RegisterClassExW(&window_class);

        ui().saved_state = ui_state::load();
        int window_x = ui().saved_state.x != INT_MIN ? ui().saved_state.x : CW_USEDEFAULT;
        int window_y = ui().saved_state.y != INT_MIN ? ui().saved_state.y : CW_USEDEFAULT;
        // 默认尺寸按内容给：空着启动时不需要一块 900×600 的大白板；有路径时把列表留足
        const int default_width = 860;
        const int default_height = ui().paths.empty() ? 460 : 620;
        int window_width = ui().saved_state.width > 480 ? ui().saved_state.width : default_width;
        int window_height = ui().saved_state.height > 320 ? ui().saved_state.height : default_height;

        // 保存的坐标可能属于一块已经被拔掉/改了分辨率的显示器：落在任何显示器之外
        // 就退回系统默认位置，否则用户看到的是"双击了但什么都没出现"。
        if (window_x != CW_USEDEFAULT && window_y != CW_USEDEFAULT)
        {
            RECT restored{ window_x, window_y, window_x + window_width, window_y + window_height };
            if (MonitorFromRect(&restored, MONITOR_DEFAULTTONULL) == nullptr)
            {
                window_x = CW_USEDEFAULT;
                window_y = CW_USEDEFAULT;
            }
        }

        // 再夹到当前工作区以内（换到更小的屏幕/更高 DPI 时窗口不要超出可用区域）。
        // 只夹尺寸还不够：保存的坐标可能只有极小部分在屏内（窗口本来就压到屏幕边缘，
        // 或显示器布局变化后残留），启动后窗口几乎不可见。所以 x/y 也要夹进工作区，
        // 保证标题栏在屏内可见（用户看得见、抓得住）。
        // 选显示器用整个窗口矩形而不是左上角：左上角可能刚好在屏外（窗口压边时），
        // 用矩形才能选中窗口实际所在的那块显示器。
        RECT restored_rect{ window_x == CW_USEDEFAULT ? 0 : window_x,
                            window_y == CW_USEDEFAULT ? 0 : window_y,
                            (window_x == CW_USEDEFAULT ? 0 : window_x) + window_width,
                            (window_y == CW_USEDEFAULT ? 0 : window_y) + window_height };
        const bool saved_position = window_x != CW_USEDEFAULT && window_y != CW_USEDEFAULT;
        HMONITOR monitor = saved_position ? MonitorFromRect(&restored_rect, MONITOR_DEFAULTTOPRIMARY) : nullptr;
        if (monitor == nullptr)
        {
            POINT origin{};
            monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
        }
        if (monitor != nullptr)
        {
            MONITORINFO monitor_info{};
            monitor_info.cbSize = sizeof(monitor_info);
            if (GetMonitorInfoW(monitor, &monitor_info))
            {
                const RECT& work = monitor_info.rcWork;
                const int work_width = work.right - work.left;
                const int work_height = work.bottom - work.top;
                if (window_width > work_width)
                {
                    window_width = work_width;
                }
                if (window_height > work_height)
                {
                    window_height = work_height;
                }

                if (saved_position)
                {
                    // 尺寸已经夹进工作区，这里把左上角也夹进去：完整可见（标题栏自然可见），
                    // 不会出现"窗口在屏内只有一条 10px 的边"的情况。
                    window_x = std::max(work.left, std::min(window_x, work.right - window_width));
                    window_y = std::max(work.top, std::min(window_y, work.bottom - window_height));
                }
            }
        }

        HWND window = CreateWindowExW(0, WndClassName, WindowTitle, WS_OVERLAPPEDWINDOW,
                                      window_x, window_y, window_width, window_height,
                                      nullptr, nullptr, ui().instance, nullptr);
        if (window == nullptr)
        {
            return 1;
        }

        ShowWindow(window, ui().saved_state.maximized ? SW_SHOWMAXIMIZED : SW_SHOW);
        UpdateWindow(window);

        if (!ui().paths.empty())
        {
            detail::start_search();
        }
        else
        {
            SetFocus(ui().list);
            if (app::is_process_elevated())
            {
                detail::set_status(L"管理员模式：若拖放没有反应（UIPI 限制），请用「文件 → 检查文件… / 检查文件夹…」，或把文件拖到 exe 图标上。");
            }
            else
            {
                detail::set_status(shell_integration::is_context_menu_installed()
                               ? L"把文件拖进来，或在资源管理器里右键 → 什么正在占用这个文件？"
                               : L"提示: 还没添加右键菜单 —— 打开「工具」菜单 → 资源管理器右键菜单。");
            }
        }

        // F5 必须走加速键表：键盘消息是发给焦点控件的（这里是 ListView），
        // 光在主窗口的 WM_KEYDOWN 里判断收不到。
        ACCEL accelerators[] = {
            { FVIRTKEY, VK_F5, IDM_REFRESH },
            { FVIRTKEY, VK_DELETE, IDM_LIST_KILL },
            { FVIRTKEY | FCONTROL, 'O', IDM_ADD_FILES },
            { FVIRTKEY | FCONTROL | FSHIFT, 'O', IDM_APPEND_FILES },
            { FVIRTKEY | FCONTROL, 'V', IDM_PASTE_PATHS },
            { FVIRTKEY | FCONTROL, 'C', IDM_LIST_COPY_ROW },
            { FVIRTKEY | FCONTROL, 'A', IDM_LIST_SELECT_ALL },
        };
        HACCEL accelerator_table = CreateAcceleratorTableW(accelerators, ARRAYSIZE(accelerators));

        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0))
        {
            if (accelerator_table != nullptr && TranslateAcceleratorW(window, accelerator_table, &message) != 0)
            {
                continue;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (accelerator_table != nullptr)
        {
            DestroyAcceleratorTable(accelerator_table);
        }

        // 窗口已经关闭后回收后台线程，避免 detached worker 访问正在析构的 CRT/UI 状态。
        if (ui().worker.joinable())
        {
            ui().worker.join();
        }
        if (SearchPayload* fallback = ui().completion_fallback.exchange(nullptr))
        {
            delete fallback;
        }
        return 0;
    }
}
