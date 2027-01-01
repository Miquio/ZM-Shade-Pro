/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#if RESHADE_GUI

#include "gui_state.hpp"
#include "gui_helpers.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include <windows.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <string>
#include <cstdio>
#include <cstring>

// ===  IME 输入窗口 ===
static std::atomic<bool>  s_ime_closing { false };
static std::atomic<bool>  s_ime_path_edit { false };   // 配置文件路径输入模式
static std::mutex         s_ime_path_mutex;
static std::string        s_ime_path_result;
static std::atomic<bool>  s_ime_path_done { false };
static WNDPROC            s_orig_edit_proc = nullptr;
static std::wstring          s_ime_font_path;
static int                   s_ime_font_size = 13;
static COLORREF              s_ime_bg_color = RGB(0, 0, 0);
static COLORREF              s_ime_text_color = RGB(255, 255, 255);
static HBRUSH                s_ime_bg_brush = nullptr;
static std::once_flag        s_ime_class_once;      // "ReShadeIMEInput" 窗口类只注册一次（防止并发注册失败/竞争）
static std::atomic_flag      s_ime_window_alive = ATOMIC_FLAG_INIT; // 输入框单实例守卫：同一时刻只允许一个 IME 窗口

// 将 ImGui 颜色（可能带 alpha）合成到窗口背景后，转为不透明 COLORREF（用于原生 IME 输入框背景）
COLORREF ime_opaque_bg_from_u32(ImU32 col)
{
	const ImVec4 c = ImGui::ColorConvertU32ToFloat4(col);
	const ImVec4 wb = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
	const float a = c.w;
	return RGB(
		(int)((wb.x * (1.0f - a) + c.x * a) * 255.0f + 0.5f),
		(int)((wb.y * (1.0f - a) + c.y * a) * 255.0f + 0.5f),
		(int)((wb.z * (1.0f - a) + c.z * a) * 255.0f + 0.5f));
}

// 当前主题文本颜色 -> COLORREF（用于原生 IME 输入框文字）
COLORREF ime_text_color_from_style()
{
	const ImVec4 t = ImGui::GetStyleColorVec4(ImGuiCol_Text);
	return RGB(
		(int)(t.x * 255.0f + 0.5f),
		(int)(t.y * 255.0f + 0.5f),
		(int)(t.z * 255.0f + 0.5f));
}

static bool get_font_family_name(const wchar_t *path, wchar_t *out, int out_len)
{
	FILE *f = nullptr;
	if (_wfopen_s(&f, path, L"rb") != 0 || !f)
		return false;

	uint32_t tag;
	fread(&tag, 4, 1, f);

	uint32_t base_offset = 0;
	if ((tag & 0x00FFFFFF) == 0x666374) // 'ttcf'
	{
		fseek(f, 8, SEEK_CUR); // skip version
		uint32_t num_fonts, off;
		fread(&num_fonts, 4, 1, f); num_fonts = _byteswap_ulong(num_fonts);
		fread(&off, 4, 1, f); off = _byteswap_ulong(off);
		base_offset = off;
		fseek(f, base_offset, SEEK_SET);
		fread(&tag, 4, 1, f); // sfnt version
	}
	else
	{
		fseek(f, 0, SEEK_SET);
	}

	uint16_t num_tables;
	fseek(f, base_offset + 4, SEEK_SET);
	fread(&num_tables, 2, 1, f); num_tables = _byteswap_ushort(num_tables);
	fseek(f, 6, SEEK_CUR);

	uint32_t name_offset = 0;
	for (int i = 0; i < num_tables; i++)
	{
		char tbl[4]; uint32_t cs, off, len;
		fread(tbl, 4, 1, f);
		fread(&cs, 4, 1, f);
		fread(&off, 4, 1, f); off = _byteswap_ulong(off);
		fread(&len, 4, 1, f);
		if (tbl[0] == 'n' && tbl[1] == 'a' && tbl[2] == 'm' && tbl[3] == 'e') { name_offset = base_offset + off; break; }
	}
	if (!name_offset) { fclose(f); return false; }

	fseek(f, name_offset, SEEK_SET);
	uint16_t fmt, count, str_off;
	fread(&fmt, 2, 1, f);
	fread(&count, 2, 1, f); count = _byteswap_ushort(count);
	fread(&str_off, 2, 1, f); str_off = _byteswap_ushort(str_off);

	for (int i = 0; i < count; i++)
	{
		uint16_t pid, eid, lid, nid, slen, soff;
		fread(&pid, 2, 1, f); pid = _byteswap_ushort(pid);
		fread(&eid, 2, 1, f);
		fread(&lid, 2, 1, f);
		fread(&nid, 2, 1, f); nid = _byteswap_ushort(nid);
		fread(&slen, 2, 1, f); slen = _byteswap_ushort(slen);
		fread(&soff, 2, 1, f); soff = _byteswap_ushort(soff);
		if (pid == 3 && nid == 1 && slen > 0)
		{
			fseek(f, name_offset + str_off + soff, SEEK_SET);
			int chars = slen / 2;
			if (chars >= out_len) chars = out_len - 1;
			for (int j = 0; j < chars; j++)
			{
				uint16_t c; fread(&c, 2, 1, f);
				out[j] = _byteswap_ushort(c);
			}
			out[chars] = 0;
			fclose(f);
			return true;
		}
	}
	fclose(f);
	return false;
}

static LRESULT CALLBACK edit_subclass_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_KEYDOWN)
	{
		if (wp == VK_RETURN)
		{
			SendMessageW(GetParent(hwnd), WM_COMMAND, IDOK, 0);
			return 0;
		}
		if (wp == VK_ESCAPE)
		{
			SendMessageW(GetParent(hwnd), WM_COMMAND, IDCANCEL, 0);
			return 0;
		}
	}
	return CallWindowProcW(s_orig_edit_proc, hwnd, msg, wp, lp);
}

static void close_ime_dialog(HWND hwnd, bool set_filter_pending = false)
{
	s_ime_closing = true;
	s_ime_active = false;
	// s_ime_is_group_edit 由 UI 线程在完成组标签结果处理后清除
	if (set_filter_pending)
		s_ime_filter_pending = true;
	DestroyWindow(hwnd);
}

static LRESULT CALLBACK ime_dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg)
	{
	case WM_NCHITTEST:
	{
		POINT pt;
		pt.x = (int)(short)LOWORD(lp);
		pt.y = (int)(short)HIWORD(lp);
		ScreenToClient(hwnd, &pt);
		HWND child = ChildWindowFromPoint(hwnd, pt);
		if (child != hwnd && child != nullptr)
			return HTCLIENT;
		return HTCAPTION;
	}
	case WM_CREATE:
	{
		HWND edit = CreateWindowExW(0, L"EDIT", L"",
			WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
			0, 0, s_ime_edit_width, s_ime_edit_height, hwnd, (HMENU)1001, nullptr, nullptr);

		s_orig_edit_proc = (WNDPROC)SetWindowLongPtrW(
			edit, GWLP_WNDPROC, (LONG_PTR)edit_subclass_proc);

		// 从 CREATESTRUCT 的 lpCreateParams 获取初始文本
		LPCREATESTRUCTW cs = reinterpret_cast<LPCREATESTRUCTW>(lp);
		std::wstring *initial_wstr = reinterpret_cast<std::wstring *>(cs->lpCreateParams);
		if (initial_wstr && !initial_wstr->empty())
		{
			SetWindowTextW(edit, initial_wstr->c_str());
			int len = GetWindowTextLengthW(edit);
			SendMessageW(edit, EM_SETSEL, len, len);
		}
		delete initial_wstr;  // 释放内存

		if (!s_ime_font_path.empty())
		{
			AddFontResourceExW(s_ime_font_path.c_str(), FR_PRIVATE, nullptr);
			wchar_t name[LF_FACESIZE] = {};
			if (get_font_family_name(s_ime_font_path.c_str(), name, LF_FACESIZE))
			{
				HDC hdc = GetDC(hwnd);
				HFONT hFont = CreateFontW(
					-s_ime_font_size, 0, 0, 0, FW_NORMAL,
					FALSE, FALSE, FALSE, DEFAULT_CHARSET,
					OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
					CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, name);
				ReleaseDC(hwnd, hdc);
				SendMessageW(edit, WM_SETFONT, (WPARAM)hFont, TRUE);
			}
		}

		if (s_ime_bg_brush == nullptr)
			s_ime_bg_brush = CreateSolidBrush(s_ime_bg_color);

		SetFocus(edit);
		return 0;
	}
	case WM_ACTIVATE:
		if (wp == WA_INACTIVE && !s_ime_closing)
		{
			SetTimer(hwnd, 1001, 500, nullptr);
		}
		else if ((wp == WA_ACTIVE || wp == WA_CLICKACTIVE) && !s_ime_closing)
		{
			KillTimer(hwnd, 1001);
		}
		return 0;
	case WM_TIMER:
		if (wp == 1001)
		{
			KillTimer(hwnd, 1001);
			if (!s_ime_closing && GetForegroundWindow() != hwnd)
			{
				if (s_ime_is_group_edit.load())
					s_group_ime_done = true; // 组标签模式：仅标记完成，不触发搜索过滤
				else if (s_ime_path_edit.load())
					s_ime_path_done = true; // 配置文件路径模式：同样不触发搜索过滤
				else
					s_ime_filter_pending = true;
				close_ime_dialog(hwnd, false);
			}
		}
		return 0;
	case WM_CTLCOLOREDIT:
	case WM_CTLCOLORSTATIC:
	{
		HDC hdc = reinterpret_cast<HDC>(wp);
		SetTextColor(hdc, s_ime_text_color);
		SetBkColor(hdc, s_ime_bg_color);
		return reinterpret_cast<LRESULT>(s_ime_bg_brush);
	}
	case WM_COMMAND:
		if (HIWORD(wp) == EN_CHANGE && LOWORD(wp) == 1001)
		{
			wchar_t wbuf[256] = {};
			GetWindowTextW(GetDlgItem(hwnd, 1001), wbuf, 256);
			char buf[768] = {};
			WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, buf, sizeof(buf), nullptr, nullptr);

			if (s_ime_is_group_edit.load())
			{
				// 组标签编辑模式：结果写入独立通道，不触碰搜索框结果
				std::lock_guard<std::mutex> lock(s_group_ime_mutex);
				s_group_ime_result = buf;
			}
			else if (s_ime_path_edit.load())
			{
				// 配置文件路径模式：结果写入独立通道，不触发效果搜索过滤
				std::lock_guard<std::mutex> lock(s_ime_path_mutex);
				s_ime_path_result = buf;
			}
			else
			{
				// 搜索框模式：正常写入并标记过滤待处理
				std::lock_guard<std::mutex> lock(s_ime_mutex);
				s_ime_result = buf;
				s_ime_filter_pending = true;
			}
			break;
		}
		if (LOWORD(wp) == IDOK && !s_ime_closing)
		{
			if (s_ime_is_group_edit.load())
				s_group_ime_done = true;
			else if (s_ime_path_edit.load())
				s_ime_path_done = true;
			close_ime_dialog(hwnd);
			return 0;
		}
		if (LOWORD(wp) == IDCANCEL && !s_ime_closing)
		{
			if (s_ime_is_group_edit.load())
				s_group_ime_done = true;
			else if (s_ime_path_edit.load())
				s_ime_path_done = true;
			close_ime_dialog(hwnd);
			return 0;
		}
		break;
	case WM_CLOSE:
		if (s_ime_is_group_edit.load())
			s_group_ime_done = true;
		else if (s_ime_path_edit.load())
			s_ime_path_done = true;
		close_ime_dialog(hwnd);
		return 0;
	case WM_DESTROY:
	{
		// 释放对话框内创建的字体（WM_CREATE 里 WM_SETFONT 的 HFONT）
		HWND edit = GetDlgItem(hwnd, 1001);
		if (edit)
		{
			HFONT hf = (HFONT)SendMessageW(edit, WM_GETFONT, 0, 0);
			if (hf)
				DeleteObject(hf);
		}
		// 移除 WM_CREATE 里以 FR_PRIVATE 加载的字体资源
		if (!s_ime_font_path.empty())
			RemoveFontResourceExW(s_ime_font_path.c_str(), FR_PRIVATE, nullptr);
		if (s_ime_bg_brush != nullptr)
		{
			DeleteObject(s_ime_bg_brush);
			s_ime_bg_brush = nullptr;
		}
		// 释放单实例守卫，允许下一次打开输入框
		s_ime_window_alive.clear();
		PostQuitMessage(0);
		return 0;
	}
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

void open_ime_input_dialog(const char *initial_text, int pos_x, int pos_y, int edit_width, int edit_height, const wchar_t *font_path, int font_size, COLORREF bg_color, COLORREF text_color, bool for_config_path)
{
	// 单实例守卫：已有输入框存活时直接忽略本次打开请求。
	// 防止快速连点导致并发注册窗口类、并发写共享的非原子全局（宽度/字体/配色），
	// 以及上一窗口的 brush 与下一窗口的生命周期重叠。
	if (s_ime_window_alive.test_and_set())
		return;

	s_ime_active = true;
	s_ime_closing = false;
	s_ime_filter_pending = false;
	s_ime_is_group_edit = s_group_ime_edit_active;
	s_ime_path_edit = for_config_path;
	s_ime_edit_width = edit_width > 0 ? edit_width : 300;
	s_ime_edit_height = edit_height > 0 ? edit_height : 25;
	s_ime_font_size = font_size > 0 ? font_size : 13;
	s_ime_bg_color = bg_color;
	s_ime_text_color = text_color;
	s_ime_font_path = font_path ? font_path : L"";
	s_ime_target_x.store(pos_x);
	s_ime_target_y.store(pos_y);

	// 将初始文本转换为宽字符串，通过 lpParam 传递
	std::wstring *initial_wstr = new std::wstring();
	if (initial_text != nullptr && initial_text[0] != '\0')
	{
		int wlen = MultiByteToWideChar(CP_UTF8, 0, initial_text, -1, nullptr, 0);
		initial_wstr->resize(wlen);
		MultiByteToWideChar(CP_UTF8, 0, initial_text, -1,
							initial_wstr->data(), wlen);
	}
	if (s_group_ime_edit_active)
	{
		std::lock_guard<std::mutex> lock(s_group_ime_mutex);
		s_group_ime_result = initial_text ? initial_text : "";
	}
	else if (for_config_path)
	{
		std::lock_guard<std::mutex> lock(s_ime_path_mutex);
		s_ime_path_result = initial_text ? initial_text : "";
	}
	else
	{
		std::lock_guard<std::mutex> lock(s_ime_mutex);
		s_ime_result = initial_text ? initial_text : "";
	}
	std::thread([pos_x, pos_y, edit_width, edit_height, initial_wstr]()
	{
		static const wchar_t *cls = L"ReShadeIMEInput";
		// 窗口类只在进程内注册一次：并发 RegisterClassExW 同名类会因后者失败而踩到未初始化状态
		std::call_once(s_ime_class_once, [] {
			WNDCLASSEXW wc = { sizeof(wc) };
			wc.lpfnWndProc = ime_dlg_proc;
			wc.hInstance = GetModuleHandleW(nullptr);
			wc.lpszClassName = L"ReShadeIMEInput";
			RegisterClassExW(&wc);
		});

		int win_w = edit_width > 0 ? edit_width : 300;
		int win_h = edit_height > 0 ? edit_height : 25;

		HWND hwnd = CreateWindowExW(
			WS_EX_TOOLWINDOW,
			cls, nullptr,
			WS_POPUP,
			pos_x, pos_y, win_w, win_h,
			nullptr, nullptr, GetModuleHandleW(nullptr),
			initial_wstr);

		if (hwnd == nullptr)
		{
			// 窗口创建失败：释放参数并归还单实例守卫
			delete initial_wstr;
			s_ime_window_alive.clear();
			s_ime_active = false;
			return;
		}

		ShowWindow(hwnd, SW_SHOW);
		SetForegroundWindow(hwnd);
		UpdateWindow(hwnd);

		MSG msg;
		for (;;)
		{
			if (s_ime_pos_update.exchange(false))
			{
				int x = s_ime_target_x.load();
				int y = s_ime_target_y.load();
				// 使用线程捕获的宽高而非全局变量，避免与新一次 open 的写入竞争
				int w = edit_width > 0 ? edit_width : 300;
				int h = edit_height > 0 ? edit_height : 25;
				SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
				HWND edit = GetDlgItem(hwnd, 1001);
				if (edit)
					SetWindowPos(edit, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER);
			}

			if (s_ime_clear_pending.exchange(false))
			{
				HWND edit = GetDlgItem(hwnd, 1001);
				if (edit)
				{
					wchar_t buf[256] = {};
					GetWindowTextW(edit, buf, 256);
					if (buf[0] != 0)
						SetWindowTextW(edit, L"");
				}
			}

			bool quit = false;
			while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
			{
				if (msg.message == WM_QUIT)
				{
					quit = true;
					break;
				}
				if (!IsDialogMessageW(hwnd, &msg))
				{
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
				}
			}
			if (quit)
				break;
			MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
		}
	}).detach();
}

#endif // RESHADE_GUI
