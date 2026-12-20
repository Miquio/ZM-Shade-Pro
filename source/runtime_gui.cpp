/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#if RESHADE_GUI

#include "runtime.hpp"
#include "runtime_internal.hpp"
#include "version.h"
#include "dll_log.hpp"
#include "dll_resources.hpp"
#include "ini_file.hpp"
#include "com_ptr.hpp" // com_ptr
#include "addon_manager.hpp"
#include "input.hpp"
#include "imgui_widgets.hpp"
#include "localization.hpp"
#include "platform_utils.hpp"
#include "fonts/forkawesome.inl"
#include <stb_image.h>
#include <cmath> // std::abs, std::ceil, std::floor
#include <cctype> // std::tolower
#include <cstdlib> // std::strtol
#include <cstring> // std::memcmp, std::memcpy
#include <algorithm> // std::any_of, std::count_if, std::find, std::find_if, std::max, std::min, std::replace, std::rotate, std::search, std::swap, std::transform
#include <windows.h>
#include <thread>
#include <atomic>
#include <string>
#include <mutex>
#include <shellapi.h>
#include <objbase.h> // CoInitializeEx, CoUninitialize, CoCreateInstance
#include <functional>
#include <cstdio>
#include <vector>

static int s_group_action = 0; // 0=无, 1=展开所有, 2=折叠所有, 3=展开启用
static int s_group_mode = 0;   // 记录上次操作：0=无, 1=展开所有, 2=折叠所有, 3=展开启用

static void apply_group_mode()
{
	if (s_group_mode == 0)
		s_group_action = 1;
	else if (s_group_mode == 1)
		s_group_action = 3;
	else
		s_group_action = 2;
}

static bool s_show_hidden = false;       // 显示隐藏的着色器
static std::vector<std::string> s_filter_excluded_techs; // 被过滤框排除的着色器（跨帧持久，避免污染 tech.hidden）
static bool s_show_enabled_only = false; // 仅显示启用的着色器
static std::vector<std::string> s_user_hidden_techs;
static std::vector<std::string> s_collapsed_groups;      // 已折叠的分组名（持久化到 ini，跨重启记忆）
static bool s_collapsed_groups_dirty = false;            // 折叠集合变更标记，用于触发保存
static std::vector<std::string> s_group_order;          // 用户自定义的分组顺序（持久化到 ini，支持拖动排序）
static bool s_group_order_dirty = false;                // 分组顺序变更标记，用于触发保存
static bool s_list_virtual_scroll = true;               // 列表虚拟化：仅绘制可见区附近的技术行，降低大数据量帧开销
static std::filesystem::path s_bg_image_path;            // 用户自定义界面背景图路径（持久化到 ini）
static float s_bg_image_opacity = 1.0f;                  // 背景图不透明度
static bool s_bg_reload_needed = false;                  // 背景图需重新加载（路径/开关变更时）
static bool s_bg_image_load_failed = false;              // 背景图加载失败标记（避免每帧重试）
static reshade::api::resource      s_bg_tex = {};        // 背景图 GPU 纹理
static reshade::api::resource_view s_bg_srv = {};        // 背景图 SRV
static int s_bg_width = 0;                               // 背景图原始宽度
static int s_bg_height = 0;                              // 背景图原始高度
static int s_bg_image_mode = 1;                          // 背景图自适应模式：0=拉伸 1=适应 2=填充 3=平铺
static float s_bg_tile_scale = 1.0f;                     // 平铺模式下的图块缩放（相对原始尺寸）
	static float s_bg_offset_x = 0.0f;                       // 背景图水平偏移（像素）
	static float s_bg_offset_y = 0.0f;                       // 背景图垂直偏移（像素）
// 复用缓冲：构造分组树节点 ID，避免每帧多次临时字符串拼接与堆分配
static const char *tech_group_id(const std::string &name, int uid)
{
	static std::string buf;
	buf.clear();
	buf.append(name);
	buf.append("###techgroup");
	buf.append(std::to_string(uid));
	return buf.c_str();
}
static bool s_show_filename_in_list = false; // 着色器列表是否显示文件名，默认显示
static bool s_show_time_stats = true;       // 是否显示每个效果的编译耗时

// === 加载耗时计时（独立于 overlay 状态） ===
static std::chrono::steady_clock::time_point s_reload_start_time;   // 最近一次重载开始时间点
static size_t s_reload_recorded_count = 0;                          // 已记录耗时的 reload_count
static bool s_reload_timing_active = false;                         // 是否正在计时（防止重复触发）
static float s_last_load_duration = 0.0f;                           // 上次加载耗时（秒）

// === 加载进度细分状态 ===
static size_t      s_load_prev_completed = 0;      // 上一次已完成的着色器数量（用于推断"最近完成"文件）
static std::string s_load_last_completed_file;     // 最近一个完成编译的着色器文件名

// 将秒数格式化为可读字符串（如 "3.2s"、"1:05"）
static std::string zm_format_duration(float seconds)
{
	if (seconds < 0.0f || seconds != seconds)
		return std::string("--");
	char buf[32];
	const int total = static_cast<int>(seconds + 0.5f);
	const int minutes = total / 60;
	const int secs = total % 60;
	if (minutes > 0)
		ImFormatString(buf, sizeof(buf), "%d:%02d", minutes, secs);
	else if (seconds < 10.0f)
		ImFormatString(buf, sizeof(buf), "%.1fs", seconds);
	else
		ImFormatString(buf, sizeof(buf), "%ds", total);
	return std::string(buf);
}

// 汇总当前加载进度细分信息并刷新"最近完成"文件；供多处加载界面复用。
// total/remaining 来自 runtime，elapsed 为本次加载已用秒数。
static std::string zm_build_load_detail(size_t total, size_t remaining, float elapsed)
{
	const size_t completed = total > remaining ? total - remaining : 0;
	if (completed < s_load_prev_completed)
	{
		s_load_prev_completed = 0;
		s_load_last_completed_file.clear();
	}
	if (completed > s_load_prev_completed && completed > 0 && completed <= total)
		s_load_last_completed_file = std::string();
	s_load_prev_completed = completed;
	const float eta = (completed > 0 && total > 0)
		? elapsed / static_cast<float>(completed) * static_cast<float>(total - completed)
		: 0.0f;
	char buf[256];
	ImFormatString(buf, sizeof(buf), "已完成 %zu/%zu (%.0f%%)  已用 %s  预计剩余 %s",
		completed, total, total > 0 ? 100.0f * static_cast<float>(completed) / static_cast<float>(total) : 0.0f,
		zm_format_duration(elapsed).c_str(), zm_format_duration(eta).c_str());
	return std::string(buf);
}
static std::unordered_map<std::string, float> s_effect_compile_times; // 效果文件路径 -> 编译耗时(秒)
static std::vector<float> s_effect_compile_times_by_index; // 按效果索引缓存的编译耗时(秒)，避免每帧为每行构造文件名并哈希查找
static std::vector<bool> s_prev_effect_compiled; // 上一帧各效果的编译状态快照

// === 组标签编辑状态（独立 IME 通道）===
static bool s_group_ime_edit_active = false;       // 是否处于组标签编辑模式
static std::string s_group_ime_tech;               // 正在编辑的 technique 名称
static std::filesystem::path s_group_ime_source;   // 正在编辑的 fx 文件路径
static std::mutex s_group_ime_mutex;               // 结果互斥锁（IME 线程写入、UI 线程读取）
static std::string s_group_ime_result;             // IME 输入结果
static bool s_group_ime_done = false;              // IME 对话框已关闭，等待处理
static size_t s_scroll_to_effect = std::numeric_limits<size_t>::max(); // 编辑组标签后需滚动到的效果索引
static std::string s_scroll_to_tech_name;                               // 编辑组标签后需滚动到的着色器名称

// === 自定义光标皮肤 ===
struct cursor_skin_entry {
	reshade::api::resource tex = {};
	reshade::api::resource_view srv = {};
	int w = 0;
	int h = 0;
	int hot_x = 0;
	int hot_y = 0;
	bool loaded = false;
};

static cursor_skin_entry s_cursor_skins[ImGuiMouseCursor_COUNT];
static bool s_skins_loaded_global = false;
static WNDPROC s_orig_wnd_proc = nullptr;
static std::atomic<bool> s_hide_system_cursor { false };

static LRESULT CALLBACK cursor_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_SETCURSOR && s_hide_system_cursor.load())
	{
		if (LOWORD(lp) == HTCLIENT)
		{
			SetCursor(nullptr);
			return TRUE;
		}
	}
	return CallWindowProcW(s_orig_wnd_proc, hwnd, msg, wp, lp);
}

static bool capture_cursor_from_handle(HCURSOR hCur, std::vector<uint8_t> &out_pixels, int &out_w, int &out_h, int &out_hot_x, int &out_hot_y)
{
	if (hCur == nullptr)
		return false;

	ICONINFO ii;
	if (!GetIconInfo(hCur, &ii))
		return false;

	out_hot_x = ii.xHotspot;
	out_hot_y = ii.yHotspot;

	bool result = false;

	if (ii.hbmColor != nullptr)
	{
		BITMAP bm;
		GetObject(ii.hbmColor, sizeof(bm), &bm);
		out_w = bm.bmWidth;
		out_h = bm.bmHeight;

		if (out_w > 0 && out_h > 0)
		{
			BITMAPINFO bi = {};
			bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bi.bmiHeader.biWidth = out_w;
			bi.bmiHeader.biHeight = -out_h;
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;

			out_pixels.resize(out_w * out_h * 4);
			HDC hdc = GetDC(nullptr);
			GetDIBits(hdc, ii.hbmColor, 0, out_h, out_pixels.data(), &bi, DIB_RGB_COLORS);
			ReleaseDC(nullptr, hdc);

			for (size_t i = 0; i < out_pixels.size(); i += 4)
			{
				std::swap(out_pixels[i], out_pixels[i + 2]); // BGRA -> RGBA
				if (out_pixels[i + 3] == 0 && (out_pixels[i] | out_pixels[i + 1] | out_pixels[i + 2]) != 0)
					out_pixels[i + 3] = 255;
			}
			result = true;
		}
	}
	else if (ii.hbmMask != nullptr)
	{
		BITMAP bm;
		GetObject(ii.hbmMask, sizeof(bm), &bm);
		out_w = bm.bmWidth;
		out_h = bm.bmHeight / 2;

		if (out_w > 0 && out_h > 0)
		{
			HDC hdcScreen = GetDC(nullptr);
			HDC hdcMem = CreateCompatibleDC(hdcScreen);
			HBITMAP hbmp = CreateCompatibleBitmap(hdcScreen, out_w, out_h);
			HBITMAP old = (HBITMAP)SelectObject(hdcMem, hbmp);

			RECT rc = { 0, 0, out_w, out_h };
			FillRect(hdcMem, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
			DrawIconEx(hdcMem, 0, 0, hCur, out_w, out_h, 0, nullptr, DI_NORMAL);

			BITMAPINFO bi = {};
			bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bi.bmiHeader.biWidth = out_w;
			bi.bmiHeader.biHeight = -out_h;
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;

			out_pixels.resize(out_w * out_h * 4);
			GetDIBits(hdcMem, hbmp, 0, out_h, out_pixels.data(), &bi, DIB_RGB_COLORS);

			for (size_t i = 0; i < out_pixels.size(); i += 4)
			{
				std::swap(out_pixels[i], out_pixels[i + 2]);
				if (out_pixels[i] > 0 || out_pixels[i + 1] > 0 || out_pixels[i + 2] > 0)
					out_pixels[i + 3] = 255;
				else
					out_pixels[i + 3] = 0;
			}

			SelectObject(hdcMem, old);
			DeleteObject(hbmp);
			DeleteDC(hdcMem);
			ReleaseDC(nullptr, hdcScreen);
			result = true;
		}
	}

	if (ii.hbmColor) DeleteObject(ii.hbmColor);
	if (ii.hbmMask) DeleteObject(ii.hbmMask);
	return result;
}

static void load_all_cursor_skins(reshade::api::device *device, reshade::api::command_queue *queue)
{
	struct { ImGuiMouseCursor imgui_id; LPCWSTR win_id; } mapping[] = {
		{ ImGuiMouseCursor_Arrow,        IDC_ARROW },
		{ ImGuiMouseCursor_TextInput,    IDC_IBEAM },
		{ ImGuiMouseCursor_ResizeAll,    IDC_SIZEALL },
		{ ImGuiMouseCursor_ResizeNS,     IDC_SIZENS },
		{ ImGuiMouseCursor_ResizeEW,     IDC_SIZEWE },
		{ ImGuiMouseCursor_ResizeNESW,   IDC_SIZENESW },
		{ ImGuiMouseCursor_ResizeNWSE,   IDC_SIZENWSE },
		{ ImGuiMouseCursor_Hand,         IDC_HAND },
		{ ImGuiMouseCursor_NotAllowed,   IDC_NO },
	};

	for (const auto &m : mapping)
	{
		if (s_cursor_skins[m.imgui_id].loaded)
			continue;

		HCURSOR hCur = LoadCursor(nullptr, m.win_id);
		if (!hCur)
			continue;

		std::vector<uint8_t> pixels;
		int w, h, hx, hy;
		if (!capture_cursor_from_handle(hCur, pixels, w, h, hx, hy))
			continue;

		uint32_t uw = static_cast<uint32_t>(w);
		uint32_t uh = static_cast<uint32_t>(h);

		reshade::api::resource tex = {};
		reshade::api::resource_view srv = {};

		if (device->create_resource(
			reshade::api::resource_desc(uw, uh, 1, 1, reshade::api::format::r8g8b8a8_unorm, 1,
			reshade::api::memory_heap::default_, reshade::api::resource_usage::shader_resource | reshade::api::resource_usage::copy_dest),
			nullptr, reshade::api::resource_usage::shader_resource, &tex))
		{
			device->create_resource_view(tex, reshade::api::resource_usage::shader_resource,
				reshade::api::resource_view_desc(reshade::api::format::r8g8b8a8_unorm), &srv);

			reshade::api::command_list *cmd_list = queue->get_immediate_command_list();
			cmd_list->barrier(tex, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::copy_dest);

			reshade::api::subresource_box box = { 0, 0, 0, uw, uh, 1 };
			cmd_list->update_texture_region(
				reshade::api::subresource_data { pixels.data(), uw * 4, uw * uh * 4 },
				tex, 0, &box);

			cmd_list->barrier(tex, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::shader_resource);

			s_cursor_skins[m.imgui_id].tex = tex;
			s_cursor_skins[m.imgui_id].srv = srv;
			s_cursor_skins[m.imgui_id].w = w;
			s_cursor_skins[m.imgui_id].h = h;
			s_cursor_skins[m.imgui_id].hot_x = hx;
			s_cursor_skins[m.imgui_id].hot_y = hy;
			s_cursor_skins[m.imgui_id].loaded = true;
		}
	}
}

// === Logo 加载进度纹理 ===
static reshade::api::resource      s_logo_tex = {};
static reshade::api::resource_view s_logo_srv = {};
static int s_logo_width = 0;   // Logo 原始像素宽度
static int s_logo_height = 0;  // Logo 原始像素高度

// === Logo 中心纹理（始终显示） ===
static reshade::api::resource      s_logo_overlay_tex = {};
static reshade::api::resource_view s_logo_overlay_srv = {};

// === Logo 内容感知进度网格（跳过中心与四角空白） ===
// 仅记录"有内容"的格子及该格子的出现阈值；空白格阈值置 -1，永不点亮。
static const int LOGO_REVEAL_GRID = 32;                                      // 每边网格数（越大越精细）
static float     s_logo_cell_reveal[LOGO_REVEAL_GRID * LOGO_REVEAL_GRID];   // 每格出现阈值，<0 表示空白格
static bool      s_logo_reveal_ready = false;                                // 网格是否已计算

// 由基础 RGBA8 像素用 2x2 盒式滤波生成完整 mip 链（第 0 级为原始图像）。
// 纹理在缩小绘制（如 314px 图显示为 48~64px）时采样低分辨率级，可显著消除锯齿。
static std::vector<std::vector<uint8_t>> zm_build_mip_chain_rgba8(int base_w, int base_h, const unsigned char *base_pixels)
{
	std::vector<std::vector<uint8_t>> levels;
	if (base_w <= 0 || base_h <= 0 || base_pixels == nullptr)
		return levels;

	levels.emplace_back(base_pixels, base_pixels + static_cast<size_t>(base_w) * static_cast<size_t>(base_h) * 4);

	int cur_w = base_w;
	int cur_h = base_h;
	while (cur_w > 1 || cur_h > 1)
	{
		const int dst_w = cur_w > 1 ? cur_w / 2 : 1;
		const int dst_h = cur_h > 1 ? cur_h / 2 : 1;
		const std::vector<uint8_t> &src = levels.back();
		std::vector<uint8_t> dst(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4);
		for (int y = 0; y < dst_h; ++y)
		{
			for (int x = 0; x < dst_w; ++x)
			{
				int acc[4] = { 0, 0, 0, 0 };
				int cnt = 0;
				for (int dy = 0; dy < 2; ++dy)
				{
					const int sy = std::min(y * 2 + dy, cur_h - 1);
					for (int dx = 0; dx < 2; ++dx)
					{
						const int sx = std::min(x * 2 + dx, cur_w - 1);
						const uint8_t *p = &src[(static_cast<size_t>(sy) * cur_w + sx) * 4];
						acc[0] += p[0]; acc[1] += p[1]; acc[2] += p[2]; acc[3] += p[3];
						++cnt;
					}
				}
				uint8_t *q = &dst[(static_cast<size_t>(y) * dst_w + x) * 4];
				q[0] = static_cast<uint8_t>(acc[0] / cnt);
				q[1] = static_cast<uint8_t>(acc[1] / cnt);
				q[2] = static_cast<uint8_t>(acc[2] / cnt);
				q[3] = static_cast<uint8_t>(acc[3] / cnt);
			}
		}
		levels.push_back(std::move(dst));
		cur_w = dst_w;
		cur_h = dst_h;
	}
	return levels;
}

/// 从 RC 资源加载 Logo PNG 并创建 GPU 纹理与 SRV。
/// 首次调用时执行解码与资源创建，后续调用返回缓存状态。
/// 纹理创建失败时返回 false，调用方应回退至原始 spinner。
/// 读取本地文件为字节缓冲，兼容非 ASCII 路径。
static bool read_file_bytes(const std::filesystem::path &path, std::vector<uint8_t> &out)
{
	if (path.empty())
		return false;

	FILE *f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || f == nullptr)
		return false;

	fseek(f, 0, SEEK_END);
	const long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size <= 0)
	{
		fclose(f);
		return false;
	}

	out.resize(static_cast<size_t>(size));
	const size_t read = fread(out.data(), 1, out.size(), f);
	fclose(f);
	return read == out.size();
}

/// 从用户指定文件加载界面背景图纹理。已加载或路径为空时提前返回。
static bool load_background_texture(reshade::api::device *device, reshade::api::command_queue *queue)
{
	if (s_bg_srv.handle != 0)
		return true;
	if (s_bg_image_path.empty())
		return false;

	std::vector<uint8_t> file_data;
	if (!read_file_bytes(s_bg_image_path, file_data))
		return false;

	int width = 0, height = 0, channels = 0;
	unsigned char *pixels = stbi_load_from_memory(
		reinterpret_cast<const unsigned char *>(file_data.data()),
		static_cast<int>(file_data.size()),
		&width, &height, &channels, 4);
	if (pixels == nullptr)
		return false;

	s_bg_width = width;
	s_bg_height = height;

	const bool tex_created = device->create_resource(
		reshade::api::resource_desc(
			static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1, 1,
			reshade::api::format::r8g8b8a8_unorm, 1,
			reshade::api::memory_heap::default_,
			reshade::api::resource_usage::shader_resource | reshade::api::resource_usage::copy_dest),
		nullptr,
		reshade::api::resource_usage::shader_resource,
		&s_bg_tex);

	if (tex_created)
	{
		device->create_resource_view(
			s_bg_tex,
			reshade::api::resource_usage::shader_resource,
			reshade::api::resource_view_desc(reshade::api::format::r8g8b8a8_unorm),
			&s_bg_srv);

		reshade::api::command_list *cmd_list = queue->get_immediate_command_list();
		cmd_list->barrier(s_bg_tex,
			reshade::api::resource_usage::shader_resource,
			reshade::api::resource_usage::copy_dest);

		const reshade::api::subresource_box box = {
			0, 0, 0,
			static_cast<uint32_t>(width),
			static_cast<uint32_t>(height),
			1
		};
		cmd_list->update_texture_region(
			reshade::api::subresource_data {
				pixels,
				static_cast<uint32_t>(width) * 4,
				static_cast<uint32_t>(width) * static_cast<uint32_t>(height) * 4
			},
			s_bg_tex, 0, &box);

		cmd_list->barrier(s_bg_tex,
			reshade::api::resource_usage::copy_dest,
			reshade::api::resource_usage::shader_resource);
	}

	stbi_image_free(pixels);
	return s_bg_srv != 0;
}

/// 在当前窗口内绘制界面背景图：按屏幕坐标对齐，由窗口裁剪区自然裁切，使背景图仅在 ReShade 面板内可见。
/// 支持自适应模式：0=拉伸、1=适应（完整显示）、2=填充（裁剪铺满）、3=平铺（按原始尺寸重复）。
static void draw_background_image_in_window()
{
	if (s_bg_image_path.empty() || s_bg_srv.handle == 0)
		return;

	const ImGuiIO &io = ImGui::GetIO();
	const float W = io.DisplaySize.x;
	const float H = io.DisplaySize.y;
	if (W <= 0.0f || H <= 0.0f)
		return;

	const float img_w = s_bg_width > 0 ? static_cast<float>(s_bg_width) : W;
	const float img_h = s_bg_height > 0 ? static_cast<float>(s_bg_height) : H;
	const ImU32 col = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, s_bg_image_opacity));
	ImDrawList *dl = ImGui::GetWindowDrawList();

	if (s_bg_image_mode == 0) // 拉伸
	{
		dl->AddImage(s_bg_srv.handle, ImVec2(s_bg_offset_x, s_bg_offset_y), ImVec2(W + s_bg_offset_x, H + s_bg_offset_y),
			ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), col);
	}
	else if (s_bg_image_mode == 1) // 适应：等比缩放完整显示，居中留边
	{
		const float scale = std::min(W / img_w, H / img_h);
		const float dw = img_w * scale;
		const float dh = img_h * scale;
		const float x0 = (W - dw) * 0.5f + s_bg_offset_x;
		const float y0 = (H - dh) * 0.5f + s_bg_offset_y;
		dl->AddImage(s_bg_srv.handle, ImVec2(x0, y0), ImVec2(x0 + dw, y0 + dh),
			ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), col);
	}
	else if (s_bg_image_mode == 2) // 填充：等比放大裁剪铺满，居中
	{
		const float scale = std::max(W / img_w, H / img_h);
		const float dw = img_w * scale;
		const float dh = img_h * scale;
		const float x0 = (W - dw) * 0.5f + s_bg_offset_x;
		const float y0 = (H - dh) * 0.5f + s_bg_offset_y;
		dl->AddImage(s_bg_srv.handle, ImVec2(x0, y0), ImVec2(x0 + dw, y0 + dh),
			ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), col);
	}
	else // 平铺
	{
		const float tw = img_w * s_bg_tile_scale;
		const float th = img_h * s_bg_tile_scale;
		if (tw > 0.0f && th > 0.0f)
		{
			const float sx = std::fmod(s_bg_offset_x, tw);
			const float sy = std::fmod(s_bg_offset_y, th);
			const float start_x = sx > 0.0f ? sx - tw : sx;
			const float start_y = sy > 0.0f ? sy - th : sy;
			for (float y = start_y; y < H; y += th)
				for (float x = start_x; x < W; x += tw)
					dl->AddImage(s_bg_srv.handle, ImVec2(x, y), ImVec2(x + tw, y + th),
						ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), col);
		}
	}
}
static bool load_logo_texture(reshade::api::device *device, reshade::api::command_queue *queue)
{
	if (s_logo_srv.handle != 0)
		return true;

	// 从 RC 资源加载 PNG 数据
	const reshade::resources::data_resource logo_res = reshade::resources::load_data_resource(IDR_LOGO);
	if (logo_res.data == nullptr || logo_res.data_size == 0)
		return false;

	int width = 0, height = 0, channels = 0;
	unsigned char *pixels = stbi_load_from_memory(
		static_cast<const unsigned char *>(logo_res.data),
		static_cast<int>(logo_res.data_size),
		&width, &height, &channels, 4);

	if (pixels == nullptr)
		return false;

	// 记录 Logo 原始尺寸，用于后续计算显示尺寸以消除锯齿
	s_logo_width = width;
	s_logo_height = height;

	// 创建 GPU 纹理并上传像素数据（含完整 mip 链，缩小采样消除锯齿）
	uint16_t logo_mip_levels = 1;
	{
		int mip_w = width, mip_h = height;
		while (mip_w > 1 || mip_h > 1) { mip_w = mip_w > 1 ? mip_w / 2 : 1; mip_h = mip_h > 1 ? mip_h / 2 : 1; ++logo_mip_levels; }
	}
	const bool tex_created = device->create_resource(
		reshade::api::resource_desc(
		static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1, logo_mip_levels,
		reshade::api::format::r8g8b8a8_unorm, 1,
		reshade::api::memory_heap::default_,
		reshade::api::resource_usage::shader_resource | reshade::api::resource_usage::copy_dest),
		nullptr,
		reshade::api::resource_usage::shader_resource,
		&s_logo_tex);

	if (tex_created)
	{
		device->create_resource_view(
			s_logo_tex,
			reshade::api::resource_usage::shader_resource,
			reshade::api::resource_view_desc(reshade::api::format::r8g8b8a8_unorm, 0, logo_mip_levels, 0, 1),
			&s_logo_srv);

		reshade::api::command_list *cmd_list = queue->get_immediate_command_list();
		cmd_list->barrier(s_logo_tex,
			reshade::api::resource_usage::shader_resource,
			reshade::api::resource_usage::copy_dest);

		std::vector<std::vector<uint8_t>> logo_mips = zm_build_mip_chain_rgba8(width, height, pixels);
		int lw = width, lh = height;
		for (int lvl = 0; lvl < static_cast<int>(logo_mips.size()); ++lvl)
		{
			reshade::api::subresource_box box = { 0, 0, 0, static_cast<uint32_t>(lw), static_cast<uint32_t>(lh), 1 };
			cmd_list->update_texture_region(
				reshade::api::subresource_data {
					logo_mips[lvl].data(),
					static_cast<uint32_t>(lw) * 4,
					static_cast<uint32_t>(lw) * static_cast<uint32_t>(lh) * 4
				},
				s_logo_tex, static_cast<uint32_t>(lvl), &box);
			lw = lw > 1 ? lw / 2 : 1;
			lh = lh > 1 ? lh / 2 : 1;
		}

		cmd_list->barrier(s_logo_tex,
			reshade::api::resource_usage::copy_dest,
			reshade::api::resource_usage::shader_resource);
	}

	// === 预计算"内容感知"进度网格：只标记有内容的格子，并计算其出现阈值 ===
	// 出现阈值 = 象限序号(0..3)*0.25 + 象限内"由中心向外"的归一化半径(0..1)*0.25。
	// 空白格（中心镂空、四角镂空）阈值置 -1，永不点亮，避免出现"卡在空白"的观感。
	{
		const int cx = width / 2;
		const int cy = height / 2;
		float qmin[4] = { 1e9f, 1e9f, 1e9f, 1e9f };
		float qmax[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				if (pixels[(static_cast<size_t>(y) * width + x) * 4 + 3] < 24)
					continue;
				const int qi = (x < cx ? 0 : 1) + (y < cy ? 0 : 2);
				const float dx = static_cast<float>(x) - cx + 0.5f;
				const float dy = static_cast<float>(y) - cy + 0.5f;
				const float r = std::sqrt(dx * dx + dy * dy);
				if (r < qmin[qi]) qmin[qi] = r;
				if (r > qmax[qi]) qmax[qi] = r;
			}
		}
		for (int gy = 0; gy < LOGO_REVEAL_GRID; ++gy)
		{
			for (int gx = 0; gx < LOGO_REVEAL_GRID; ++gx)
			{
				const int x0 = gx * width / LOGO_REVEAL_GRID;
				const int x1 = (gx + 1) * width / LOGO_REVEAL_GRID;
				const int y0 = gy * height / LOGO_REVEAL_GRID;
				const int y1 = (gy + 1) * height / LOGO_REVEAL_GRID;
				float earliest = 2.0f;
				bool has = false;
				for (int y = y0; y < y1; ++y)
				{
					for (int x = x0; x < x1; ++x)
					{
						if (pixels[(static_cast<size_t>(y) * width + x) * 4 + 3] < 24)
							continue;
						has = true;
						const int qi = (x < cx ? 0 : 1) + (y < cy ? 0 : 2);
						const float dx = static_cast<float>(x) - cx + 0.5f;
						const float dy = static_cast<float>(y) - cy + 0.5f;
						const float r = std::sqrt(dx * dx + dy * dy);
						const float span = (qmax[qi] > qmin[qi]) ? (qmax[qi] - qmin[qi]) : 1.0f;
						float local = (r - qmin[qi]) / span;
						local = std::clamp(local, 0.0f, 1.0f);
						const float v = qi * 0.25f + local * 0.25f;
						if (v < earliest) earliest = v;
					}
				}
				s_logo_cell_reveal[gy * LOGO_REVEAL_GRID + gx] = has ? earliest : -1.0f;
			}
		}
		s_logo_reveal_ready = true;
	}
	stbi_image_free(pixels);

	// 加载logo中心图片（IDR_LOGO_OVERLAY）
	// 加载叠加层图片（IDR_LOGO_OVERLAY）
	const reshade::resources::data_resource overlay_res = reshade::resources::load_data_resource(IDR_LOGO_OVERLAY);
	if (overlay_res.data != nullptr && overlay_res.data_size > 0)
	{
		int overlay_w = 0, overlay_h = 0, overlay_c = 0;
		unsigned char *overlay_pixels = stbi_load_from_memory(
			static_cast<const unsigned char *>(overlay_res.data),
			static_cast<int>(overlay_res.data_size),
			&overlay_w, &overlay_h, &overlay_c, 4);

		if (overlay_pixels != nullptr)
		{
			// 叠加层使用其原始尺寸创建纹理，不进行运行时缩放
			// 注意：叠加层图片应在 RC 资源中预缩放到与 Logo 主图一致的尺寸
			uint16_t ov_mip_levels = 1;
			{
				int mip_w = overlay_w, mip_h = overlay_h;
				while (mip_w > 1 || mip_h > 1) { mip_w = mip_w > 1 ? mip_w / 2 : 1; mip_h = mip_h > 1 ? mip_h / 2 : 1; ++ov_mip_levels; }
			}
			const bool ov_tex_created = device->create_resource(
				reshade::api::resource_desc(
				static_cast<uint32_t>(overlay_w), static_cast<uint32_t>(overlay_h), 1, ov_mip_levels,
				reshade::api::format::r8g8b8a8_unorm, 1,
				reshade::api::memory_heap::default_,
				reshade::api::resource_usage::shader_resource | reshade::api::resource_usage::copy_dest),
				nullptr,
				reshade::api::resource_usage::shader_resource,
				&s_logo_overlay_tex);

			if (ov_tex_created)
			{
				device->create_resource_view(
					s_logo_overlay_tex,
					reshade::api::resource_usage::shader_resource,
					reshade::api::resource_view_desc(reshade::api::format::r8g8b8a8_unorm, 0, ov_mip_levels, 0, 1),
					&s_logo_overlay_srv);

				reshade::api::command_list *cmd_list = queue->get_immediate_command_list();
				cmd_list->barrier(s_logo_overlay_tex,
					reshade::api::resource_usage::shader_resource,
					reshade::api::resource_usage::copy_dest);

				std::vector<std::vector<uint8_t>> ov_mips = zm_build_mip_chain_rgba8(overlay_w, overlay_h, overlay_pixels);
				int olw = overlay_w, olh = overlay_h;
				for (int lvl = 0; lvl < static_cast<int>(ov_mips.size()); ++lvl)
				{
					reshade::api::subresource_box ov_box = { 0, 0, 0, static_cast<uint32_t>(olw), static_cast<uint32_t>(olh), 1 };
					cmd_list->update_texture_region(
						reshade::api::subresource_data {
							ov_mips[lvl].data(),
							static_cast<uint32_t>(olw) * 4,
							static_cast<uint32_t>(olw) * static_cast<uint32_t>(olh) * 4
						},
						s_logo_overlay_tex, static_cast<uint32_t>(lvl), &ov_box);
					olw = olw > 1 ? olw / 2 : 1;
					olh = olh > 1 ? olh / 2 : 1;
				}

				cmd_list->barrier(s_logo_overlay_tex,
					reshade::api::resource_usage::copy_dest,
					reshade::api::resource_usage::shader_resource);
			}

			stbi_image_free(overlay_pixels);
		}
	}
	return s_logo_srv != 0;
}

/// 绘制 Logo 加载进度动画。
/// 每个箭头对应 25% 进度，裁剪矩形从中心点沿对角线方向逐步扩展。
/// 百分比文字显示在 Logo 正下方。
/// </summary>
/// <param name="progress">加载进度，取值范围 [0.0, 1.0]</param>
/// <param name="centered">true 时在窗口中央绘制（主界面）；false 时在光标位置绘制（顶栏）</param>


static void draw_loading_logo(float progress, bool centered = false, const char *detail = nullptr)
{
	if (s_logo_srv == 0)
		return;

	ImVec2 pos;
	float logo_size;
	if (centered)
	{
		logo_size = 64.0f * ImGui::GetFontSize() / 13.0f;
		const ImVec2 win_min = ImGui::GetWindowPos();
		const ImVec2 win_size = ImGui::GetWindowSize();
		pos = ImVec2(
			win_min.x + win_size.x * 0.5f - logo_size * 0.5f,
			win_min.y + win_size.y * 0.5f - logo_size * 0.5f);
	}
	else
	{
		logo_size = 48.0f * ImGui::GetFontSize() / 13.0f;
		pos = ImGui::GetCursorScreenPos();
	}

	const ImVec2 min = pos;
	const ImVec2 max(pos.x + logo_size, pos.y + logo_size);
	const ImVec2 mid(pos.x + logo_size * 0.5f, pos.y + logo_size * 0.5f);
	const float half = logo_size * 0.5f;

	// 四象限本地进度
	// t[0] = 左上 (0-25%), t[1] = 右上 (25-50%)
	// t[2] = 左下 (50-75%), t[3] = 右下 (75-100%)
	const float t[4] = {
		std::clamp(progress / 0.25f, 0.0f, 1.0f),
		std::clamp((progress - 0.25f) / 0.25f, 0.0f, 1.0f),
		std::clamp((progress - 0.50f) / 0.25f, 0.0f, 1.0f),
		std::clamp((progress - 0.75f) / 0.25f, 0.0f, 1.0f)
	};

	ImDrawList *draw_list = ImGui::GetWindowDrawList();

	if (s_logo_reveal_ready)
	{
		// 内容感知绘制：仅点亮"有内容且已达到出现阈值"的格子（跳过中心与四角空白）。
		// 按行把连续点亮的格子合并为一个裁剪矩形，减少绘制批次。
		const float cell_w = logo_size / LOGO_REVEAL_GRID;
		const float cell_h = logo_size / LOGO_REVEAL_GRID;
		for (int gy = 0; gy < LOGO_REVEAL_GRID; ++gy)
		{
			int run_start = -1;
			for (int gx = 0; gx <= LOGO_REVEAL_GRID; ++gx)
			{
				bool on = false;
				if (gx < LOGO_REVEAL_GRID)
				{
					const float rv = s_logo_cell_reveal[gy * LOGO_REVEAL_GRID + gx];
					on = (rv >= 0.0f && rv <= progress);
				}
				if (on && run_start < 0)
				{
					run_start = gx;
				}
				else if (!on && run_start >= 0)
				{
					draw_list->PushClipRect(
						ImVec2(min.x + run_start * cell_w, min.y + gy * cell_h),
						ImVec2(min.x + gx * cell_w, min.y + (gy + 1) * cell_h));
					draw_list->AddImage(s_logo_srv.handle, min, max);
					draw_list->PopClipRect();
					run_start = -1;
				}
			}
		}
	}
	else
	{
		// 回退：原始四象限裁剪（网格未就绪时）
		if (t[0] > 0.0f)
		{
			draw_list->PushClipRect(
				ImVec2(mid.x - half * t[0], mid.y - half * t[0]),
				mid);
			draw_list->AddImage(s_logo_srv.handle, min, max);
			draw_list->PopClipRect();
		}
		if (t[1] > 0.0f)
		{
			draw_list->PushClipRect(
				ImVec2(mid.x, mid.y - half * t[1]),
				ImVec2(mid.x + half * t[1], mid.y));
			draw_list->AddImage(s_logo_srv.handle, min, max);
			draw_list->PopClipRect();
		}
		if (t[2] > 0.0f)
		{
			draw_list->PushClipRect(
				ImVec2(mid.x - half * t[2], mid.y),
				ImVec2(mid.x, mid.y + half * t[2]));
			draw_list->AddImage(s_logo_srv.handle, min, max);
			draw_list->PopClipRect();
		}
		if (t[3] > 0.0f)
		{
			draw_list->PushClipRect(
				mid,
				ImVec2(mid.x + half * t[3], mid.y + half * t[3]));
			draw_list->AddImage(s_logo_srv.handle, min, max);
			draw_list->PopClipRect();
		}
	}

	// 百分比文字：Logo 正下方水平居中
	char buffer[16];
	ImFormatString(buffer, IM_ARRAYSIZE(buffer), "%.0f%%", progress * 100.0f);
	const ImVec2 text_size = ImGui::CalcTextSize(buffer);
	draw_list->AddText(
		ImVec2(mid.x - text_size.x * 0.5f, max.y + 4.0f),
		ImGui::GetColorU32(ImGuiCol_Text),
		buffer);
	float detail_h = 0.0f;
	if (detail != nullptr && detail[0] != '\0')
	{
		const ImVec2 detail_size = ImGui::CalcTextSize(detail);
		draw_list->AddText(
			ImVec2(mid.x - detail_size.x * 0.5f, max.y + 4.0f + text_size.y + 2.0f),
			ImGui::GetColorU32(ImGuiCol_Text),
			detail);
		detail_h = detail_size.y + 4.0f;
	}

	// 叠加层：始终完全显示在 Logo 之上
    // 叠加层图片应与 Logo 主图尺寸一致，否则需确保两者在 RC 资源中预缩放到相同尺寸
	if (s_logo_overlay_srv != 0)
	{
		draw_list->AddImage(s_logo_overlay_srv.handle, min, max, ImVec2(0, 0), ImVec2(1, 1));
	}
	// 添加占位控件，使 auto-resize 窗口正确计算高度
	ImGui::Dummy(ImVec2(logo_size, logo_size + 4.0f + text_size.y + detail_h));
}

// ===  IME 输入窗口 ===
static std::mutex         s_ime_mutex;
static std::string        s_ime_result;
static std::atomic<bool>  s_ime_is_group_edit { false };  // 新增：标记当前是否为组标签编辑模式
static std::atomic<bool>  s_ime_active { false };
static std::atomic<bool>  s_ime_filter_pending { false };
static std::atomic<bool>  s_ime_closing { false };
static std::atomic<bool>  s_ime_path_edit { false };   // 配置文件路径输入模式
static std::mutex         s_ime_path_mutex;
static std::string        s_ime_path_result;
static std::atomic<bool>  s_ime_path_done { false };
static WNDPROC            s_orig_edit_proc = nullptr;
static int                s_ime_edit_width = 300;
static int                s_ime_edit_height = 25;
static std::atomic<int>   s_ime_target_x { 0 };
static std::atomic<int>   s_ime_target_y { 0 };
static std::atomic<bool>  s_ime_pos_update { false };
static std::atomic<bool>  s_ime_clear_pending { false };
static std::wstring          s_ime_font_path;
static int                   s_ime_font_size = 13;
static COLORREF              s_ime_bg_color = RGB(0, 0, 0);
static COLORREF              s_ime_text_color = RGB(255, 255, 255);
static HBRUSH                s_ime_bg_brush = nullptr;

// 将 ImGui 颜色（可能带 alpha）合成到窗口背景后，转为不透明 COLORREF（用于原生 IME 输入框背景）
static COLORREF ime_opaque_bg_from_u32(ImU32 col)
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
static COLORREF ime_text_color_from_style()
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
		if (s_ime_bg_brush != nullptr)
		{
			DeleteObject(s_ime_bg_brush);
			s_ime_bg_brush = nullptr;
		}
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void open_ime_input_dialog(const char *initial_text, int pos_x, int pos_y, int edit_width, int edit_height, const wchar_t *font_path, int font_size, COLORREF bg_color, COLORREF text_color, bool for_config_path = false)
{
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
		WNDCLASSEXW wc = { sizeof(wc) };
		wc.lpfnWndProc = ime_dlg_proc;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = cls;
		RegisterClassExW(&wc);

		int win_w = edit_width > 0 ? edit_width : 300;
		int win_h = edit_height > 0 ? edit_height : 25;

		HWND hwnd = CreateWindowExW(
			WS_EX_TOOLWINDOW,
			cls, nullptr,
			WS_POPUP,
			pos_x, pos_y, win_w, win_h,
			nullptr, nullptr, GetModuleHandleW(nullptr),
			initial_wstr);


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
				int w = s_ime_edit_width;
				int h = s_ime_edit_height;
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

extern bool resolve_path(std::filesystem::path &path, std::error_code &ec, const std::filesystem::path &base = g_reshade_base_path);

static bool string_contains(const std::string_view text, const std::string_view filter)
{
	return filter.empty() ||
		std::search(text.cbegin(), text.cend(), filter.cbegin(), filter.cend(),
			[](const char c1, const char c2) { // Search case-insensitive
				return (('a' <= c1 && c1 <= 'z') ? static_cast<char>(c1 - ' ') : c1) == (('a' <= c2 && c2 <= 'z') ? static_cast<char>(c2 - ' ') : c2);
			}) != text.cend();
}
static auto is_invalid_path_element(ImGuiInputTextCallbackData *data) -> int
{
	return data->EventChar == L'\"' || data->EventChar == L'*' || data->EventChar == L':' || data->EventChar == L'<' || data->EventChar == L'>' || data->EventChar == L'?' || data->EventChar == L'|';
}
static auto is_invalid_filename_element(ImGuiInputTextCallbackData *data) -> int
{
	// A file name cannot contain any of the following characters
	return is_invalid_path_element(data) || data->EventChar == L'/' || data->EventChar == L'\\';
}

template <typename F>
static void parse_errors(const std::string_view errors, F &&callback)
{
	for (size_t offset = 0, next; offset != std::string_view::npos; offset = next)
	{
		const size_t pos_error = errors.find(": ", offset);
		const size_t pos_error_line = errors.rfind('(', pos_error); // Paths can contain '(', but no ": ", so search backwards from the error location to find the line info
		if (pos_error == std::string_view::npos)
			break;

		const size_t pos_linefeed = errors.find('\n', pos_error);

		if (pos_error_line != std::string_view::npos && pos_error_line >= offset)
		{
			const std::string_view error_file = errors.substr(offset, pos_error_line - offset);
			const int error_line = static_cast<int>(std::strtol(errors.data() + pos_error_line + 1, nullptr, 10));
			const std::string_view error_text = errors.substr(pos_error + 2 /* skip space */, pos_linefeed - pos_error - 2);

			callback(error_file, error_line, error_text);
		}
		else
		{
			callback(std::string_view(), 0, errors.substr(offset, pos_linefeed - offset));
		}

		next = pos_linefeed != std::string_view::npos ? pos_linefeed + 1 : std::string_view::npos;
	}
}

template <typename T>
static std::string_view get_localized_annotation(T &object, const std::string_view ann_name, [[maybe_unused]] std::string language)
{
#if RESHADE_LOCALIZATION
	if (language.size() >= 2)
	{
		// Transform language name from e.g. 'en-US' to 'en_us'
		std::transform(language.begin(), language.end(), language.begin(),
			[](std::string::value_type c) {
				if (c == '-')
					return '_';
				return static_cast<std::string::value_type>(std::tolower(c));
			});

		for (int attempt = 0; attempt < 2; ++attempt)
		{
			const std::string_view localized_result = object.annotation_as_string(std::string(ann_name) + '_' + language);
			if (!localized_result.empty())
				return localized_result;
			else if (attempt == 0)
				language.erase(2); // Remove location information from language name, so that it e.g. becomes 'en'
		}
	}
#endif

	return object.annotation_as_string(ann_name);
}

static const ImVec4 COLOR_RED = ImColor(240, 100, 100);
static const ImVec4 COLOR_YELLOW = ImColor(204, 204, 0);

/// <summary>
/// technique 注释区定位结果，包含文件内容、注释区范围、函数体起始位置。
/// </summary>
struct technique_annotation_info {
	std::string content;      // 完整文件内容
	size_t ann_start = std::string::npos;  // 注释区 < 的位置
	size_t ann_end = std::string::npos;    // 注释区 > 的位置
	size_t body_start = std::string::npos; // 函数体 { 的位置
	bool has_ann = false;      // 是否存在注释区
};

/// <summary>
/// 在 fx 文件中定位 technique 的注释区（<...>）位置。
/// 返回 false 表示定位失败（文件无法读取、technique 未找到等）。
/// </summary>
static bool find_technique_annotation_region(
	const std::filesystem::path &source_file,
	const std::string &tech_name,
	technique_annotation_info &out_info)
{
	FILE *file = _wfsopen(source_file.c_str(), L"rb", SH_DENYNO);
	if (!file)
		return false;

	fseek(file, 0, SEEK_END);
	const long fsize = ftell(file);
	fseek(file, 0, SEEK_SET);
	// ftell 失败或空文件时直接返回，避免 resize(负值) 造成未定义行为
	if (fsize <= 0)
	{
		fclose(file);
		return false;
	}
	out_info.content.resize(static_cast<size_t>(fsize));
	if (fread(out_info.content.data(), 1, static_cast<size_t>(fsize), file) != static_cast<size_t>(fsize))
	{
		fclose(file);
		return false;
	}
	fclose(file);

	// 定位 technique 名称
	const std::string_view tech_keyword = "technique ";
	size_t search_from = 0;
	size_t tech_pos = std::string::npos;

	while (true)
	{
		const size_t pos = out_info.content.find(tech_keyword, search_from);
		if (pos == std::string::npos)
			break;

		size_t name_start = pos + tech_keyword.size();
		while (name_start < out_info.content.size() &&
			   (out_info.content[name_start] == ' ' || out_info.content[name_start] == '\t' ||
			out_info.content[name_start] == '\n' || out_info.content[name_start] == '\r'))
			name_start++;

		if (out_info.content.compare(name_start, tech_name.size(), tech_name) == 0)
		{
			const char next = out_info.content[name_start + tech_name.size()];
			if (next == ' ' || next == '\t' || next == '\n' || next == '\r' || next == '<' || next == '{')
			{
				tech_pos = name_start + tech_name.size();
				break;
			}
		}
		search_from = pos + 1;
	}
	if (tech_pos == std::string::npos)
		return false;

	out_info.body_start = out_info.content.find('{', tech_pos);

	// 从 tech_pos 向后搜索可能的 < 注释区
	size_t search_pos = tech_pos;
	while (true)
	{
		const size_t cand_start = out_info.content.find('<', search_pos);
		if (cand_start == std::string::npos)
			break;

		// 找到对应的 >（排除字符串字面量内部的 >）
		size_t cand_end = std::string::npos;
		{
			size_t gt_search = cand_start + 1;
			while (true)
			{
				const size_t gt_pos = out_info.content.find('>', gt_search);
				if (gt_pos == std::string::npos)
					break;

				// 检查此 > 是否在字符串字面量内部
				bool inside_string = false;
				for (size_t i = cand_start + 1; i < gt_pos; ++i)
				{
					if (out_info.content[i] == '"')
						inside_string = !inside_string;
				}

				if (!inside_string)
				{
					cand_end = gt_pos;
					break;
				}
				gt_search = gt_pos + 1;
			}
		}
		if (cand_end == std::string::npos)
			break;

		// 注释区必须在 { 之前
		if (out_info.body_start != std::string::npos && cand_start >= out_info.body_start)
			break;

		// 验证是合法注释区
		const char next_char = (cand_start + 1 < out_info.content.size())
			? out_info.content[cand_start + 1] : '\0';
		if (next_char == ' ' || next_char == '\t' || next_char == '\n' || next_char == '\r' ||
			std::isalnum(static_cast<unsigned char>(next_char)) || next_char == '_')
		{
			const std::string ann_region = out_info.content.substr(
				cand_start + 1, cand_end - cand_start - 1);
			const std::string_view known_annotations[] = {
				"ui_label", "ui_tooltip", "ui_category", "ui_type", "ui_min", "ui_max",
				"ui_step", "ui_items", "ui_group", "hidden", "enabled", "perfgraph",
				"toggle", "nosave", "help", "source", "function", "technique", "pass",
				"bool", "int", "uint", "float", "string"
			};
			bool is_annotation = false;
			for (const std::string_view &kw : known_annotations)
			{
				if (ann_region.find(kw.data()) != std::string::npos)
				{
					is_annotation = true;
					break;
				}
			}

			if (is_annotation)
			{
				out_info.ann_start = cand_start;
				out_info.ann_end = cand_end;
				out_info.has_ann = true;
				break;
			}
		}
		search_pos = cand_start + 1;
	}

	return true;
}

/// <summary>
/// 将修改后的内容写回 fx 文件。
/// </summary>
static bool write_technique_file(const std::filesystem::path &source_file, const std::string &content)
{
	// 写入前备份原文件，避免注释区编辑出错后无法恢复
{
	std::error_code backup_ec;
	std::filesystem::path backup_path = source_file;
	backup_path += L".bak";
	std::filesystem::copy_file(source_file, backup_path, std::filesystem::copy_options::overwrite_existing, backup_ec);
}

if (FILE *wfile = _wfsopen(source_file.c_str(), L"wb", SH_DENYWR))
	{
		const size_t written = fwrite(content.data(), 1, content.size(), wfile);
		fclose(wfile);
		// 仅当完整写入时才返回成功，防止半截文件覆盖源文件
		return written == content.size();
	}
	return false;
}

static bool toggle_technique_hidden_annotation(const std::filesystem::path &source_file, const std::string &tech_name)
{
	technique_annotation_info info;
	if (!find_technique_annotation_region(source_file, tech_name, info))
		return false;

	if (info.has_ann)
	{
		const size_t hidden_pos = info.content.find("hidden", info.ann_start);
		if (hidden_pos != std::string::npos && hidden_pos < info.ann_end)
		{
			const size_t eq_pos = info.content.find('=', hidden_pos);
			const size_t semi_pos = info.content.find(';', eq_pos);
			if (eq_pos != std::string::npos && semi_pos != std::string::npos && semi_pos < info.ann_end)
			{
				std::string val = info.content.substr(eq_pos + 1, semi_pos - eq_pos - 1);
				const bool current = (val.find("true") != std::string::npos || val.find("1") != std::string::npos);
				info.content.replace(eq_pos + 1, semi_pos - eq_pos - 1, current ? "false" : "true");
			}
		}
		else
		{
			info.content.insert(info.ann_start + 1, "hidden = true;");
		}
	}
	else if (info.body_start != std::string::npos)
	{
		info.content.insert(info.body_start, "<hidden = true;> ");
	}
	else
	{
		return false;
	}

	return write_technique_file(source_file, info.content);
}

/// <summary>
/// 校验组标签格式是否规范。
/// 规范示例：
///   单组嵌套：        "基础>景深"
///   多组 + 嵌套混合：  "基础>景深;特效>模糊"
///   多个顶层组：      "图形增强>反射;额外"
/// 空字符串视为合法（表示清除组标签）。
/// </summary>
static bool is_valid_ui_group(const std::string &value)
{
	if (value.empty())
		return true;

	// 禁止非法字符（引号、路径分隔符、通配符、控制字符等）
	const std::string_view invalid_chars = "\"\\/*?<|:\n\r\t";
	if (value.find_first_of(invalid_chars) != std::string::npos)
		return false;

	// 分隔符不能出现在开头或结尾
	if (value.front() == ';' || value.front() == '>' || value.back() == ';' || value.back() == '>')
		return false;

	// 逐段（; 分隔）逐层（> 分隔）检查非空
	size_t seg_pos = 0;
	while (seg_pos <= value.size())
	{
		const size_t semi = value.find(';', seg_pos);
		const std::string_view segment(value.data() + seg_pos,
			semi == std::string::npos ? value.size() - seg_pos : semi - seg_pos);
		if (segment.empty())
			return false; // 连续分号或空段

		size_t level_pos = 0;
		while (level_pos <= segment.size())
		{
			const size_t gt = segment.find('>', level_pos);
			const std::string_view level = segment.substr(level_pos,
				gt == std::string::npos ? segment.size() - level_pos : gt - level_pos);
			if (level.find_first_not_of(" \t") == std::string_view::npos)
				return false; // 空层级（如 "基础>>景深"）
			if (gt == std::string::npos)
				break;
			level_pos = gt + 1;
		}

		if (semi == std::string::npos)
			break;
		seg_pos = semi + 1;
	}

	return true;
}

/// <summary>
/// 在 fx 文件的 technique 注释区写入/更新/清除 ui_group 参数。
/// 非空值：写入 ui_group（优先插入到 ui_label 之后）；
/// 空值：删除已有的 ui_group 参数（若注释区因此变空则一并清理）。
/// </summary>
/// <returns>true 表示文件修改成功，false 表示定位失败或写入失败。</returns>
static bool set_technique_ui_group_annotation(const std::filesystem::path &source_file, const std::string &tech_name, const std::string &group_value)
{
	technique_annotation_info info;
	if (!find_technique_annotation_region(source_file, tech_name, info))
		return false;

	if (info.has_ann)
	{
		// 查找已有的 ui_group 参数
		const size_t group_pos = info.content.find("ui_group", info.ann_start);
		if (group_pos != std::string::npos && group_pos < info.ann_end)
		{
			if (group_value.empty())
			{
				// 删除整个参数
				size_t param_beg = group_pos;
				size_t type_start = group_pos;
				while (type_start > info.ann_start &&
					(info.content[type_start - 1] == ' ' || info.content[type_start - 1] == '\t'))
					type_start--;
				while (type_start > info.ann_start &&
					(std::isalnum(static_cast<unsigned char>(info.content[type_start - 1])) || info.content[type_start - 1] == '_'))
					type_start--;
				const std::string type_keyword = info.content.substr(type_start, group_pos - type_start);
				if (type_keyword.find("string") != std::string::npos ||
					type_keyword.find("bool") != std::string::npos ||
					type_keyword.find("int") != std::string::npos ||
					type_keyword.find("float") != std::string::npos ||
					type_keyword.find("uint") != std::string::npos)
					param_beg = type_start;

				while (param_beg > info.ann_start + 1 &&
					(info.content[param_beg - 1] == ' ' || info.content[param_beg - 1] == '\t'))
					param_beg--;

				// 找到参数末尾的分号，跳过字符串值内部的 ;
				size_t semi = std::string::npos;
				{
					size_t semi_search = group_pos;
					while (true)
					{
						const size_t cand_semi = info.content.find(';', semi_search);
						if (cand_semi == std::string::npos || cand_semi >= info.ann_end)
							break;
						bool inside_string = false;
						for (size_t i = group_pos; i < cand_semi; ++i)
							if (info.content[i] == '"')
								inside_string = !inside_string;
						if (!inside_string) { semi = cand_semi; break; }
						semi_search = cand_semi + 1;
					}
				}
				if (semi == std::string::npos)
					return false;

				info.content.erase(param_beg, semi - param_beg + 1);
				// 若注释区因此变空，清理空 <>
				const size_t new_ann_end = info.content.find('>', info.ann_start);
				if (new_ann_end != std::string::npos)
				{
					const std::string inner = info.content.substr(info.ann_start + 1, new_ann_end - info.ann_start - 1);
					if (inner.find_first_not_of(" \t\r\n") == std::string::npos)
						info.content.erase(info.ann_start, new_ann_end - info.ann_start + 1);
				}
			}
			else
			{
				// 替换已有 ui_group 的值
				const size_t eq = info.content.find('=', group_pos);
				if (eq == std::string::npos || eq >= info.ann_end)
					return false;

				size_t semi = std::string::npos;
				{
					size_t semi_search = eq + 1;
					while (true)
					{
						const size_t cand_semi = info.content.find(';', semi_search);
						if (cand_semi == std::string::npos || cand_semi >= info.ann_end)
							break;
						bool inside_string = false;
						for (size_t i = eq + 1; i < cand_semi; ++i)
							if (info.content[i] == '"')
								inside_string = !inside_string;
						if (!inside_string) { semi = cand_semi; break; }
						semi_search = cand_semi + 1;
					}
				}
				if (semi == std::string::npos)
					return false;

				const std::string replacement = " \"" + group_value + "\"";
				info.content.replace(eq + 1, semi - eq - 1, replacement);
			}
		}
		else if (!group_value.empty())
		{
			// 无 ui_group：优先插入到 ui_label 之后，否则插入到注释区开头
			const std::string insert_entry = " string ui_group = \"" + group_value + "\";";
			const size_t label_pos = info.content.find("ui_label", info.ann_start);
			if (label_pos != std::string::npos && label_pos < info.ann_end)
			{
				const size_t label_semi = info.content.find(';', label_pos);
				if (label_semi != std::string::npos && label_semi < info.ann_end)
					info.content.insert(label_semi + 1, insert_entry);
				else
					info.content.insert(info.ann_start + 1, insert_entry);
			}
			else
			{
				info.content.insert(info.ann_start + 1, insert_entry);
			}
		}
		// group_value 为空且无已有 ui_group：无需修改
	}
	else if (!group_value.empty() && info.body_start != std::string::npos)
	{
		info.content.insert(info.body_start, "<string ui_group = \"" + group_value + "\";> ");
	}
	else
	{
		return true; // 无注释区且值为空，无需修改
	}

	return write_technique_file(source_file, info.content);
}

void reshade::runtime::init_gui()
{
	// Default shortcut: Home
	_overlay_key_data[0] = 0x24;
	_overlay_key_data[1] = false;
	_overlay_key_data[2] = false;
	_overlay_key_data[3] = false;

	ImGuiContext *const backup_context = ImGui::GetCurrentContext();
	_imgui_context = ImGui::CreateContext();

	ImGuiIO &imgui_io = _imgui_context->IO;
	imgui_io.IniFilename = nullptr;
	imgui_io.ConfigFlags = ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
	imgui_io.BackendFlags = ImGuiBackendFlags_HasMouseCursors | ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;

	ImGuiStyle &imgui_style = _imgui_context->Style;
	// Disable rounding by default
	imgui_style.GrabRounding = 0.0f;
	imgui_style.FrameRounding = 0.0f;
	imgui_style.ChildRounding = 0.0f;
	imgui_style.ScrollbarRounding = 0.0f;
	imgui_style.WindowRounding = 0.0f;
	imgui_style.WindowBorderSize = 0.0f;

	// Restore previous context in case this was called from a new runtime being created from an add-on event triggered by an existing runtime
	ImGui::SetCurrentContext(backup_context);
}
void reshade::runtime::deinit_gui()
{
	ImGui::DestroyContext(_imgui_context);
}

void reshade::runtime::build_font_atlas()
{
	_imgui_context->Style.FontSizeBase = _font_size;

	if (!_rebuild_font_atlas)
		return;

	ImGuiContext *const backup_context = ImGui::GetCurrentContext();
	ImGui::SetCurrentContext(_imgui_context);

	// Remove any existing fonts from atlas first
	ImFontAtlas *const atlas = _imgui_context->IO.Fonts;
	atlas->Clear();

	std::error_code ec;
	_default_font_path.clear();

#if RESHADE_LOCALIZATION
	std::string language = _selected_language;
	if (language.empty())
		language = resources::get_current_language();

	if (language.compare(0, 2, "ar") == 0 ||
		language.compare(0, 2, "bg") == 0 ||
		language.compare(0, 2, "pl") == 0 ||
		language.compare(0, 2, "ru") == 0 ||
		language.compare(0, 2, "sl") == 0 ||
		language.compare(0, 2, "tr") == 0 ||
		language.compare(0, 2, "th") == 0)
	{
		// Microsoft Sans Serif
		_default_font_path = L"C:\\Windows\\Fonts\\micross.ttf";
	}
	else
		if (language.compare(0, 2, "ja") == 0)
		{
			// Morisawa BIZ UDGothic Regular, available since Windows 10 October 2018 Update (1809) Build 17763.1
			_default_font_path = L"C:\\Windows\\Fonts\\BIZ-UDGothicR.ttc";
			// Fall back to MS Gothic if it does not exist
			if (!std::filesystem::exists(_default_font_path, ec))
				_default_font_path = L"C:\\Windows\\Fonts\\msgothic.ttc";
		}
		else
			if (language.compare(0, 2, "ko") == 0)
			{
				// Malgun Gothic
				_default_font_path = L"C:\\Windows\\Fonts\\malgun.ttf";
			}
			else
				if (language.compare(0, 2, "zh") == 0)
				{
					// Simplified Chinese (zh-CN, zh-SG, ...)
					if (language.find("HK") == std::string::npos && language.find("TW") == std::string::npos && language.find("Hant") == std::string::npos)
					{
						// Microsoft YaHei
						_default_font_path = L"C:\\Windows\\Fonts\\msyh.ttc";
						// Fall back to SimSun if it does not exist
						if (!std::filesystem::exists(_default_font_path, ec))
							_default_font_path = L"C:\\Windows\\Fonts\\simsun.ttc";
					}
					// Traditional Chinese (zh-HK, zh-TW, zh-Hant, ...)
					else
					{
						// Microsoft JhengHei
						_default_font_path = L"C:\\Windows\\Fonts\\msjh.ttc";
						// Fall back to MingLiU if it does not exist
						if (!std::filesystem::exists(_default_font_path, ec))
							_default_font_path = L"C:\\Windows\\Fonts\\mingliu.ttc";
					}
				}
#endif

	const auto add_font_from_file = [atlas](std::filesystem::path &font_path, const ImFontConfig *font_config, std::error_code &ec) -> bool {
		if (font_path.empty())
		{
			atlas->AddFontDefault(font_config);
			return true;
		}

		if (resolve_path(font_path, ec))
		{
			if (FILE *const file = _wfsopen(font_path.c_str(), L"rb", SH_DENYNO))
			{
				fseek(file, 0, SEEK_END);
				const size_t file_size = ftell(file);
				fseek(file, 0, SEEK_SET);

				void *data = IM_ALLOC(file_size);
				const size_t file_size_read = fread(data, 1, file_size, file);
				fclose(file);

				if (file_size_read != file_size)
					IM_FREE(data);
				else if (atlas->AddFontFromMemoryTTF(data, static_cast<int>(file_size), 0.0f, font_config))
					return true;
			}
		}

		// Use default font if custom font failed to load
		atlas->AddFontDefault(font_config);
		return false;
		};

	ImFontConfig cfg;
	std::filesystem::path resolved_font_path;

#if RESHADE_LOCALIZATION
	// Add latin font
	resolved_font_path = _latin_font_path;
	if (!_default_font_path.empty())
	{
		if (!add_font_from_file(resolved_font_path, &cfg, ec))
			log::message(log::level::error, "Failed to load latin font from '%s' with error code %d!", resolved_font_path.u8string().c_str(), ec.value());

		cfg.MergeMode = true;
		cfg.PixelSnapH = true;
	}
#endif

	// Add main font
	resolved_font_path = _font_path.empty() ? _default_font_path : _font_path;
	{
		if (!add_font_from_file(resolved_font_path, &cfg, ec))
			log::message(log::level::error, "Failed to load font from '%s' with error code %d!", resolved_font_path.u8string().c_str(), ec.value());

		// Merge icons into main font
		cfg.MergeMode = true;
		cfg.PixelSnapH = true;

		atlas->AddFontFromMemoryCompressedBase85TTF(FONT_ICON_BUFFER_NAME_FK, 0.0f, &cfg);
	}

	// Add editor font
	resolved_font_path = _editor_font_path.empty() ? _default_editor_font_path : _editor_font_path;
	if (resolved_font_path != _font_path)
	{
		if (!add_font_from_file(resolved_font_path, nullptr, ec))
			log::message(log::level::error, "Failed to load editor font from '%s' with error code %d!", resolved_font_path.u8string().c_str(), ec.value());
	}

	ImGui::SetCurrentContext(backup_context);

	_rebuild_font_atlas = false;
}

void reshade::runtime::load_config_gui(const ini_file &config)
{
	if (_input_gamepad != nullptr)
		_imgui_context->IO.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
	else
		_imgui_context->IO.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;

	const auto config_get = [&config](const std::string &section, const std::string &key, auto &values) {
		if (config.get(section, key, values))
			return true;
		// Fall back to global configuration when an entry does not exist in the local configuration
		return global_config().get(section, key, values);
		};

	config_get("INPUT", "KeyOverlay", _overlay_key_data);
	config_get("INPUT", "KeyFPS", _fps_key_data);
	config_get("INPUT", "KeyFrameTime", _frametime_key_data);
	config_get("INPUT", "InputProcessing", _input_processing_mode);

#if RESHADE_LOCALIZATION
	config_get("OVERLAY", "Language", _selected_language);
#endif

	config.get("OVERLAY", "ClockFormat", _clock_format);
	config.get("OVERLAY", "FPSPosition", _fps_pos);
	config.get("OVERLAY", "NoFontScaling", _no_font_scaling);
	config.get("OVERLAY", "ShowClock", _show_clock);
	config.get("OVERLAY", "ShowForceLoadEffectsButton", _show_force_load_effects_button);
	config.get("OVERLAY", "ShowFPS", _show_fps);
	config.get("OVERLAY", "ShowFrameTime", _show_frametime);
	config.get("OVERLAY", "ShowPresetName", _show_preset_name);
	config.get("OVERLAY", "ShowScreenshotMessage", _show_screenshot_message);
	if (!global_config().get("OVERLAY", "TutorialProgress", _tutorial_index))
		config.get("OVERLAY", "TutorialProgress", _tutorial_index);
	config.get("OVERLAY", "VariableListHeight", _variable_editor_height);
	config.get("OVERLAY", "VariableListUseTabs", _variable_editor_tabs);
	config.get("OVERLAY", "EffectGroupExpandMode", reinterpret_cast<int &>(_effects_group_expand_mode));
	config.get("OVERLAY", "EffectGroupingEnabled", _effects_grouping_enabled);
	config.get("OVERLAY", "GroupMode", _effects_group_expand_mode_cache);
	config.get("OVERLAY", "CollapsedGroups", s_collapsed_groups);
	config.get("OVERLAY", "GroupOrder", s_group_order);
	config.get("OVERLAY", "BackgroundImage", s_bg_image_path);
	config.get("OVERLAY", "BackgroundImageOpacity", s_bg_image_opacity);
	config.get("OVERLAY", "BackgroundImageMode", s_bg_image_mode);
	config.get("OVERLAY", "BackgroundOffsetX", s_bg_offset_x);
	config.get("OVERLAY", "BackgroundOffsetY", s_bg_offset_y);
	config.get("OVERLAY", "BackgroundTileScale", s_bg_tile_scale);
	{
		int show_hidden = s_show_hidden ? 1 : 0;
		config.get("OVERLAY", "ShowHidden", show_hidden);
		s_show_hidden = show_hidden != 0;
	}
	{
		int show_enabled_only = s_show_enabled_only ? 1 : 0;
		config.get("OVERLAY", "ShowEnabledOnly", show_enabled_only);
		s_show_enabled_only = show_enabled_only != 0;
	}
	{
		int show_filename = s_show_filename_in_list ? 1 : 0;
		config.get("OVERLAY", "ShowFilenameInList", show_filename);
		s_show_filename_in_list = show_filename != 0;
	}
	{
		int show_time_stats = s_show_time_stats ? 1 : 0;
		config.get("OVERLAY", "ShowTimeStats", show_time_stats);
		s_show_time_stats = show_time_stats != 0;
	}
	{
		int effects_grouping_enabled = _effects_grouping_enabled ? 1 : 0;
		config.get("OVERLAY", "EffectGroupingEnabled", effects_grouping_enabled);
		_effects_grouping_enabled = effects_grouping_enabled != 0;
	}
	config.get("OVERLAY", "AutoSavePreset", _auto_save_preset);
	config.get("OVERLAY", "ShowPresetTransitionMessage", _show_preset_transition_message);

	ImGuiStyle &imgui_style = _imgui_context->Style;
	config.get("STYLE", "Alpha", imgui_style.Alpha);
	config.get("STYLE", "ChildRounding", imgui_style.ChildRounding);
	config.get("STYLE", "ColFPSText", _fps_col);
	config.get("STYLE", "EditorFont", _editor_font_path);
	config.get("STYLE", "EditorFontSize", _editor_font_size);
	config.get("STYLE", "EditorStyleIndex", _editor_style_index);
	config.get("STYLE", "Font", _font_path);
	config.get("STYLE", "FontSize", _font_size);
	if (!config.get("STYLE", "FontScale", _imgui_context->Style.FontScaleMain) && _font_size == 13.0f)
		_imgui_context->Style.FontScaleMain = 0.0f;
	config.get("STYLE", "FPSScale", _fps_scale);
	config.get("STYLE", "FrameRounding", imgui_style.FrameRounding);
	config.get("STYLE", "GrabRounding", imgui_style.GrabRounding);
	config.get("STYLE", "LatinFont", _latin_font_path);
	config.get("STYLE", "PopupRounding", imgui_style.PopupRounding);
	config.get("STYLE", "ScrollbarRounding", imgui_style.ScrollbarRounding);
	config.get("STYLE", "StyleIndex", _style_index);
	config.get("STYLE", "TabRounding", imgui_style.TabRounding);
	config.get("STYLE", "WindowRounding", imgui_style.WindowRounding);
	config.get("STYLE", "HdrOverlayBrightness", _hdr_overlay_brightness);
	config.get("STYLE", "HdrOverlayOverwriteColorSpaceTo", reinterpret_cast<int &>(_hdr_overlay_overwrite_color_space));

	// For compatibility with older versions, set the alpha value if it is missing
	if (_fps_col[3] == 0.0f)
		_fps_col[3] = 1.0f;

	load_custom_style();

	if (_imgui_context->SettingsLoaded)
		return;

	ImGuiContext *const backup_context = ImGui::GetCurrentContext();
	ImGui::SetCurrentContext(_imgui_context);

	// Call all pre-read handlers, before reading config data (since they affect state that is then updated in the read handlers below)
	for (ImGuiSettingsHandler &handler : _imgui_context->SettingsHandlers)
		if (handler.ReadInitFn)
			handler.ReadInitFn(_imgui_context, &handler);

	for (ImGuiSettingsHandler &handler : _imgui_context->SettingsHandlers)
	{
		if (std::vector<std::string> lines;
			config.get("OVERLAY", handler.TypeName, lines))
		{
			void *entry_data = nullptr;

			for (const std::string &line : lines)
			{
				if (line.empty())
					continue;

				if (line[0] == '[')
				{
					const size_t name_beg = line.find('[', 1) + 1;
					const size_t name_end = line.rfind(']');

					entry_data = handler.ReadOpenFn(_imgui_context, &handler, line.substr(name_beg, name_end - name_beg).c_str());
				}
				else
				{
					assert(entry_data != nullptr);
					handler.ReadLineFn(_imgui_context, &handler, entry_data, line.c_str());
				}
			}
		}
	}

	_imgui_context->SettingsLoaded = true;

	for (ImGuiSettingsHandler &handler : _imgui_context->SettingsHandlers)
		if (handler.ApplyAllFn)
			handler.ApplyAllFn(_imgui_context, &handler);

	ImGui::SetCurrentContext(backup_context);
}
void reshade::runtime::save_config_gui(ini_file &config) const
{
	config.set("INPUT", "KeyOverlay", _overlay_key_data);
	config.set("INPUT", "KeyFPS", _fps_key_data);
	config.set("INPUT", "KeyFrametime", _frametime_key_data);
	config.set("INPUT", "InputProcessing", _input_processing_mode);

#if RESHADE_LOCALIZATION
	config.set("OVERLAY", "Language", _selected_language);
#endif

	config.set("OVERLAY", "ClockFormat", _clock_format);
	config.set("OVERLAY", "FPSPosition", _fps_pos);
	config.set("OVERLAY", "ShowClock", _show_clock);
	config.set("OVERLAY", "ShowForceLoadEffectsButton", _show_force_load_effects_button);
	config.set("OVERLAY", "ShowFPS", _show_fps);
	config.set("OVERLAY", "ShowFrameTime", _show_frametime);
	config.set("OVERLAY", "ShowPresetName", _show_preset_name);
	config.set("OVERLAY", "ShowScreenshotMessage", _show_screenshot_message);
	global_config().set("OVERLAY", "TutorialProgress", _tutorial_index);
	config.set("OVERLAY", "TutorialProgress", _tutorial_index);
	config.set("OVERLAY", "VariableListHeight", _variable_editor_height);
	config.set("OVERLAY", "VariableListUseTabs", _variable_editor_tabs);
	config.set("OVERLAY", "EffectGroupExpandMode", static_cast<int>(_effects_group_expand_mode));
	config.set("OVERLAY", "EffectGroupingEnabled", _effects_grouping_enabled);
	config.set("OVERLAY", "GroupMode", _effects_group_expand_mode_cache);
	config.set("OVERLAY", "CollapsedGroups", s_collapsed_groups);
	config.set("OVERLAY", "GroupOrder", s_group_order);
	config.set("OVERLAY", "BackgroundImage", s_bg_image_path);
	config.set("OVERLAY", "BackgroundImageOpacity", s_bg_image_opacity);
	config.set("OVERLAY", "BackgroundImageMode", s_bg_image_mode);
	config.set("OVERLAY", "BackgroundOffsetX", s_bg_offset_x);
	config.set("OVERLAY", "BackgroundOffsetY", s_bg_offset_y);
	config.set("OVERLAY", "BackgroundTileScale", s_bg_tile_scale);
	config.set("OVERLAY", "ShowHidden", s_show_hidden ? 1 : 0);
	config.set("OVERLAY", "ShowEnabledOnly", s_show_enabled_only ? 1 : 0);
	config.set("OVERLAY", "ShowFilenameInList", s_show_filename_in_list ? 1 : 0);
	config.set("OVERLAY", "ShowTimeStats", s_show_time_stats ? 1 : 0);
	config.set("OVERLAY", "AutoSavePreset", _auto_save_preset);
	config.set("OVERLAY", "ShowPresetTransitionMessage", _show_preset_transition_message);

	const ImGuiStyle &imgui_style = _imgui_context->Style;
	config.set("STYLE", "Alpha", imgui_style.Alpha);
	config.set("STYLE", "ChildRounding", imgui_style.ChildRounding);
	config.set("STYLE", "ColFPSText", _fps_col);
	config.set("STYLE", "EditorFont", _editor_font_path);
	config.set("STYLE", "EditorFontSize", _editor_font_size);
	config.set("STYLE", "EditorStyleIndex", _editor_style_index);
	config.set("STYLE", "Font", _font_path);
	config.set("STYLE", "FontSize", _font_size);
	config.set("STYLE", "FontScale", _imgui_context->Style.FontScaleMain);
	config.set("STYLE", "FPSScale", _fps_scale);
	config.set("STYLE", "FrameRounding", imgui_style.FrameRounding);
	config.set("STYLE", "GrabRounding", imgui_style.GrabRounding);
	config.set("STYLE", "LatinFont", _latin_font_path);
	config.set("STYLE", "PopupRounding", imgui_style.PopupRounding);
	config.set("STYLE", "ScrollbarRounding", imgui_style.ScrollbarRounding);
	config.set("STYLE", "StyleIndex", _style_index);
	config.set("STYLE", "TabRounding", imgui_style.TabRounding);
	config.set("STYLE", "WindowRounding", imgui_style.WindowRounding);
	config.set("STYLE", "HdrOverlayBrightness", _hdr_overlay_brightness);
	config.set("STYLE", "HdrOverlayOverwriteColorSpaceTo", static_cast<int>(_hdr_overlay_overwrite_color_space));

	// Do not save custom style colors by default, only when actually used and edited

	ImGuiContext *const backup_context = ImGui::GetCurrentContext();
	ImGui::SetCurrentContext(_imgui_context);

	for (ImGuiSettingsHandler &handler : _imgui_context->SettingsHandlers)
	{
		ImGuiTextBuffer buffer;
		handler.WriteAllFn(_imgui_context, &handler, &buffer);

		std::vector<std::string> lines;
		for (int i = 0, offset = 0; i < buffer.size(); ++i)
		{
			if (buffer[i] == '\n')
			{
				lines.emplace_back(buffer.c_str() + offset, i - offset);
				offset = i + 1;
			}
		}

		if (!lines.empty())
			config.set("OVERLAY", handler.TypeName, lines);
	}

	ImGui::SetCurrentContext(backup_context);
}

void reshade::runtime::load_custom_style()
{
	const ini_file &config = ini_file::load_cache(_config_path);

	ImVec4 *const colors = _imgui_context->Style.Colors;
	switch (_style_index)
	{
	case 0:
		ImGui::StyleColorsDark(&_imgui_context->Style);
		break;
	case 1:
		ImGui::StyleColorsLight(&_imgui_context->Style);
		break;
	case 2:
		colors[ImGuiCol_Text] = ImVec4(0.862745f, 0.862745f, 0.862745f, 1.00f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.58f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.117647f, 0.117647f, 0.117647f, 1.00f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.00f);
		colors[ImGuiCol_Border] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.30f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.00f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.470588f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.588235f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.45f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.35f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.58f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.57f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.00f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.31f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.78f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.117647f, 0.117647f, 0.117647f, 0.92f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.80f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.784314f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_Button] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.44f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.86f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_Header] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.76f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.86f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_Separator] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.32f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.78f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.862745f, 0.862745f, 0.862745f, 1.00f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.20f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.78f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_Tab] = colors[ImGuiCol_Button];
		colors[ImGuiCol_TabSelected] = colors[ImGuiCol_ButtonActive];
		colors[ImGuiCol_TabSelectedOverline] = colors[ImGuiCol_ButtonActive];
		colors[ImGuiCol_TabHovered] = colors[ImGuiCol_ButtonHovered];
		colors[ImGuiCol_TabDimmed] = ImLerp(colors[ImGuiCol_Tab], colors[ImGuiCol_TitleBg], 0.80f);
		colors[ImGuiCol_TabDimmedSelected] = ImLerp(colors[ImGuiCol_TabSelected], colors[ImGuiCol_TitleBg], 0.40f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = colors[ImGuiCol_TabDimmedSelected];
		colors[ImGuiCol_DockingPreview] = colors[ImGuiCol_Header] * ImVec4(1.0f, 1.0f, 1.0f, 0.7f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.20f, 0.20f, 0.20f, 1.00f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.63f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.63f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.43f);
		break;
	case 5:
		colors[ImGuiCol_Text] = ImColor(0xff969483);
		colors[ImGuiCol_TextDisabled] = ImColor(0xff756e58);
		colors[ImGuiCol_WindowBg] = ImColor(0xff362b00);
		colors[ImGuiCol_ChildBg] = ImColor();
		colors[ImGuiCol_PopupBg] = ImColor(0xfc362b00); // Customized
		colors[ImGuiCol_Border] = ImColor(0xff423607);
		colors[ImGuiCol_BorderShadow] = ImColor();
		colors[ImGuiCol_FrameBg] = ImColor(0xfc423607); // Customized
		colors[ImGuiCol_FrameBgHovered] = ImColor(0xff423607);
		colors[ImGuiCol_FrameBgActive] = ImColor(0xff423607);
		colors[ImGuiCol_TitleBg] = ImColor(0xff362b00);
		colors[ImGuiCol_TitleBgActive] = ImColor(0xff362b00);
		colors[ImGuiCol_TitleBgCollapsed] = ImColor(0xff362b00);
		colors[ImGuiCol_MenuBarBg] = ImColor(0xff423607);
		colors[ImGuiCol_ScrollbarBg] = ImColor(0xff362b00);
		colors[ImGuiCol_ScrollbarGrab] = ImColor(0xff423607);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImColor(0xff423607);
		colors[ImGuiCol_ScrollbarGrabActive] = ImColor(0xff423607);
		colors[ImGuiCol_CheckMark] = ImColor(0xff756e58);
		colors[ImGuiCol_SliderGrab] = ImColor(0xff5e5025); // Customized
		colors[ImGuiCol_SliderGrabActive] = ImColor(0xff5e5025); // Customized
		colors[ImGuiCol_Button] = ImColor(0xff423607);
		colors[ImGuiCol_ButtonHovered] = ImColor(0xff423607);
		colors[ImGuiCol_ButtonActive] = ImColor(0xff362b00);
		colors[ImGuiCol_Header] = ImColor(0xff423607);
		colors[ImGuiCol_HeaderHovered] = ImColor(0xff423607);
		colors[ImGuiCol_HeaderActive] = ImColor(0xff423607);
		colors[ImGuiCol_Separator] = ImColor(0xff423607);
		colors[ImGuiCol_SeparatorHovered] = ImColor(0xff423607);
		colors[ImGuiCol_SeparatorActive] = ImColor(0xff423607);
		colors[ImGuiCol_ResizeGrip] = ImColor(0xff423607);
		colors[ImGuiCol_ResizeGripHovered] = ImColor(0xff423607);
		colors[ImGuiCol_ResizeGripActive] = ImColor(0xff756e58);
		colors[ImGuiCol_Tab] = ImColor(0xff362b00);
		colors[ImGuiCol_TabHovered] = ImColor(0xff423607);
		colors[ImGuiCol_TabSelected] = ImColor(0xff423607);
		colors[ImGuiCol_TabSelectedOverline] = ImColor(0xff423607);
		colors[ImGuiCol_TabDimmed] = ImColor(0xff362b00);
		colors[ImGuiCol_TabDimmedSelected] = ImColor(0xff423607);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImColor(0xff423607);
		colors[ImGuiCol_DockingPreview] = ImColor(0xee837b65); // Customized
		colors[ImGuiCol_DockingEmptyBg] = ImColor();
		colors[ImGuiCol_PlotLines] = ImColor(0xff756e58);
		colors[ImGuiCol_PlotLinesHovered] = ImColor(0xff756e58);
		colors[ImGuiCol_PlotHistogram] = ImColor(0xff756e58);
		colors[ImGuiCol_PlotHistogramHovered] = ImColor(0xff756e58);
		colors[ImGuiCol_TextSelectedBg] = ImColor(0xff756e58);
		colors[ImGuiCol_DragDropTarget] = ImColor(0xff756e58);
		colors[ImGuiCol_NavCursor] = ImColor();
		colors[ImGuiCol_NavWindowingHighlight] = ImColor(0xee969483); // Customized
		colors[ImGuiCol_NavWindowingDimBg] = ImColor(0x20e3f6fd); // Customized
		colors[ImGuiCol_ModalWindowDimBg] = ImColor(0x20e3f6fd); // Customized
		break;
	case 6:
		colors[ImGuiCol_Text] = ImColor(0xff837b65);
		colors[ImGuiCol_TextDisabled] = ImColor(0xffa1a193);
		colors[ImGuiCol_WindowBg] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_ChildBg] = ImColor();
		colors[ImGuiCol_PopupBg] = ImColor(0xfce3f6fd); // Customized
		colors[ImGuiCol_Border] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_BorderShadow] = ImColor();
		colors[ImGuiCol_FrameBg] = ImColor(0xfcd5e8ee); // Customized
		colors[ImGuiCol_FrameBgHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_FrameBgActive] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TitleBg] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_TitleBgActive] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_TitleBgCollapsed] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_MenuBarBg] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ScrollbarBg] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_ScrollbarGrab] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ScrollbarGrabActive] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_CheckMark] = ImColor(0xffa1a193);
		colors[ImGuiCol_SliderGrab] = ImColor(0xffc3d3d9); // Customized
		colors[ImGuiCol_SliderGrabActive] = ImColor(0xffc3d3d9); // Customized
		colors[ImGuiCol_Button] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ButtonHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ButtonActive] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_Header] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_HeaderHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_HeaderActive] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_Separator] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_SeparatorHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_SeparatorActive] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ResizeGrip] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ResizeGripHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ResizeGripActive] = ImColor(0xffa1a193);
		colors[ImGuiCol_Tab] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_TabHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TabSelected] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TabSelectedOverline] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TabDimmed] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_TabDimmedSelected] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_DockingPreview] = ImColor(0xeea1a193); // Customized
		colors[ImGuiCol_DockingEmptyBg] = ImColor();
		colors[ImGuiCol_PlotLines] = ImColor(0xffa1a193);
		colors[ImGuiCol_PlotLinesHovered] = ImColor(0xffa1a193);
		colors[ImGuiCol_PlotHistogram] = ImColor(0xffa1a193);
		colors[ImGuiCol_PlotHistogramHovered] = ImColor(0xffa1a193);
		colors[ImGuiCol_TextSelectedBg] = ImColor(0xffa1a193);
		colors[ImGuiCol_DragDropTarget] = ImColor(0xffa1a193);
		colors[ImGuiCol_NavCursor] = ImColor();
		colors[ImGuiCol_NavWindowingHighlight] = ImColor(0xee837b65); // Customized
		colors[ImGuiCol_NavWindowingDimBg] = ImColor(0x20362b00); // Customized
		colors[ImGuiCol_ModalWindowDimBg] = ImColor(0x20362b00); // Customized
		break;
	case 7:
		colors[ImGuiCol_Text] = ImColor(0xff6b4a57);
		colors[ImGuiCol_TextDisabled] = ImColor(0xffb79ba6);
		colors[ImGuiCol_WindowBg] = ImColor(0xfffff0f5);
		colors[ImGuiCol_ChildBg] = ImColor(0x00fff0f5);
		colors[ImGuiCol_PopupBg] = ImColor(0xfdfaf0f5);
		colors[ImGuiCol_Border] = ImColor(0xfff3d9e2);
		colors[ImGuiCol_BorderShadow] = ImColor();
		colors[ImGuiCol_FrameBg] = ImColor(0xfdfbe4ec);
		colors[ImGuiCol_FrameBgHovered] = ImColor(0xfff6d3df);
		colors[ImGuiCol_FrameBgActive] = ImColor(0xfff6d3df);
		colors[ImGuiCol_TitleBg] = ImColor(0xfffff0f5);
		colors[ImGuiCol_TitleBgActive] = ImColor(0xfffbe4ec);
		colors[ImGuiCol_TitleBgCollapsed] = ImColor(0xfffff0f5);
		colors[ImGuiCol_MenuBarBg] = ImColor(0xfffbe4ec);
		colors[ImGuiCol_ScrollbarBg] = ImColor(0xfffff0f5);
		colors[ImGuiCol_ScrollbarGrab] = ImColor(0xfff6d3df);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImColor(0xffecc0d0);
		colors[ImGuiCol_ScrollbarGrabActive] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_CheckMark] = ImColor(0xffd1698c);
		colors[ImGuiCol_SliderGrab] = ImColor(0xffe8a7bd);
		colors[ImGuiCol_SliderGrabActive] = ImColor(0xffd1698c);
		colors[ImGuiCol_Button] = ImColor(0xfffbe4ec);
		colors[ImGuiCol_ButtonHovered] = ImColor(0xfff6d3df);
		colors[ImGuiCol_ButtonActive] = ImColor(0xffecc0d0);
		colors[ImGuiCol_Header] = ImColor(0xfff6d3df);
		colors[ImGuiCol_HeaderHovered] = ImColor(0xffecc0d0);
		colors[ImGuiCol_HeaderActive] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_Separator] = ImColor(0xfff3d9e2);
		colors[ImGuiCol_SeparatorHovered] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_SeparatorActive] = ImColor(0xffd1698c);
		colors[ImGuiCol_ResizeGrip] = ImColor(0xfff6d3df);
		colors[ImGuiCol_ResizeGripHovered] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_ResizeGripActive] = ImColor(0xffd1698c);
		colors[ImGuiCol_Tab] = ImColor(0xfffff0f5);
		colors[ImGuiCol_TabHovered] = ImColor(0xfff6d3df);
		colors[ImGuiCol_TabSelected] = ImColor(0xfff6d3df);
		colors[ImGuiCol_TabSelectedOverline] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_TabDimmed] = ImColor(0xfffff0f5);
		colors[ImGuiCol_TabDimmedSelected] = ImColor(0xfff6d3df);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImColor(0xfff6d3df);
		colors[ImGuiCol_DockingPreview] = ImColor(0xeee0a9bd);
		colors[ImGuiCol_DockingEmptyBg] = ImColor();
		colors[ImGuiCol_PlotLines] = ImColor(0xffd1698c);
		colors[ImGuiCol_PlotLinesHovered] = ImColor(0xffb0506e);
		colors[ImGuiCol_PlotHistogram] = ImColor(0xffd1698c);
		colors[ImGuiCol_PlotHistogramHovered] = ImColor(0xffb0506e);
		colors[ImGuiCol_TextSelectedBg] = ImColor(0xfff19cb8);
		colors[ImGuiCol_DragDropTarget] = ImColor(0xffd1698c);
		colors[ImGuiCol_NavCursor] = ImColor();
		colors[ImGuiCol_NavWindowingHighlight] = ImColor(0xeee8a7bd);
		colors[ImGuiCol_NavWindowingDimBg] = ImColor(0x40bf7a94);
		colors[ImGuiCol_ModalWindowDimBg] = ImColor(0x40bf7a94);
		break;
	case 8: // Nord
		colors[ImGuiCol_Text] = ImVec4(0.847059f, 0.870588f, 0.913725f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.847059f, 0.870588f, 0.913725f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.298039f, 0.337255f, 0.415686f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.262745f, 0.298039f, 0.368627f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.298039f, 0.337255f, 0.415686f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.262745f, 0.298039f, 0.368627f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.298039f, 0.337255f, 0.415686f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.505882f, 0.631373f, 0.756863f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.298039f, 0.337255f, 0.415686f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.505882f, 0.631373f, 0.756863f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.262745f, 0.298039f, 0.368627f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.298039f, 0.337255f, 0.415686f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.505882f, 0.631373f, 0.756863f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.505882f, 0.631373f, 0.756863f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.505882f, 0.631373f, 0.756863f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.505882f, 0.631373f, 0.756863f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.533333f, 0.752941f, 0.815686f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 9: // Dracula
		colors[ImGuiCol_Text] = ImVec4(0.972549f, 0.972549f, 0.949020f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.972549f, 0.972549f, 0.949020f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.384314f, 0.447059f, 0.643137f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.305882f, 0.321569f, 0.439216f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.384314f, 0.447059f, 0.643137f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.129412f, 0.133333f, 0.172549f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.129412f, 0.133333f, 0.172549f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.266667f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.305882f, 0.321569f, 0.439216f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.384314f, 0.447059f, 0.643137f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.313725f, 0.980392f, 0.482353f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.741176f, 0.576471f, 0.976471f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.384314f, 0.447059f, 0.643137f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.741176f, 0.576471f, 0.976471f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.305882f, 0.321569f, 0.439216f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.384314f, 0.447059f, 0.643137f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.266667f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.266667f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.741176f, 0.576471f, 0.976471f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.741176f, 0.576471f, 0.976471f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.741176f, 0.576471f, 0.976471f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.741176f, 0.576471f, 0.976471f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.000000f, 0.474510f, 0.776471f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 10: // Monokai
		colors[ImGuiCol_Text] = ImVec4(0.972549f, 0.972549f, 0.949020f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.972549f, 0.972549f, 0.949020f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.458824f, 0.443137f, 0.368627f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.290196f, 0.278431f, 0.235294f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.286275f, 0.282353f, 0.243137f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.117647f, 0.121569f, 0.109804f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.117647f, 0.121569f, 0.109804f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.243137f, 0.239216f, 0.196078f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.290196f, 0.278431f, 0.235294f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.286275f, 0.282353f, 0.243137f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.976471f, 0.149020f, 0.447059f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.458824f, 0.443137f, 0.368627f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.976471f, 0.149020f, 0.447059f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.290196f, 0.278431f, 0.235294f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.286275f, 0.282353f, 0.243137f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.243137f, 0.239216f, 0.196078f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.243137f, 0.239216f, 0.196078f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.976471f, 0.149020f, 0.447059f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.976471f, 0.149020f, 0.447059f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.976471f, 0.149020f, 0.447059f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.976471f, 0.149020f, 0.447059f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.992157f, 0.592157f, 0.121569f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 11: // Gruvbox Dark
		colors[ImGuiCol_Text] = ImVec4(0.921569f, 0.858824f, 0.698039f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.921569f, 0.858824f, 0.698039f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.313725f, 0.286275f, 0.270588f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.313725f, 0.286275f, 0.270588f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.400000f, 0.360784f, 0.329412f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.196078f, 0.188235f, 0.184314f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.196078f, 0.188235f, 0.184314f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.235294f, 0.219608f, 0.211765f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.313725f, 0.286275f, 0.270588f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.400000f, 0.360784f, 0.329412f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.721569f, 0.733333f, 0.149020f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.313725f, 0.286275f, 0.270588f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.996078f, 0.501961f, 0.098039f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.313725f, 0.286275f, 0.270588f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.400000f, 0.360784f, 0.329412f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.235294f, 0.219608f, 0.211765f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.235294f, 0.219608f, 0.211765f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.996078f, 0.501961f, 0.098039f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.996078f, 0.501961f, 0.098039f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.996078f, 0.501961f, 0.098039f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.996078f, 0.501961f, 0.098039f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.980392f, 0.741176f, 0.184314f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 12: // Tokyo Night
		colors[ImGuiCol_Text] = ImVec4(0.752941f, 0.792157f, 0.960784f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.752941f, 0.792157f, 0.960784f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.231373f, 0.258824f, 0.380392f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.184314f, 0.207843f, 0.286275f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.231373f, 0.258824f, 0.380392f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.086275f, 0.086275f, 0.117647f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.086275f, 0.086275f, 0.117647f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.141176f, 0.156863f, 0.231373f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.184314f, 0.207843f, 0.286275f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.231373f, 0.258824f, 0.380392f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.619608f, 0.807843f, 0.415686f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.478431f, 0.635294f, 0.968627f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.231373f, 0.258824f, 0.380392f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.478431f, 0.635294f, 0.968627f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.184314f, 0.207843f, 0.286275f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.231373f, 0.258824f, 0.380392f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.141176f, 0.156863f, 0.231373f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.141176f, 0.156863f, 0.231373f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.478431f, 0.635294f, 0.968627f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.478431f, 0.635294f, 0.968627f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.478431f, 0.635294f, 0.968627f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.478431f, 0.635294f, 0.968627f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.490196f, 0.811765f, 1.000000f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 13: // Catppuccin Mocha
		colors[ImGuiCol_Text] = ImVec4(0.803922f, 0.839216f, 0.956863f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.803922f, 0.839216f, 0.956863f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.270588f, 0.278431f, 0.352941f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.270588f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.345098f, 0.356863f, 0.439216f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.094118f, 0.094118f, 0.145098f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.094118f, 0.094118f, 0.145098f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.192157f, 0.196078f, 0.266667f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.270588f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.345098f, 0.356863f, 0.439216f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.650980f, 0.890196f, 0.631373f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.537255f, 0.705882f, 0.980392f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.270588f, 0.278431f, 0.352941f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.537255f, 0.705882f, 0.980392f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.270588f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.345098f, 0.356863f, 0.439216f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.192157f, 0.196078f, 0.266667f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.192157f, 0.196078f, 0.266667f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.537255f, 0.705882f, 0.980392f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.537255f, 0.705882f, 0.980392f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.537255f, 0.705882f, 0.980392f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.537255f, 0.705882f, 0.980392f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.537255f, 0.862745f, 0.921569f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	default:
		for (ImGuiCol i = 0; i < ImGuiCol_COUNT; i++)
			config.get("STYLE", ImGui::GetStyleColorName(i), (float(&)[4])colors[i]);
		break;
	}

	switch (_editor_style_index)
	{
	case 0: // Dark
		_editor_palette[imgui::code_editor::color_default] = 0xffffffff;
		_editor_palette[imgui::code_editor::color_keyword] = 0xffd69c56;
		_editor_palette[imgui::code_editor::color_number_literal] = 0xff00ff00;
		_editor_palette[imgui::code_editor::color_string_literal] = 0xff7070e0;
		_editor_palette[imgui::code_editor::color_punctuation] = 0xffffffff;
		_editor_palette[imgui::code_editor::color_preprocessor] = 0xff409090;
		_editor_palette[imgui::code_editor::color_identifier] = 0xffaaaaaa;
		_editor_palette[imgui::code_editor::color_known_identifier] = 0xff9bc64d;
		_editor_palette[imgui::code_editor::color_preprocessor_identifier] = 0xffc040a0;
		_editor_palette[imgui::code_editor::color_comment] = 0xff206020;
		_editor_palette[imgui::code_editor::color_multiline_comment] = 0xff406020;
		_editor_palette[imgui::code_editor::color_background] = 0xff101010;
		_editor_palette[imgui::code_editor::color_cursor] = 0xffe0e0e0;
		_editor_palette[imgui::code_editor::color_selection] = 0x80a06020;
		_editor_palette[imgui::code_editor::color_error_marker] = 0x800020ff;
		_editor_palette[imgui::code_editor::color_warning_marker] = 0x8000ffff;
		_editor_palette[imgui::code_editor::color_line_number] = 0xff707000;
		_editor_palette[imgui::code_editor::color_current_line_fill] = 0x40000000;
		_editor_palette[imgui::code_editor::color_current_line_fill_inactive] = 0x40808080;
		_editor_palette[imgui::code_editor::color_current_line_edge] = 0x40a0a0a0;
		break;
	case 1: // Light
		_editor_palette[imgui::code_editor::color_default] = 0xff000000;
		_editor_palette[imgui::code_editor::color_keyword] = 0xffff0c06;
		_editor_palette[imgui::code_editor::color_number_literal] = 0xff008000;
		_editor_palette[imgui::code_editor::color_string_literal] = 0xff2020a0;
		_editor_palette[imgui::code_editor::color_punctuation] = 0xff000000;
		_editor_palette[imgui::code_editor::color_preprocessor] = 0xff409090;
		_editor_palette[imgui::code_editor::color_identifier] = 0xff404040;
		_editor_palette[imgui::code_editor::color_known_identifier] = 0xff606010;
		_editor_palette[imgui::code_editor::color_preprocessor_identifier] = 0xffc040a0;
		_editor_palette[imgui::code_editor::color_comment] = 0xff205020;
		_editor_palette[imgui::code_editor::color_multiline_comment] = 0xff405020;
		_editor_palette[imgui::code_editor::color_background] = 0xffffffff;
		_editor_palette[imgui::code_editor::color_cursor] = 0xff000000;
		_editor_palette[imgui::code_editor::color_selection] = 0x80600000;
		_editor_palette[imgui::code_editor::color_error_marker] = 0xa00010ff;
		_editor_palette[imgui::code_editor::color_warning_marker] = 0x8000ffff;
		_editor_palette[imgui::code_editor::color_line_number] = 0xff505000;
		_editor_palette[imgui::code_editor::color_current_line_fill] = 0x40000000;
		_editor_palette[imgui::code_editor::color_current_line_fill_inactive] = 0x40808080;
		_editor_palette[imgui::code_editor::color_current_line_edge] = 0x40000000;
		break;
	case 3: // Solarized Dark
		_editor_palette[imgui::code_editor::color_default] = 0xff969483;
		_editor_palette[imgui::code_editor::color_keyword] = 0xff0089b5;
		_editor_palette[imgui::code_editor::color_number_literal] = 0xff98a12a;
		_editor_palette[imgui::code_editor::color_string_literal] = 0xff98a12a;
		_editor_palette[imgui::code_editor::color_punctuation] = 0xff969483;
		_editor_palette[imgui::code_editor::color_preprocessor] = 0xff164bcb;
		_editor_palette[imgui::code_editor::color_identifier] = 0xff969483;
		_editor_palette[imgui::code_editor::color_known_identifier] = 0xff969483;
		_editor_palette[imgui::code_editor::color_preprocessor_identifier] = 0xffc4716c;
		_editor_palette[imgui::code_editor::color_comment] = 0xff756e58;
		_editor_palette[imgui::code_editor::color_multiline_comment] = 0xff756e58;
		_editor_palette[imgui::code_editor::color_background] = 0xff362b00;
		_editor_palette[imgui::code_editor::color_cursor] = 0xff969483;
		_editor_palette[imgui::code_editor::color_selection] = 0xa0756e58;
		_editor_palette[imgui::code_editor::color_error_marker] = 0x7f2f32dc;
		_editor_palette[imgui::code_editor::color_warning_marker] = 0x7f0089b5;
		_editor_palette[imgui::code_editor::color_line_number] = 0xff756e58;
		_editor_palette[imgui::code_editor::color_current_line_fill] = 0x7f423607;
		_editor_palette[imgui::code_editor::color_current_line_fill_inactive] = 0x7f423607;
		_editor_palette[imgui::code_editor::color_current_line_edge] = 0x7f423607;
		break;
	case 4: // Solarized Light
		_editor_palette[imgui::code_editor::color_default] = 0xff837b65;
		_editor_palette[imgui::code_editor::color_keyword] = 0xff0089b5;
		_editor_palette[imgui::code_editor::color_number_literal] = 0xff98a12a;
		_editor_palette[imgui::code_editor::color_string_literal] = 0xff98a12a;
		_editor_palette[imgui::code_editor::color_punctuation] = 0xff756e58;
		_editor_palette[imgui::code_editor::color_preprocessor] = 0xff164bcb;
		_editor_palette[imgui::code_editor::color_identifier] = 0xff837b65;
		_editor_palette[imgui::code_editor::color_known_identifier] = 0xff837b65;
		_editor_palette[imgui::code_editor::color_preprocessor_identifier] = 0xffc4716c;
		_editor_palette[imgui::code_editor::color_comment] = 0xffa1a193;
		_editor_palette[imgui::code_editor::color_multiline_comment] = 0xffa1a193;
		_editor_palette[imgui::code_editor::color_background] = 0xffe3f6fd;
		_editor_palette[imgui::code_editor::color_cursor] = 0xff837b65;
		_editor_palette[imgui::code_editor::color_selection] = 0x60a1a193;
		_editor_palette[imgui::code_editor::color_error_marker] = 0x7f2f32dc;
		_editor_palette[imgui::code_editor::color_warning_marker] = 0x7f0089b5;
		_editor_palette[imgui::code_editor::color_line_number] = 0xffa1a193;
		_editor_palette[imgui::code_editor::color_current_line_fill] = 0x7fd5e8ee;
		_editor_palette[imgui::code_editor::color_current_line_fill_inactive] = 0x7fd5e8ee;
		_editor_palette[imgui::code_editor::color_current_line_edge] = 0x7fd5e8ee;
		break;
	case 2:
	default:
		ImVec4 value;
		for (ImGuiCol i = 0; i < imgui::code_editor::color_palette_max; i++)
			value = ImGui::ColorConvertU32ToFloat4(_editor_palette[i]), // Get default value first
			config.get("STYLE", imgui::code_editor::get_palette_color_name(i), (float(&)[4])value),
			_editor_palette[i] = ImGui::ColorConvertFloat4ToU32(value);
		break;
	}

	_editor_palette[imgui::code_editor::color_background] = ImGui::ColorConvertFloat4ToU32(_imgui_context->Style.Colors[ImGuiCol_Button]);
	_editor_palette[imgui::code_editor::color_default] = ImGui::ColorConvertFloat4ToU32(_imgui_context->Style.Colors[ImGuiCol_Text]);
}
void reshade::runtime::save_custom_style() const
{
	ini_file &config = ini_file::load_cache(_config_path);

	if (_style_index == 3 || _style_index == 4) // Custom Simple, Custom Advanced
	{
		for (ImGuiCol i = 0; i < ImGuiCol_COUNT; i++)
			config.set("STYLE", ImGui::GetStyleColorName(i), (const float(&)[4])_imgui_context->Style.Colors[i]);
	}

	if (_editor_style_index == 2) // Custom
	{
		ImVec4 value;
		for (ImGuiCol i = 0; i < imgui::code_editor::color_palette_max; i++)
			value = ImGui::ColorConvertU32ToFloat4(_editor_palette[i]),
			config.set("STYLE", imgui::code_editor::get_palette_color_name(i), (const float(&)[4])value);
	}
}

void reshade::runtime::draw_gui()
{
	assert(_is_initialized);

	bool show_overlay = _show_overlay;
	api::input_source show_overlay_source = _imgui_context->NavInputSource == ImGuiInputSource_Mouse ? api::input_source::mouse : api::input_source::keyboard;

	if (_input != nullptr)
	{
		if (_show_overlay && !_ignore_shortcuts && _input->is_key_pressed(input::key_escape) &&
			(_input_processing_mode == 2 || (_input_processing_mode == 1 && (_imgui_context->IO.WantCaptureMouse || _imgui_context->IO.WantCaptureKeyboard))) && !_imgui_context->IO.NavVisible)
			show_overlay = false; // Close when pressing the escape button, input focus is on the overlay and not currently navigating with the keyboard
		else if (!_ignore_shortcuts && _input->is_key_pressed(_overlay_key_data, _force_shortcut_modifiers) && _imgui_context->ActiveId == 0)
			show_overlay = !_show_overlay;

		if (!_ignore_shortcuts)
		{
			if (_input->is_key_pressed(_fps_key_data, _force_shortcut_modifiers))
				_show_fps = _show_fps ? 0 : 1;
			if (_input->is_key_pressed(_frametime_key_data, _force_shortcut_modifiers))
				_show_frametime = _show_frametime ? 0 : 1;
		}
	}

	if (_input_gamepad != nullptr)
	{
		if (_input_gamepad->is_button_down(input_gamepad::button_left_shoulder) &&
			_input_gamepad->is_button_down(input_gamepad::button_right_shoulder) &&
			_input_gamepad->is_button_pressed(input_gamepad::button_start))
		{
			show_overlay = !_show_overlay;
			show_overlay_source = api::input_source::gamepad;
		}
	}

	if (show_overlay != _show_overlay)
		open_overlay(show_overlay, show_overlay_source);

	const bool show_splash_window = _show_splash && (is_loading() || (_reload_count <= 1 && (_last_present_time - _last_reload_time) < std::chrono::seconds(5)) || (!_show_overlay && _tutorial_index == 0 && _input != nullptr));

	// Do not show this message in the same frame the screenshot is taken (so that it won't show up on the GUI screenshot)
	const bool show_screenshot_message = (_show_screenshot_message || !_last_screenshot_save_successful) && !_should_save_screenshot && (_last_present_time - _last_screenshot_time) < std::chrono::seconds(_last_screenshot_save_successful ? 3 : 5);
	const bool show_preset_transition_message = _show_preset_transition_message && _is_in_preset_transition;
	const bool show_message_window = show_screenshot_message || show_preset_transition_message || !_preset_save_successful;

	const bool show_clock = _show_clock == 1 || (_show_overlay && _show_clock > 1);
	const bool show_fps = _show_fps == 1 || (_show_overlay && _show_fps > 1);
	const bool show_frametime = _show_frametime == 1 || (_show_overlay && _show_frametime > 1);
	const bool show_preset_name = _show_preset_name == 1 || (_show_overlay && _show_preset_name > 1);
	bool show_statistics_window = show_clock || show_fps || show_frametime || show_preset_name;
#if RESHADE_ADDON
	for (const addon_info &info : addon_loaded_info)
	{
		for (const addon_info::overlay_callback &widget : info.overlay_callbacks)
		{
			if (widget.title == "OSD")
			{
				show_statistics_window = true;
				break;
			}
		}
	}
#endif

	_ignore_shortcuts = false;
	_gather_gpu_statistics = false;
	_effects_expanded_state &= 2;

	// 检测加载状态变化，计算加载耗时（独立于 overlay 和 splash 窗口状态）
	{
		const bool is_now_loading = (_reload_remaining_effects != std::numeric_limits<size_t>::max());

		if (is_now_loading && !s_reload_timing_active)
		{
			// 加载开始：记录起始时间，清除旧编译耗时记录
			s_reload_start_time = std::chrono::steady_clock::now();
			s_reload_timing_active = true;
			s_effect_compile_times.clear();
			s_effect_compile_times_by_index.clear();
			s_prev_effect_compiled.assign(_effects.size(), false);
		}
		else if (!is_now_loading && s_reload_timing_active && _reload_count != s_reload_recorded_count)
		{
			// 加载完成：记录总耗时，并确保所有已编译效果都被记录
			const auto now = std::chrono::steady_clock::now();
			s_last_load_duration = std::chrono::duration_cast<std::chrono::duration<float>>(
				now - s_reload_start_time).count();
			s_reload_recorded_count = _reload_count;
			s_reload_timing_active = false;

			// 记录最后一批编译完成的效果文件
			for (size_t i = 0; i < _effects.size(); ++i)
			{
				if (_effects[i].compiled)
				{
					const std::string filename = _effects[i].source_file.filename().u8string();
					if (s_effect_compile_times.find(filename) == s_effect_compile_times.end())
					{
						const float elapsed = std::chrono::duration_cast<std::chrono::duration<float>>(
							now - s_reload_start_time).count();
						s_effect_compile_times[filename] = elapsed;
					}
				}
			}

			// === 从日志文件解析精确的编译耗时，覆盖内存跟踪的近似值 ===
			{
				std::filesystem::path log_path = global_config().path();
				log_path.replace_extension(L".log");

				FILE *file = _wfsopen(log_path.c_str(), L"r", SH_DENYNO);
				if (file)
				{
					char line[4096];
					while (fgets(line, sizeof(line), file))
					{
						const char compile_marker[] = "Successfully compiled '";
						const char *found = strstr(line, compile_marker);
						if (!found)
							continue;

						found += sizeof(compile_marker) - 1;
						const char *path_end = strchr(found, '\'');
						if (!path_end)
							continue;

						const std::string full_path(found, path_end - found);
						const std::string filename = std::filesystem::path(full_path).filename().u8string();

						const char in_marker[] = "in ";
						const char *in_pos = strstr(path_end, in_marker);
						if (!in_pos)
							continue;

						in_pos += sizeof(in_marker) - 1;
						const float compile_time = static_cast<float>(std::atof(in_pos));

						// 覆盖内存跟踪的近似值，使用日志中的精确值
						s_effect_compile_times[filename] = compile_time;
					}
					fclose(file);
				}
			}
		}
		// 构建按效果索引的编译耗时数组：仅在重载完成时执行一次，读取端即可 O(1) 免字符串分配
		s_effect_compile_times_by_index.assign(_effects.size(), 0.0f);
		for (size_t i = 0; i < _effects.size(); ++i)
			if (const auto compile_it = s_effect_compile_times.find(_effects[i].source_file.filename().u8string());
				compile_it != s_effect_compile_times.end())
				s_effect_compile_times_by_index[i] = compile_it->second;
		else if (is_now_loading && s_reload_timing_active)
		{
			// 加载过程中：逐帧检测每个效果文件的编译状态变化
			const auto now = std::chrono::steady_clock::now();

			// 确保跟踪数组大小与效果数量一致
			if (s_prev_effect_compiled.size() != _effects.size())
				s_prev_effect_compiled.assign(_effects.size(), false);

			for (size_t i = 0; i < _effects.size(); ++i)
			{
				if (_effects[i].compiled && !s_prev_effect_compiled[i])
				{
					// 此效果文件刚编译完成，记录从加载开始到现在的累计耗时
					const std::string filename = _effects[i].source_file.filename().u8string();
					const float elapsed = std::chrono::duration_cast<std::chrono::duration<float>>(
						now - s_reload_start_time).count();
					s_effect_compile_times[filename] = elapsed;
				}
				s_prev_effect_compiled[i] = _effects[i].compiled;
			}
		}
	}
	if (!show_splash_window && !show_message_window && !show_statistics_window && !_show_overlay && _preview_texture == std::numeric_limits<size_t>::max()
#if RESHADE_ADDON
		&& !has_addon_event<addon_event::reshade_overlay>()
#endif
		)
	{
		if (_primary_input_handler && _input != nullptr)
		{
			_input->block_mouse_input(_block_input_next_frame);
			_input->block_keyboard_input(_block_input_next_frame);
			_input->block_mouse_cursor_warping(_block_input_next_frame);
		}
		s_hide_system_cursor.store(false);
		return;
	}

	build_font_atlas();

	ImGuiContext *const backup_context = ImGui::GetCurrentContext();
	ImGui::SetCurrentContext(_imgui_context);

	ImGuiIO &imgui_io = _imgui_context->IO;
	imgui_io.DeltaTime = _last_frame_duration.count() * 1e-9f;
	imgui_io.DisplaySize.x = static_cast<float>(_width);
	imgui_io.DisplaySize.y = static_cast<float>(_height);

	if (_input != nullptr)
	{
		imgui_io.MouseDrawCursor = false;

		// Scale mouse position in case render resolution does not match the window size
		unsigned int max_position[2];
		_input->max_mouse_position(max_position);
		imgui_io.AddMousePosEvent(
			_input->mouse_position_x() * (imgui_io.DisplaySize.x / max_position[0]),
			_input->mouse_position_y() * (imgui_io.DisplaySize.y / max_position[1]));

		// Add wheel delta to the current absolute mouse wheel position
		imgui_io.AddMouseWheelEvent(0.0f, _input->mouse_wheel_delta());

		// Update all the button states
		constexpr std::pair<ImGuiKey, unsigned int> key_mappings[] = {
			{ ImGuiKey_Tab, input::key_tab },
			{ ImGuiKey_LeftArrow, input::key_left },
			{ ImGuiKey_RightArrow, input::key_right },
			{ ImGuiKey_UpArrow, input::key_up },
			{ ImGuiKey_DownArrow, input::key_down },
			{ ImGuiKey_PageUp, input::key_page_up },
			{ ImGuiKey_PageDown, input::key_page_down },
			{ ImGuiKey_End, input::key_end },
			{ ImGuiKey_Home, input::key_home },
			{ ImGuiKey_Insert, input::key_insert },
			{ ImGuiKey_Delete, input::key_delete },
			{ ImGuiKey_Backspace, input::key_backspace },
			{ ImGuiKey_Space, input::key_space },
			{ ImGuiKey_Enter, input::key_return },
			{ ImGuiKey_Escape, input::key_escape },
			{ ImGuiKey_LeftCtrl, input::key_left_ctrl },
			{ ImGuiKey_LeftShift, input::key_left_shift },
			{ ImGuiKey_LeftAlt, input::key_left_alt },
			{ ImGuiKey_LeftSuper, input::key_left_windows },
			{ ImGuiKey_RightCtrl, input::key_right_ctrl },
			{ ImGuiKey_RightShift, input::key_right_shift },
			{ ImGuiKey_RightAlt, input::key_right_alt },
			{ ImGuiKey_RightSuper, input::key_right_windows },
			{ ImGuiKey_Menu, input::key_application },
			{ ImGuiKey_0, '0' },
			{ ImGuiKey_1, '1' },
			{ ImGuiKey_2, '2' },
			{ ImGuiKey_3, '3' },
			{ ImGuiKey_4, '4' },
			{ ImGuiKey_5, '5' },
			{ ImGuiKey_6, '6' },
			{ ImGuiKey_7, '7' },
			{ ImGuiKey_8, '8' },
			{ ImGuiKey_9, '9' },
			{ ImGuiKey_A, 'A' },
			{ ImGuiKey_B, 'B' },
			{ ImGuiKey_C, 'C' },
			{ ImGuiKey_D, 'D' },
			{ ImGuiKey_E, 'E' },
			{ ImGuiKey_F, 'F' },
			{ ImGuiKey_G, 'G' },
			{ ImGuiKey_H, 'H' },
			{ ImGuiKey_I, 'I' },
			{ ImGuiKey_J, 'J' },
			{ ImGuiKey_K, 'K' },
			{ ImGuiKey_L, 'L' },
			{ ImGuiKey_M, 'M' },
			{ ImGuiKey_N, 'N' },
			{ ImGuiKey_O, 'O' },
			{ ImGuiKey_P, 'P' },
			{ ImGuiKey_Q, 'Q' },
			{ ImGuiKey_R, 'R' },
			{ ImGuiKey_S, 'S' },
			{ ImGuiKey_T, 'T' },
			{ ImGuiKey_U, 'U' },
			{ ImGuiKey_V, 'V' },
			{ ImGuiKey_W, 'W' },
			{ ImGuiKey_X, 'X' },
			{ ImGuiKey_Y, 'Y' },
			{ ImGuiKey_Z, 'Z' },
			{ ImGuiKey_F1, input::key_f1 },
			{ ImGuiKey_F2, input::key_f2 },
			{ ImGuiKey_F3, input::key_f3 },
			{ ImGuiKey_F4, input::key_f4 },
			{ ImGuiKey_F5, input::key_f5 },
			{ ImGuiKey_F6, input::key_f6 },
			{ ImGuiKey_F7, input::key_f7 },
			{ ImGuiKey_F8, input::key_f8 },
			{ ImGuiKey_F9, input::key_f9 },
			{ ImGuiKey_F10, input::key_f10 },
			{ ImGuiKey_F11, input::key_f11 },
			{ ImGuiKey_F12, input::key_f12 },
			{ ImGuiKey_Apostrophe, input::key_apostrophe },
			{ ImGuiKey_Comma, input::key_comma },
			{ ImGuiKey_Minus, input::key_minus },
			{ ImGuiKey_Period, input::key_period },
			{ ImGuiKey_Slash, input::key_slash },
			{ ImGuiKey_Semicolon, input::key_semicolon },
			{ ImGuiKey_Equal, input::key_plus },
			{ ImGuiKey_LeftBracket, input::key_left_bracket },
			{ ImGuiKey_Backslash, input::key_backslash },
			{ ImGuiKey_RightBracket, input::key_right_bracket },
			{ ImGuiKey_GraveAccent, input::key_grave_accent },
			{ ImGuiKey_CapsLock, input::key_caps_lock },
			{ ImGuiKey_ScrollLock, input::key_scroll_lock },
			{ ImGuiKey_NumLock, input::key_num_lock },
			{ ImGuiKey_PrintScreen, input::key_print_screen },
			{ ImGuiKey_Pause, input::key_pause },
			{ ImGuiKey_Keypad0, input::key_numpad_0 },
			{ ImGuiKey_Keypad1, input::key_numpad_1 },
			{ ImGuiKey_Keypad2, input::key_numpad_2 },
			{ ImGuiKey_Keypad3, input::key_numpad_3 },
			{ ImGuiKey_Keypad4, input::key_numpad_4 },
			{ ImGuiKey_Keypad5, input::key_numpad_5 },
			{ ImGuiKey_Keypad6, input::key_numpad_6 },
			{ ImGuiKey_Keypad7, input::key_numpad_7 },
			{ ImGuiKey_Keypad8, input::key_numpad_8 },
			{ ImGuiKey_Keypad9, input::key_numpad_9 },
			{ ImGuiKey_KeypadDecimal, input::key_numpad_decimal },
			{ ImGuiKey_KeypadDivide, input::key_numpad_divide },
			{ ImGuiKey_KeypadMultiply, input::key_numpad_multiply },
			{ ImGuiKey_KeypadSubtract, input::key_numpad_subtract },
			{ ImGuiKey_KeypadAdd, input::key_numpad_add },
			{ ImGuiMod_Ctrl, input::key_ctrl },
			{ ImGuiMod_Shift, input::key_shift },
			{ ImGuiMod_Alt, input::key_alt },
			{ ImGuiMod_Super, input::key_application },
		};

		for (const std::pair<ImGuiKey, unsigned int> &mapping : key_mappings)
			imgui_io.AddKeyEvent(mapping.first, _input->is_key_down(mapping.second));
		for (ImGuiMouseButton i = 0; i < ImGuiMouseButton_COUNT; i++)
			imgui_io.AddMouseButtonEvent(i, _input->is_mouse_button_down(i));
		for (ImWchar16 c : _input->text_input())
			imgui_io.AddInputCharacterUTF16(c);
	}

	if (_input_gamepad != nullptr)
	{
		if (_input_gamepad->is_connected())
		{
			imgui_io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

			constexpr std::pair<ImGuiKey, input_gamepad::button> button_mappings[] = {
				{ ImGuiKey_GamepadStart, input_gamepad::button_start },
				{ ImGuiKey_GamepadBack, input_gamepad::button_back },
				{ ImGuiKey_GamepadFaceLeft, input_gamepad::button_x },
				{ ImGuiKey_GamepadFaceRight, input_gamepad::button_b },
				{ ImGuiKey_GamepadFaceUp, input_gamepad::button_y },
				{ ImGuiKey_GamepadFaceDown, input_gamepad::button_a },
				{ ImGuiKey_GamepadDpadLeft, input_gamepad::button_dpad_left },
				{ ImGuiKey_GamepadDpadRight, input_gamepad::button_dpad_right },
				{ ImGuiKey_GamepadDpadUp, input_gamepad::button_dpad_up },
				{ ImGuiKey_GamepadDpadDown, input_gamepad::button_dpad_down },
				{ ImGuiKey_GamepadL1, input_gamepad::button_left_shoulder },
				{ ImGuiKey_GamepadR1, input_gamepad::button_right_shoulder },
				{ ImGuiKey_GamepadL3, input_gamepad::button_left_thumb },
				{ ImGuiKey_GamepadR3, input_gamepad::button_right_thumb },
			};

			for (const std::pair<ImGuiKey, input_gamepad::button> &mapping : button_mappings)
				imgui_io.AddKeyEvent(mapping.first, _input_gamepad->is_button_down(mapping.second));

			imgui_io.AddKeyAnalogEvent(ImGuiKey_GamepadL2, _input_gamepad->left_trigger_position() != 0.0f, _input_gamepad->left_trigger_position());
			imgui_io.AddKeyAnalogEvent(ImGuiKey_GamepadR2, _input_gamepad->right_trigger_position() != 0.0f, _input_gamepad->right_trigger_position());
			imgui_io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, _input_gamepad->left_thumb_axis_x() < 0.0f, -std::min(_input_gamepad->left_thumb_axis_x(), 0.0f));
			imgui_io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, _input_gamepad->left_thumb_axis_x() > 0.0f, std::max(_input_gamepad->left_thumb_axis_x(), 0.0f));
			imgui_io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, _input_gamepad->left_thumb_axis_y() > 0.0f, std::max(_input_gamepad->left_thumb_axis_y(), 0.0f));
			imgui_io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, _input_gamepad->left_thumb_axis_y() < 0.0f, -std::min(_input_gamepad->left_thumb_axis_y(), 0.0f));
		}
		else
		{
			imgui_io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
		}
	}

	ImGui::NewFrame();

	// Reset input source to mouse when the cursor is moved
	if (_input != nullptr && (_input->mouse_movement_delta_x() != 0 || _input->mouse_movement_delta_y() != 0))
		_imgui_context->NavInputSource = ImGuiInputSource_Mouse;

#if RESHADE_LOCALIZATION
	const std::string prev_language = resources::set_current_language(_selected_language);
	_current_language = resources::get_current_language();
#endif

	ImVec2 viewport_offset = ImVec2(0, 0);
	const bool show_spinner = _reload_count > 1 && _tutorial_index != 0;

	// Create ImGui widgets and windows
	if (show_splash_window && !(show_spinner && show_overlay))
	{
		ImGui::SetNextWindowPos(_imgui_context->Style.WindowPadding);
		ImGui::SetNextWindowSize(ImVec2(imgui_io.DisplaySize.x - 20.0f, 0.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.862745f, 0.862745f, 0.862745f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.117647f, 0.117647f, 0.117647f, show_spinner ? 0.0f : 0.7f));
		ImGui::Begin("Splash Window", nullptr,
			ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoNav |
			ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoInputs |
			ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoDocking |
			ImGuiWindowFlags_NoFocusOnAppearing);

		if (show_spinner)
		{
			const float progress = _effects.size() > 0
				? std::clamp(static_cast<float>(_effects.size() - _reload_remaining_effects) / static_cast<float>(_effects.size()), 0.0f, 1.0f)
				: 0.0f;
			const bool jt_has_detail = _reload_remaining_effects != 0 && _reload_remaining_effects != std::numeric_limits<size_t>::max();
			std::string jt_detail;
			if (jt_has_detail)
			{
				const float jt_elapsed = s_reload_timing_active
					? std::chrono::duration_cast<std::chrono::duration<float>>(std::chrono::steady_clock::now() - s_reload_start_time).count()
					: 0.0f;
				jt_detail = zm_build_load_detail(_effects.size(), _reload_remaining_effects.load(), jt_elapsed);
			}
			if (!load_logo_texture(_device, _graphics_queue))
			{
				imgui::spinner(progress, 16.0f * ImGui::GetFontSize() / 13, 10.0f * ImGui::GetFontSize() / 13);
				if (jt_has_detail)
					ImGui::TextUnformatted(jt_detail.c_str());
			}
			else
			{
				draw_loading_logo(progress, false, jt_has_detail ? jt_detail.c_str() : nullptr);
			}
		}
		else
		{
			ImGui::TextUnformatted(VERSION_STRING_PRODUCT);

			ImGui::TextUnformatted("欢迎加入 ZM Shade Pro Q群 1 0 6 0 1 0 6 4 4 4 ");

			ImGui::Spacing();

			if (_reload_remaining_effects != 0 && _reload_remaining_effects != std::numeric_limits<size_t>::max())
			{
				const float pbar_progress = _effects.size() > 0
					? std::clamp(static_cast<float>(_effects.size() - _reload_remaining_effects) / static_cast<float>(_effects.size()), 0.0f, 1.0f)
					: 0.0f;
				ImGui::ProgressBar(pbar_progress, ImVec2(ImGui::GetContentRegionAvail().x, 0), "");
				ImGui::SameLine(15);
				ImGui::Text(_(
					"Compiling (%zu effects remaining) ... "
					"This might take a while. The application could become unresponsive for some time."),
					_reload_remaining_effects.load());

				// 编译进度细分
				const float jt_elapsed = s_reload_timing_active
					? std::chrono::duration_cast<std::chrono::duration<float>>(std::chrono::steady_clock::now() - s_reload_start_time).count()
					: 0.0f;
				const std::string jt_detail = zm_build_load_detail(_effects.size(), _reload_remaining_effects.load(), jt_elapsed);
				ImGui::TextUnformatted(jt_detail.c_str());
			}
			else
			{
				ImGui::ProgressBar(0.0f, ImVec2(ImGui::GetContentRegionAvail().x, 0), "");
				ImGui::SameLine(15);

				if (_input == nullptr)
				{
					ImGui::TextColored(COLOR_YELLOW, _("No keyboard or mouse input available."));
					if (_input_gamepad != nullptr)
					{
						ImGui::SameLine();
						ImGui::TextColored(COLOR_YELLOW, _("Use gamepad instead: Press 'left + right shoulder + start button' to open the configuration overlay."));
					}
				}
				else if (_tutorial_index == 0)
				{
					const std::string label = _("ReShade is now installed successfully! Press '%s' to start the tutorial.");
					const size_t key_offset = label.find("%s");

					ImGui::TextUnformatted(label.c_str(), label.c_str() + key_offset);
					ImGui::SameLine(0.0f, 0.0f);
					ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
					ImGui::TextUnformatted(input::key_name(_overlay_key_data).c_str());
					ImGui::PopStyleColor();
					ImGui::SameLine(0.0f, 0.0f);
					ImGui::TextUnformatted(label.c_str() + key_offset + 2, label.c_str() + label.size());
				}
				else
				{
					const std::string label = _("Press '%s' to open the configuration overlay.");
					const size_t key_offset = label.find("%s");

					ImGui::TextUnformatted(label.c_str(), label.c_str() + key_offset);
					ImGui::SameLine(0.0f, 0.0f);
					ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
					ImGui::TextUnformatted(input::key_name(_overlay_key_data).c_str());
					ImGui::PopStyleColor();
					ImGui::SameLine(0.0f, 0.0f);
					ImGui::TextUnformatted(label.c_str() + key_offset + 2, label.c_str() + label.size());
				}
			}

			std::string error_message;
#if RESHADE_ADDON
			if (!addon_all_loaded)
				error_message += static_cast<std::string &&>(_("There were errors loading some add-ons.") + " ");
#endif
			if (!_last_reload_successful)
				error_message += static_cast<std::string &&>(_("There were errors loading some effects.") + " ");

			if (!error_message.empty())
			{
				error_message += static_cast<std::string &&>(_("Check the log for more details."));
				ImGui::Spacing();
				ImGui::TextColored(COLOR_RED, error_message.c_str());
			}
		}

		viewport_offset.y += ImGui::GetWindowHeight() + _imgui_context->Style.WindowPadding.x; // Add small space between windows

		ImGui::End();
		ImGui::PopStyleColor(2);
		ImGui::PopStyleVar();
	}

	if (show_message_window)
	{
		ImGui::SetNextWindowPos(_imgui_context->Style.WindowPadding + viewport_offset);
		ImGui::SetNextWindowSize(ImVec2(imgui_io.DisplaySize.x - 20.0f, 0.0f));
		ImGui::Begin("Message Window", nullptr,
			ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoNav |
			ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoInputs |
			ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoDocking |
			ImGuiWindowFlags_NoFocusOnAppearing);

		if (!_preset_save_successful)
		{
			ImGui::TextColored(COLOR_RED, _("Unable to save configuration and/or current preset. Make sure file permissions are set up to allow writing to these paths and their parent directories:\n%s\n%s"), _config_path.u8string().c_str(), _current_preset_path.u8string().c_str());
		}
		else if (show_screenshot_message)
		{
			if (!_last_screenshot_save_successful)
				if (_screenshot_directory_creation_successful)
					ImGui::TextColored(COLOR_RED, _("Unable to save screenshot because of an internal error (the format may not be supported or the drive may be full)."));
				else
					ImGui::TextColored(COLOR_RED, _("Unable to save screenshot because path could not be created: %s"), (g_reshade_base_path / _screenshot_path).u8string().c_str());
			else
				ImGui::Text(_("Screenshot successfully saved to %s"), _last_screenshot_file.u8string().c_str());
		}
		else if (show_preset_transition_message)
		{
			ImGui::Text(_("Switching preset to %s ..."), _current_preset_path.stem().u8string().c_str());
		}

		viewport_offset.y += ImGui::GetWindowHeight() + _imgui_context->Style.WindowPadding.x; // Add small space between windows

		ImGui::End();
	}

	if (show_statistics_window && !show_splash_window && !show_message_window)
	{
		ImVec2 fps_window_pos(5, 5);
		ImVec2 fps_window_size(200, 0);

		// Get last calculated window size (because of 'ImGuiWindowFlags_AlwaysAutoResize')
		if (ImGuiWindow *const fps_window = ImGui::FindWindowByName("OSD"))
		{
			fps_window_size = fps_window->Size;
			fps_window_size.y = std::max(fps_window_size.y, _imgui_context->Style.FramePadding.y * 4.0f + _imgui_context->Style.ItemSpacing.y +
				(_imgui_context->Style.ItemSpacing.y + _imgui_context->Style.FontSizeBase * _fps_scale) * ((show_clock ? 1 : 0) + (show_fps ? 1 : 0) + (show_frametime ? 1 : 0) + (show_preset_name ? 1 : 0)));
		}

		if (_fps_pos % 2)
			fps_window_pos.x = imgui_io.DisplaySize.x - fps_window_size.x - 5;
		if (_fps_pos > 1)
			fps_window_pos.y = imgui_io.DisplaySize.y - fps_window_size.y - 5;

		ImGui::SetNextWindowPos(fps_window_pos);
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(_fps_col[0], _fps_col[1], _fps_col[2], _fps_col[3]));
		ImGui::Begin("OSD", nullptr,
			ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoNav |
			ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoInputs |
			ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoDocking |
			ImGuiWindowFlags_NoFocusOnAppearing |
			ImGuiWindowFlags_NoBackground |
			ImGuiWindowFlags_AlwaysAutoResize);

		ImGui::PushFont(nullptr, _imgui_context->Style.FontSizeBase * _fps_scale);

		const float content_width = ImGui::GetContentRegionAvail().x;
		char temp[32];

		if (show_clock)
		{
			const std::time_t t = std::chrono::system_clock::to_time_t(_current_time);
			struct tm tm; localtime_s(&tm, &t);

			int temp_size;
			switch (_clock_format)
			{
			default:
			case 0:
				temp_size = ImFormatString(temp, IM_ARRAYSIZE(temp), "%02d:%02d", tm.tm_hour, tm.tm_min);
				break;
			case 1:
				temp_size = ImFormatString(temp, IM_ARRAYSIZE(temp), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
				break;
			case 2:
				temp_size = ImFormatString(temp, IM_ARRAYSIZE(temp), "%.4d-%.2d-%.2d %02d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
				break;
			}
			if (_fps_pos % 2) // Align text to the right of the window
				ImGui::SetCursorPosX(content_width - ImGui::CalcTextSize(temp, temp + temp_size).x + _imgui_context->Style.ItemSpacing.x);
			ImGui::TextUnformatted(temp, temp + temp_size);
		}
		if (show_fps)
		{
			const int temp_size = ImFormatString(temp, IM_ARRAYSIZE(temp), "%.0f fps", imgui_io.Framerate);
			if (_fps_pos % 2)
				ImGui::SetCursorPosX(content_width - ImGui::CalcTextSize(temp, temp + temp_size).x + _imgui_context->Style.ItemSpacing.x);
			ImGui::TextUnformatted(temp, temp + temp_size);
		}
		if (show_frametime)
		{
			const int temp_size = ImFormatString(temp, IM_ARRAYSIZE(temp), "%5.2f ms", 1000.0f / imgui_io.Framerate);
			if (_fps_pos % 2)
				ImGui::SetCursorPosX(content_width - ImGui::CalcTextSize(temp, temp + temp_size).x + _imgui_context->Style.ItemSpacing.x);
			ImGui::TextUnformatted(temp, temp + temp_size);
		}
		if (show_preset_name)
		{
			const std::string preset_name = _current_preset_path.stem().u8string();
			if (_fps_pos % 2)
				ImGui::SetCursorPosX(content_width - ImGui::CalcTextSize(preset_name.c_str(), preset_name.c_str() + preset_name.size()).x + _imgui_context->Style.ItemSpacing.x);
			ImGui::TextUnformatted(preset_name.c_str(), preset_name.c_str() + preset_name.size());
		}

		ImGui::Dummy(ImVec2(200, 0)); // Force a minimum window width

		ImGui::PopFont();

		ImGui::End();
		ImGui::PopStyleColor();
	}

	if (_show_overlay)
	{
		const ImGuiViewport *const viewport = ImGui::GetMainViewport();

		// Change font size if user presses the control key and moves the mouse wheel
		if (!_no_font_scaling && imgui_io.KeyCtrl && imgui_io.MouseWheel != 0 && ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow))
		{
			_imgui_context->Style.FontScaleMain = ImClamp(_imgui_context->Style.FontScaleMain + imgui_io.MouseWheel * 0.25f, 0.5f, 4.0f);
			save_config();

			_is_font_scaling = true;
		}

		if (_is_font_scaling)
		{
			if (!imgui_io.KeyCtrl)
				_is_font_scaling = false;

			ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, _imgui_context->Style.WindowPadding * 2.0f);
			ImGui::Begin("FontScaling", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
			ImGui::Text(_("Scaling font size (%d) with 'Ctrl' + mouse wheel"), static_cast<int>(_imgui_context->Style.FontSizeBase * _imgui_context->Style.FontScaleMain));
			ImGui::End();
			ImGui::PopStyleVar();
		}

		const std::pair<std::string, void(runtime:: *)()> overlay_callbacks[] = {
			{ _("Home###home"), &runtime::draw_gui_home },
#if RESHADE_ADDON
			{ _("Add-ons###addons"), &runtime::draw_gui_addons },
#endif
			{ _("Settings###settings"), &runtime::draw_gui_settings },
			{ _("Statistics###statistics"), &runtime::draw_gui_statistics },
			{ _("Log###log"), &runtime::draw_gui_log },
			{ _("About###about"), &runtime::draw_gui_about }
		};

		const ImGuiID root_space_id = ImGui::GetID("ViewportDockspace");

		// Set up default dock layout if this was not done yet
		const bool init_window_layout = !ImGui::DockBuilderGetNode(root_space_id);
		if (init_window_layout)
		{
			// Add the root node
			ImGui::DockBuilderAddNode(root_space_id, ImGuiDockNodeFlags_DockSpace);
			ImGui::DockBuilderSetNodeSize(root_space_id, viewport->Size);

			// Split root node into two spaces
			ImGuiID main_space_id = 0;
			ImGuiID right_space_id = 0;
			ImGui::DockBuilderSplitNode(root_space_id, ImGuiDir_Left, 0.35f, &main_space_id, &right_space_id);

			// Attach most windows to the main dock space
			for (const std::pair<std::string, void(runtime:: *)()> &widget : overlay_callbacks)
				ImGui::DockBuilderDockWindow(widget.first.c_str(), main_space_id);

#if RESHADE_ADDON
			for (const addon_info &info : addon_loaded_info)
			{
				for (const addon_info::overlay_callback &widget : info.overlay_callbacks)
				{
					if (widget.title == "OSD")
						continue;

					ImGui::DockBuilderDockWindow(widget.title.c_str(), main_space_id);
				}
			}
#endif

			// Attach editor window to the remaining dock space
			ImGui::DockBuilderDockWindow("###editor", right_space_id);

			// Commit the layout
			ImGui::DockBuilderFinish(root_space_id);
		}

		ImGui::SetNextWindowPos(viewport->Pos + viewport_offset);
		ImGui::SetNextWindowSize(viewport->Size - viewport_offset);
		ImGui::SetNextWindowViewport(viewport->ID);
		ImGui::Begin("Viewport", nullptr,
			ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoNav |
			ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoDocking | // This is the background viewport, the docking space is a child of it
			ImGuiWindowFlags_NoFocusOnAppearing |
			ImGuiWindowFlags_NoBringToFrontOnFocus |
			ImGuiWindowFlags_NoBackground);
		// 界面背景图：需要时重载/加载，并在 Viewport 底层铺满绘制
		if (s_bg_reload_needed)
		{
			s_bg_reload_needed = false;
			if (s_bg_srv != 0) { _device->destroy_resource_view(s_bg_srv); s_bg_srv = {}; }
			if (s_bg_tex != 0) { _device->destroy_resource(s_bg_tex); s_bg_tex = {}; }
			s_bg_image_load_failed = false;
		}
		if (!s_bg_image_path.empty() && s_bg_srv.handle == 0 && !s_bg_image_load_failed)
		{
			if (!load_background_texture(_device, _graphics_queue))
				s_bg_image_load_failed = true;
		}
		ImGui::DockSpace(root_space_id, ImVec2(0, 0), ImGuiDockNodeFlags_PassthruCentralNode);
		ImGui::End();

		// Ensure there is always a window that has navigation focus when keyboard or gamepad navigation is used (choose the first overlay window created next)
		if (_imgui_context->NavInputSource > ImGuiInputSource_Mouse && _imgui_context->NavWindowingTarget == nullptr && !ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow))
			ImGui::SetNextWindowFocus();

		for (const std::pair<std::string, void(runtime:: *)()> &widget : overlay_callbacks)
		{
			if (ImGui::Begin(widget.first.c_str(), nullptr, ImGuiWindowFlags_NoFocusOnAppearing)) // No focus so that window state is preserved between opening/closing the GUI
			{
				draw_background_image_in_window();
				(this->*widget.second)();
			}
			ImGui::End();
		}

		if (!_editors.empty())
		{
			if (ImGui::Begin(_("Edit###editor"), nullptr, ImGuiWindowFlags_NoFocusOnAppearing) &&
				ImGui::BeginTabBar("editor_tabs"))
			{
				draw_background_image_in_window();
				for (auto it = _editors.begin(); it != _editors.end();)
				{
					std::string title = it->entry_point_name.empty() ? it->file_path.filename().u8string() : it->entry_point_name;
					title += " ###editor" + std::to_string(std::distance(_editors.begin(), it));

					bool is_open = true;
					ImGuiTabItemFlags flags = ImGuiTabItemFlags_None;
					if (it->editor.is_modified())
						flags |= ImGuiTabItemFlags_UnsavedDocument;
					if (it->selected)
						flags |= ImGuiTabItemFlags_SetSelected;

					if (ImGui::BeginTabItem(title.c_str(), &is_open, flags))
					{
						draw_code_editor(*it);
						ImGui::EndTabItem();
					}

					it->selected = false;

					if (!is_open)
						it = _editors.erase(it);
					else
						++it;
				}

				ImGui::EndTabBar();
			}
			ImGui::End();
		}
	}

#if RESHADE_ADDON == 1
	if (addon_enabled)
#endif
#if RESHADE_ADDON
	{
		for (const addon_info &info : addon_loaded_info)
		{
			for (const addon_info::overlay_callback &widget : info.overlay_callbacks)
			{
				if (widget.title == "OSD" ? show_splash_window : !_show_overlay)
					continue;

				if (ImGui::Begin(widget.title.c_str(), nullptr, ImGuiWindowFlags_NoFocusOnAppearing))
				{
					draw_background_image_in_window();
					widget.callback(this);
				}
				ImGui::End();
			}
		}

		invoke_addon_event<addon_event::reshade_overlay>(this);
	}
#endif

	if (_effects_enabled &&
		_preview_texture < _textures.size() &&
		std::any_of(_textures[_preview_texture].shared.begin(), _textures[_preview_texture].shared.end(),
		[this](const size_t effect_index) { return _effects[effect_index].rendering; }))
	{
		if (!_show_overlay)
		{
			// Create a temporary viewport window to attach image to when overlay is not open
			ImGui::SetNextWindowPos(ImVec2(0, 0));
			ImGui::SetNextWindowSize(ImVec2(imgui_io.DisplaySize.x, imgui_io.DisplaySize.y));
			ImGui::Begin("Viewport", nullptr,
				ImGuiWindowFlags_NoDecoration |
				ImGuiWindowFlags_NoNav |
				ImGuiWindowFlags_NoMove |
				ImGuiWindowFlags_NoDocking |
				ImGuiWindowFlags_NoFocusOnAppearing |
				ImGuiWindowFlags_NoBringToFrontOnFocus |
				ImGuiWindowFlags_NoBackground);
			ImGui::End();
		}

		// Scale image to fill the entire viewport by default
		ImVec2 preview_min = ImVec2(0, 0);
		ImVec2 preview_max = imgui_io.DisplaySize;

		// Positing image in the middle of the viewport when using original size
		if (_preview_size[0])
		{
			preview_min.x = (preview_max.x * 0.5f) - (_preview_size[0] * 0.5f);
			preview_max.x = (preview_max.x * 0.5f) + (_preview_size[0] * 0.5f);
		}
		if (_preview_size[1])
		{
			preview_min.y = (preview_max.y * 0.5f) - (_preview_size[1] * 0.5f);
			preview_max.y = (preview_max.y * 0.5f) + (_preview_size[1] * 0.5f);
		}

		const api::resource_view srv = _textures[_preview_texture].srv[0];
		assert(srv != 0);

		ImGui::FindWindowByName("Viewport")->DrawList->AddImage(srv.handle, preview_min, preview_max, ImVec2(0, 0), ImVec2(1, 1), _preview_size[2]);
	}

#if RESHADE_LOCALIZATION
	resources::set_current_language(prev_language);
#endif

	// === 自定义光标皮肤渲染 ===
	if (_show_overlay && (!_should_save_screenshot || !_screenshot_save_gui))
	{
		if (s_ime_active)
		{
			// IME 打开时显示系统光标，不绘制自绘光标
			s_hide_system_cursor.store(false);
		}
		else
		{
			static bool s_wnd_hooked = false;
			if (!s_wnd_hooked)
			{
				HWND game_hwnd = static_cast<HWND>(get_hwnd());
				if (game_hwnd != nullptr)
				{
					s_orig_wnd_proc = reinterpret_cast<WNDPROC>(
						SetWindowLongPtrW(game_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(cursor_wnd_proc)));
					s_wnd_hooked = true;
				}
			}

			s_hide_system_cursor.store(true);
			if (!s_wnd_hooked)
				ClipCursor(nullptr);

			if (!s_skins_loaded_global)
			{
				load_all_cursor_skins(_device, _graphics_queue);
				s_skins_loaded_global = true;
			}

			ImGuiMouseCursor cur_id = ImGui::GetMouseCursor();
			if (cur_id == ImGuiMouseCursor_None || cur_id >= ImGuiMouseCursor_COUNT)
				cur_id = ImGuiMouseCursor_Arrow;

			const cursor_skin_entry *skin = &s_cursor_skins[cur_id];
			if (!skin->loaded || skin->srv == 0)
				skin = &s_cursor_skins[ImGuiMouseCursor_Arrow];

			if (skin->srv != 0)
			{
				ImVec2 mouse = imgui_io.MousePos;
				ImGui::GetForegroundDrawList()->AddImage(
					skin->srv.handle,
					ImVec2(mouse.x - skin->hot_x, mouse.y - skin->hot_y),
					ImVec2(mouse.x - skin->hot_x + skin->w,
					mouse.y - skin->hot_y + skin->h));
			}
		}
	}
	else
	{
		s_hide_system_cursor.store(false);
	}

	// Disable keyboard shortcuts while typing into input boxes
	_ignore_shortcuts |= ImGui::IsAnyItemActive();

	// Render ImGui widgets and windows
	ImGui::Render();

	if (_primary_input_handler && _input != nullptr)
	{
		const bool block_input = _input_processing_mode != 0 && (_show_overlay || _block_input_next_frame);
		const bool block_mouse_input = block_input && (imgui_io.WantCaptureMouse || _input_processing_mode == 2);
		const bool block_keyboard_input = block_input && (imgui_io.WantCaptureKeyboard || _input_processing_mode == 2) && !s_ime_active;

		_input->block_mouse_input(block_mouse_input);
		_input->block_keyboard_input(block_keyboard_input);
		_input->block_mouse_cursor_warping(_show_overlay || _block_input_next_frame || block_mouse_input);
	}

	if (ImDrawData *const draw_data = ImGui::GetDrawData();
		draw_data != nullptr && draw_data->CmdListsCount != 0 && draw_data->TotalVtxCount != 0)
	{
		api::command_list *const cmd_list = _graphics_queue->get_immediate_command_list();

		if (_back_buffer_resolved != 0)
		{
			render_imgui_draw_data(cmd_list, draw_data, _back_buffer_targets[0]);
		}
		else
		{
			uint32_t back_buffer_index = get_current_back_buffer_index() * 2;
			const api::resource back_buffer_resource = _device->get_resource_from_view(_back_buffer_targets[back_buffer_index]);

			cmd_list->barrier(back_buffer_resource, api::resource_usage::present, api::resource_usage::render_target);
			render_imgui_draw_data(cmd_list, draw_data, _back_buffer_targets[back_buffer_index]);
			cmd_list->barrier(back_buffer_resource, api::resource_usage::render_target, api::resource_usage::present);
		}
	}

	ImGui::SetCurrentContext(backup_context);
}

void reshade::runtime::draw_gui_home()
{
	std::string tutorial_text;

	// It is not possible to follow some of the tutorial steps while performance mode is active, so skip them
	if (_performance_mode && _tutorial_index <= 3)
		_tutorial_index = 4;

	const float auto_save_button_spacing = 2.0f;
	const float button_width = 12.5f * ImGui::GetFontSize();

	if (_tutorial_index > 0)
	{
		if (_tutorial_index == 1)
		{
			tutorial_text = static_cast<std::string &&>(_(
				"This is the preset selection. All changes will be saved to the selected preset file.\n\n"
				"Click on the '+' button to add a new one.\n"
				"Use the right mouse button and click on the preset button to open a context menu with additional options."));

			ImGui::PushStyleColor(ImGuiCol_FrameBg, COLOR_RED);
			ImGui::PushStyleColor(ImGuiCol_Button, COLOR_RED);
		}

		const float button_height = ImGui::GetFrameHeight();
		const float button_spacing = _imgui_context->Style.ItemInnerSpacing.x;

		bool reload_preset = false;

		ImGui::BeginDisabled(is_loading());

		if (ImGui::ArrowButtonEx("<", ImGuiDir_Left, ImVec2(button_height, button_height), ImGuiButtonFlags_NoNavFocus))
			if (switch_to_next_preset(_current_preset_path.parent_path(), true))
				reload_preset = true;
		ImGui::SetItemTooltip(_("Previous preset"));

		ImGui::SameLine(0, button_spacing);

		if (ImGui::ArrowButtonEx(">", ImGuiDir_Right, ImVec2(button_height, button_height), ImGuiButtonFlags_NoNavFocus))
			if (switch_to_next_preset(_current_preset_path.parent_path(), false))
				reload_preset = true;
		ImGui::SetItemTooltip(_("Next preset"));

		ImGui::SameLine();

		ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));

		const auto browse_button_pos = ImGui::GetCursorScreenPos();
		const auto browse_button_width = ImGui::GetContentRegionAvail().x - (button_height + button_spacing + _imgui_context->Style.ItemSpacing.x + auto_save_button_spacing + button_width);

		// 左侧状态竖线
		{
			ImDrawList *dl = ImGui::GetWindowDrawList();
			float line_h = ImGui::GetFrameHeight();
			ImU32 line_color = _preset_is_modified ? IM_COL32(229, 133, 34, 220) : IM_COL32(64, 180, 62, 220);
			dl->AddRectFilled(
				ImVec2(browse_button_pos.x + 2, browse_button_pos.y),
				ImVec2(browse_button_pos.x + 5, browse_button_pos.y + line_h),
				line_color, 2.0f);
		}

		if (ImGui::ButtonEx((_current_preset_path.stem().u8string() + "###browse_button").c_str(), ImVec2(browse_button_width, 0), ImGuiButtonFlags_NoNavFocus))
		{
			_file_selection_path = _current_preset_path;
			ImGui::OpenPopup("##browse");
		}

		ImGui::PopStyleVar();

		if (_input != nullptr &&
			ImGui::BeginPopupContextItem())
		{
			auto preset_shortcut_it = std::find_if(_preset_shortcuts.begin(), _preset_shortcuts.end(),
				[this](const preset_shortcut &shortcut) { return shortcut.preset_path == _current_preset_path; });

			preset_shortcut shortcut;
			if (preset_shortcut_it != _preset_shortcuts.end())
				shortcut = *preset_shortcut_it;
			else
				shortcut.preset_path = _current_preset_path;

			ImGui::SetNextItemWidth(18.0f * ImGui::GetFontSize());
			if (imgui::key_input_box("##toggle_key", shortcut.key_data, *_input))
			{
				if (preset_shortcut_it != _preset_shortcuts.end())
					*preset_shortcut_it = std::move(shortcut);
				else
					_preset_shortcuts.push_back(std::move(shortcut));
			}

			ImGui::EndPopup();
		}

		ImGui::SameLine(0, button_spacing);

		if (ImGui::Button(ICON_FK_FOLDER, ImVec2(button_height, button_height)))
			utils::open_explorer(_current_preset_path);
		ImGui::SetItemTooltip(_("Open folder in explorer"));

		ImGui::SameLine();

		// Cannot save in performance mode, since there are no variables to retrieve values from then
		ImGui::BeginDisabled(_performance_mode || _is_in_preset_transition);

		const bool was_auto_save_preset = _auto_save_preset;

		if (imgui::toggle_button(
			(was_auto_save_preset ? _("Auto Save on") : _("Auto Save")) + "###auto_save",
			_auto_save_preset,
			(was_auto_save_preset ? 0.0f : auto_save_button_spacing) + button_width - (button_spacing + button_height) * (was_auto_save_preset ? 2 : 3)))
		{
			if (!was_auto_save_preset)
				save_current_preset();
			save_config();

			_preset_is_modified = false;
		}

		ImGui::SetItemTooltip(_("Save current preset automatically on every modification."));

		if (was_auto_save_preset)
		{
			ImGui::SameLine(0, button_spacing + auto_save_button_spacing);
		}
		else
		{
			ImGui::SameLine(0, button_spacing);

			ImGui::BeginDisabled(!_preset_is_modified);

			if (imgui::confirm_button(ICON_FK_UNDO, button_height, _("Do you really want to reset all effects?")))
				reload_preset = true;

			ImGui::SetItemTooltip(_("Reset all effects to those of the current preset."));

			ImGui::EndDisabled();

			ImGui::SameLine(0, button_spacing);
		}

		const auto save_and_clean_preset = _auto_save_preset || (_imgui_context->IO.KeyCtrl || _imgui_context->IO.KeyShift);

		if (ImGui::ButtonEx(ICON_FK_FLOPPY, ImVec2(button_height, button_height), ImGuiButtonFlags_NoNavFocus))
		{
			if (save_and_clean_preset)
				ini_file::load_cache(_current_preset_path).clear();
			save_current_preset();
			ini_file::flush_cache(_current_preset_path);

			_preset_is_modified = false;
		}

		ImGui::SetItemTooltip(save_and_clean_preset ?
			_("Clean up and save the current preset (removes all values for disabled effects).") : _("Save the current preset."));

		ImGui::EndDisabled();

		ImGui::SameLine(0, button_spacing);
		if (ImGui::ButtonEx(ICON_FK_PLUS, ImVec2(button_height, button_height), ImGuiButtonFlags_NoNavFocus | ImGuiButtonFlags_PressedOnClick))
		{
			_inherit_current_preset = false;
			_template_preset_path.clear();
			_file_selection_path = _current_preset_path.parent_path();
			ImGui::OpenPopup("##create");
		}

		ImGui::SetItemTooltip(_("Add a new preset."));

		ImGui::EndDisabled();

		ImGui::SetNextWindowPos(browse_button_pos + ImVec2(-_imgui_context->Style.WindowPadding.x, ImGui::GetFrameHeightWithSpacing()));
		if (imgui::file_dialog("##browse", _file_selection_path, std::max(browse_button_width, 450.0f), { L".ini", L".txt" }, { _config_path, g_reshade_base_path / L"ReShade.ini" }))
		{
			std::error_code ec;
			resolve_path(_file_selection_path, ec);

			// Check that this is actually a valid preset file
			if (ini_file::load_cache(_file_selection_path).has({}, "Techniques"))
			{
				reload_preset = true;
				_current_preset_path = _file_selection_path;
			}
			else
			{
				ini_file::clear_cache(_file_selection_path);
				ImGui::OpenPopup("##preseterror");
			}
		}

		if (ImGui::BeginPopup("##create"))
		{
			ImGui::Checkbox(_("Inherit current preset"), &_inherit_current_preset);

			if (!_inherit_current_preset)
				imgui::file_input_box(_("Template"), nullptr, _template_preset_path, _file_selection_path, { L".ini", L".txt" });

			if (ImGui::IsWindowAppearing())
				ImGui::SetKeyboardFocusHere();

			char preset_name[260] = "";
			if (ImGui::InputText(_("Preset name"), preset_name, sizeof(preset_name), ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCharFilter, &is_invalid_filename_element) && preset_name[0] != '\0')
			{
				std::filesystem::path new_preset_path = _current_preset_path.parent_path() / std::filesystem::u8path(preset_name);
				if (new_preset_path.extension() != L".ini" && new_preset_path.extension() != L".txt")
					new_preset_path += L".ini";

				std::error_code ec;
				resolve_path(new_preset_path, ec);

				if (const std::filesystem::file_type file_type = std::filesystem::status(new_preset_path, ec).type();
					file_type != std::filesystem::file_type::directory)
				{
					reload_preset =
						file_type == std::filesystem::file_type::not_found ||
						ini_file::load_cache(new_preset_path).has({}, "Techniques");

					if (file_type == std::filesystem::file_type::not_found)
					{
						if (_inherit_current_preset)
						{
							_current_preset_path = new_preset_path;
							save_current_preset();
						}
						else if (!_template_preset_path.empty() && !std::filesystem::copy_file(_template_preset_path, new_preset_path, std::filesystem::copy_options::overwrite_existing, ec))
						{
							log::message(log::level::error, "Failed to copy preset template '%s' to '%s' with error code %d!", _template_preset_path.u8string().c_str(), new_preset_path.u8string().c_str(), ec.value());
						}
					}
				}

				if (reload_preset)
				{
					ImGui::CloseCurrentPopup();
					_current_preset_path = new_preset_path;
				}
				else
				{
					ImGui::SetKeyboardFocusHere(-1);
				}
			}

			ImGui::EndPopup();
		}

		if (ImGui::BeginPopup("##preseterror"))
		{
			ImGui::TextColored(COLOR_RED, _("The selected file is not a valid preset!"));
			ImGui::EndPopup();
		}

		if (reload_preset)
		{
			save_config();
			load_current_preset();

			if (_preset_is_incomplete)
				ImGui::OpenPopup("##presetincomplete");

			_show_splash = true;
			_preset_is_modified = false;
			_last_preset_switching_time = _last_present_time;
			_is_in_preset_transition = true;

#if RESHADE_ADDON
			if (!is_loading()) // Will be called by 'update_effects' when 'load_current_preset' forced a reload
				invoke_addon_event<addon_event::reshade_set_current_preset_path>(this, _current_preset_path.u8string().c_str());
#endif
		}

		if (ImGui::BeginPopup("##presetincomplete"))
		{
			ImGui::TextColored(COLOR_RED, _("The selected preset uses unknown effects. Please install all required effect files!"));
			ImGui::EndPopup();
		}

		if (_tutorial_index == 1)
			ImGui::PopStyleColor(2);
	}
	else
	{
		tutorial_text = static_cast<std::string &&>(_(
			"Welcome! Since this is the first time you start ReShade, we'll go through a quick tutorial covering the most important features.\n\n"
			"If you have difficulties reading this text, press the 'Ctrl' key and adjust the font size with your mouse wheel. "
			"The window size is variable as well, just grab the right edge and move it around.\n\n"
			"You can also use the keyboard for navigation in case mouse input does not work. Use the arrow keys to navigate, space bar to confirm an action or enter a control and the 'Esc' key to leave a control. "
			"Press 'Ctrl + Tab' to switch between tabs and windows (use this to focus this page in case the other navigation keys do not work at first).\n\n"
			"Click on the 'Continue' button to continue the tutorial."));
	}

	if (_tutorial_index > 1)
	{
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();
	}

	if (_reload_remaining_effects != std::numeric_limits<size_t>::max())
	{
		const float progress = _effects.size() > 0
			? std::clamp(static_cast<float>(_effects.size() - _reload_remaining_effects) / static_cast<float>(_effects.size()), 0.0f, 1.0f)
			: 0.0f;
		const float jt_elapsed_b = s_reload_timing_active
			? std::chrono::duration_cast<std::chrono::duration<float>>(std::chrono::steady_clock::now() - s_reload_start_time).count()
			: 0.0f;
		const std::string jt_detail_b = zm_build_load_detail(_effects.size(), _reload_remaining_effects.load(), jt_elapsed_b);
		if (!load_logo_texture(_device, _graphics_queue))
		{
			imgui::spinner(progress, 16.0f * ImGui::GetFontSize() / 13, 10.0f * ImGui::GetFontSize() / 13);
			ImGui::TextUnformatted(jt_detail_b.c_str());
		}
		else
		{
			draw_loading_logo(progress, true, jt_detail_b.c_str());
		}
		return;
	}

	if (_tutorial_index > 1)
	{
		static bool s_group_mode_init = false;
		if (!s_group_mode_init)
		{
			s_group_mode = _effects_group_expand_mode_cache;
			apply_group_mode();
			s_group_mode_init = true;
		}
		ImVec2 search_pos = ImGui::GetCursorScreenPos();
		float search_height = ImGui::GetFrameHeight();
		bool filter_changed = false;

		bool has_filter = _effect_filter[0] != '\0';
		float clear_btn_size = ImGui::GetFrameHeight();
		float clear_btn_total = has_filter ? (clear_btn_size + _imgui_context->Style.ItemSpacing.x) : 0.0f;
		float search_width = ImGui::GetContentRegionAvail().x - ((_variable_editor_tabs ? 1 : 2) * (_imgui_context->Style.ItemSpacing.x + 2.0f + button_width)) - clear_btn_total;

		std::string search_label;
		if (has_filter)
			search_label = std::string(ICON_FK_SEARCH "  ") + _effect_filter;
		else
			search_label = ICON_FK_SEARCH "  搜索";

		ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
		ImVec4 win_bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
		float luminance = win_bg.x * 0.299f + win_bg.y * 0.587f + win_bg.z * 0.114f;
		ImU32 search_bg, search_hover, search_active;
		if (luminance > 0.5f)
		{
			search_bg = IM_COL32(0, 0, 0, 12);
			search_hover = IM_COL32(0, 0, 0, 20);
			search_active = IM_COL32(0, 0, 0, 30);
		}
		else
		{
			search_bg = IM_COL32(255, 255, 255, 10);
			search_hover = IM_COL32(255, 255, 255, 20);
			search_active = IM_COL32(255, 255, 255, 30);
		}
		ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(search_bg));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(search_hover));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(search_active));

		if (ImGui::ButtonEx(search_label.c_str(), ImVec2(search_width, 0), ImGuiButtonFlags_NoNavFocus))
		{
			if (!s_ime_active)
			{
				HWND game_hwnd = static_cast<HWND>(get_hwnd());
				POINT pt = { (LONG)search_pos.x, (LONG)search_pos.y };
				ClientToScreen(game_hwnd, &pt);

				std::wstring font_path = !_font_path.empty() ? _font_path.wstring()
					: (!_default_font_path.empty() ? _default_font_path.wstring() : L"");

				open_ime_input_dialog(_effect_filter,
					pt.x, pt.y,
					(int)search_width, (int)search_height,
					font_path.empty() ? nullptr : font_path.c_str(),
					(int)(_font_size * _imgui_context->Style.FontScaleMain),
					ime_opaque_bg_from_u32(search_bg),
					ime_text_color_from_style());
			}
		}

		ImGui::PopStyleVar();
		ImGui::PopStyleColor(3);

		if (has_filter)
		{
			ImGui::SameLine(0, _imgui_context->Style.ItemSpacing.x);

			ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(search_bg));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(luminance > 0.5f ? IM_COL32(240, 100, 100, 60) : IM_COL32(240, 100, 100, 80)));
			ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(luminance > 0.5f ? IM_COL32(240, 100, 100, 100) : IM_COL32(240, 100, 100, 120)));
			if (ImGui::ButtonEx("×", ImVec2(clear_btn_size, clear_btn_size), ImGuiButtonFlags_NoNavFocus))
			{
				_effect_filter[0] = '\0';
				filter_changed = true;
			}
			ImGui::PopStyleColor(3);
		}

		if (s_ime_filter_pending)
		{
			s_ime_filter_pending = false;
			// 防御性检查：确保不是组标签编辑模式的残留
			if (!s_ime_is_group_edit)
			{
				std::lock_guard<std::mutex> lock(s_ime_mutex);
				strncpy_s(_effect_filter, sizeof(_effect_filter),
						  s_ime_result.c_str(), _TRUNCATE);
				filter_changed = true;
			}
		}

		if (filter_changed && _effect_filter[0] == '\0' && s_ime_active && !s_ime_is_group_edit)
		{
			s_ime_clear_pending = true;
		}

		if (filter_changed)
		{
			_effects_expanded_state = 3;

			// 将过滤串按空白拆分为多个关键词：空格分隔为 AND，前缀 '!' 表示排除
			std::vector<std::string_view> filter_terms_positive;
			std::vector<std::string_view> filter_terms_negative;
			{
				std::string_view rest(_effect_filter);
				while (!rest.empty())
				{
					const size_t sp = rest.find_first_of(" \t");
					std::string_view token = rest.substr(0, sp);
					if (!token.empty())
					{
						if (token.front() == '!')
						{
							token.remove_prefix(1);
							if (!token.empty())
								filter_terms_negative.push_back(token);
						}
						else
						{
							filter_terms_positive.push_back(token);
						}
					}
					if (sp == std::string_view::npos)
						break;
					rest.remove_prefix(sp + 1);
				}
			}
			const bool filter_active = !filter_terms_positive.empty() || !filter_terms_negative.empty();

			// 预生成各语言的本地化标签名(ui_label_xx)，避免在技巧循环中重复拼接字符串
			std::vector<std::string> ui_label_keys;
			#if RESHADE_LOCALIZATION
			if (filter_active)
			{
				for (const std::string &lang : resources::get_languages())
				{
					if (!lang.empty())
						ui_label_keys.push_back("ui_label_" + lang);
				}
			}
			#endif

			// 判断单个关键词是否命中某技巧（原始标签 / 各语言本地化标签 / 效果文件名）
			const auto technique_matches_term = [this, &ui_label_keys](const technique &tech, const std::string_view label, const std::string_view term) -> bool
			{
				if (string_contains(label, term))
					return true;
				for (const std::string &key : ui_label_keys)
				{
					if (string_contains(tech.annotation_as_string(key), term))
						return true;
				}
				return string_contains(_effects[tech.effect_index].source_file.filename().u8string(), term);
			};

			std::vector<std::string> filter_excluded;
			for (technique &tech : _techniques)
			{
				std::string_view label = tech.annotation_as_string("ui_label");
				if (label.empty())
					label = tech.name;

				bool filter_matched = !filter_active;
				if (filter_active)
				{
					// 所有正向关键词都需命中
					filter_matched = true;
					for (const std::string_view term : filter_terms_positive)
					{
						if (!technique_matches_term(tech, label, term))
						{
							filter_matched = false;
							break;
						}
					}
					// 任一排除关键词命中则过滤掉
					if (filter_matched)
					{
						for (const std::string_view term : filter_terms_negative)
						{
							if (technique_matches_term(tech, label, term))
							{
								filter_matched = false;
								break;
							}
						}
					}
				}

				if (filter_active && !filter_matched)
					filter_excluded.push_back(tech.name);
			}
			s_filter_excluded_techs = std::move(filter_excluded);
		}

		ImGui::SameLine();

		ImGui::BeginDisabled(_is_in_preset_transition);

		if (ImGui::Button(_("Active to top"), ImVec2(auto_save_button_spacing + button_width, 0)))
		{
			std::vector<size_t> technique_indices = _technique_sorting;

			for (auto it = technique_indices.begin(), target_it = it; it != technique_indices.end(); ++it)
			{
				const technique &tech = _techniques[*it];

				if (tech.enabled || tech.toggle_key_data[0] != 0)
				{
					target_it = std::rotate(target_it, it, std::next(it));
				}
			}

			reorder_techniques(std::move(technique_indices));

			if (_auto_save_preset)
				save_current_preset();
			else
				_preset_is_modified = true;
		}

		ImGui::EndDisabled();

		if (!_variable_editor_tabs)
		{
			ImGui::SameLine();

			if (ImGui::Button((_effects_expanded_state & 2) ? _("Collapse all") : _("Expand all"), ImVec2(auto_save_button_spacing + button_width, 0)))
			{
				_effects_group_expand_mode = 2;
				_effects_expanded_state = (~_effects_expanded_state & 2) | 1;
				save_config();
			}
		}

		ImGui::Spacing();

		if (_effects_grouping_enabled)
		{
			float btn_w = (ImGui::GetContentRegionAvail().x - 3 * _imgui_context->Style.ItemSpacing.x) / 4.0f;

			if (ImGui::ButtonEx("取消分组", ImVec2(btn_w, 0), ImGuiButtonFlags_NoNavFocus))
			{
				_effects_grouping_enabled = false;
				save_config();
			}

			ImGui::SameLine();

			const char *btn_label = (s_group_mode == 1) ? "当前:展开启用组" :
				(s_group_mode == 2) ? "当前:折叠所有组" : "当前:展开所有组";

			if (ImGui::ButtonEx(btn_label, ImVec2(btn_w, 0), ImGuiButtonFlags_NoNavFocus))
			{
				s_group_mode++;
				if (s_group_mode > 2) s_group_mode = 0;
				apply_group_mode();
				_effects_group_expand_mode_cache = s_group_mode;
				save_config();
			}

			ImGui::SameLine();

			if (ImGui::ButtonEx(s_show_hidden ? "取消显示隐藏" : "显示隐藏", ImVec2(btn_w, 0), ImGuiButtonFlags_NoNavFocus))
			{
				s_show_hidden = !s_show_hidden;
				save_config();
			}

			ImGui::SameLine();

			if (ImGui::ButtonEx(s_show_enabled_only ? "取消显示启用" : "仅显示启用", ImVec2(btn_w, 0), ImGuiButtonFlags_NoNavFocus))
			{
				s_show_enabled_only = !s_show_enabled_only;
				apply_group_mode();
				if (!s_show_enabled_only)
				{
					apply_group_mode();
				}
				save_config();
			}
		}
		else
		{
			float btn_w = (ImGui::GetContentRegionAvail().x - 2 * _imgui_context->Style.ItemSpacing.x) / 3.0f;

			if (ImGui::ButtonEx("启用分组", ImVec2(btn_w, 0), ImGuiButtonFlags_NoNavFocus))
			{
				_effects_grouping_enabled = true;
				save_config();
			}

			ImGui::SameLine();

			if (ImGui::ButtonEx(s_show_hidden ? "取消显示隐藏" : "显示隐藏", ImVec2(btn_w, 0), ImGuiButtonFlags_NoNavFocus))
			{
				s_show_hidden = !s_show_hidden;
				save_config();
			}

			ImGui::SameLine();

			if (ImGui::ButtonEx(s_show_enabled_only ? "取消显示启用" : "仅显示启用", ImVec2(btn_w, 0), ImGuiButtonFlags_NoNavFocus))
			{
				s_show_enabled_only = !s_show_enabled_only;
				save_config();
			}
		}

		// 着色器启用数量统计 + 加载耗时
		{
			size_t enabled_count = 0;
			size_t total_count = 0;
			for (const technique &t : _techniques)
			{
				if (t.hidden)
					continue;
				total_count++;
				if (t.enabled)
					enabled_count++;
			}
			ImGui::Text("已启用 %zu / %zu", enabled_count, total_count);

			ImGui::SameLine();
			ImGui::Text("|  加载耗时 %.2fs", s_last_load_duration);
		}

		if (s_ime_active && !s_ime_is_group_edit) // 组标签编辑时保持其对话框位置，不被搜索框覆盖
		{
			HWND game_hwnd = static_cast<HWND>(get_hwnd());
			POINT pt = { (LONG)search_pos.x, (LONG)search_pos.y };
			ClientToScreen(game_hwnd, &pt);

			s_ime_edit_width = (int)search_width;
			s_ime_edit_height = (int)search_height;
			s_ime_target_x.store(pt.x);
			s_ime_target_y.store(pt.y);
			s_ime_pos_update.store(true);
		}

		if (_tutorial_index == 2)
		{
			tutorial_text = static_cast<std::string &&>(_(
				"This is the list of effects. It contains all effects exposed by effect files (.fx) found in the effect search paths specified in the settings.\n\n"
				"Enter text in the \"Search\" box at the top to filter it and search for specific effects.\n\n"
				"Click on an effect to enable or disable it or drag it to a new location in the list to change the order in which the effects are applied (from top to bottom).\n"
				"Use the right mouse button and click on an item to open a context menu with additional options."));

			ImGui::PushStyleColor(ImGuiCol_Border, COLOR_RED);
		}

		ImGui::Spacing();

		if (!_last_reload_successful)
		{
			ImGui::PushTextWrapPos();
			ImGui::PushStyleColor(ImGuiCol_Text, COLOR_RED);
			ImGui::TextUnformatted(_("There were errors loading some effects."));
			ImGui::TextUnformatted(_("Hover the cursor over any red entries below to see the related error messages and/or check the log for more details if there are none."));
			ImGui::PopStyleColor();
			ImGui::PopTextWrapPos();
			ImGui::Spacing();
		}

		if (!_effects_enabled)
		{
			ImGui::Text(_("Effects are disabled. Press '%s' to enable them again."), input::key_name(_effects_key_data).c_str());
			ImGui::Spacing();
		}

		float bottom_height = _variable_editor_height;
		bottom_height = std::max(bottom_height, 20.0f);
		bottom_height = ImGui::GetFrameHeightWithSpacing() + _imgui_context->Style.ItemSpacing.y + (
			_performance_mode ? 0 : (17 /* splitter */ + (bottom_height + (_tutorial_index == 3 ? 175 : 0))));
		bottom_height = std::min(bottom_height, ImGui::GetContentRegionAvail().y - 20.0f);

		if (ImGui::BeginChild("##techniques", ImVec2(0, -bottom_height), ImGuiChildFlags_Borders))
		{
			_gather_gpu_statistics = true;
			if (_effect_load_skipping && _show_force_load_effects_button)
			{
				const size_t skipped_effects = std::count_if(_effects.cbegin(), _effects.cend(),
					[](const effect &effect) { return effect.skipped; });

				if (skipped_effects > 0)
				{
					char label[64] = "";
					ImFormatString(label, IM_ARRAYSIZE(label), _("Force load all effects (%zu remaining)") + "###force_reload_button", skipped_effects);

					if (ImGui::ButtonEx(label, ImVec2(ImGui::GetContentRegionAvail().x, 0)))
					{
						reload_effects(true);

						ImGui::EndChild();
						return;
					}
				}
			}

			draw_technique_editor();
		}
		ImGui::EndChild();

		if (_tutorial_index == 2)
			ImGui::PopStyleColor();
	}

	if (_tutorial_index > 2 && !_performance_mode)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
		ImGui::ButtonEx("##splitter", ImVec2(ImGui::GetContentRegionAvail().x, 5));
		ImGui::PopStyleVar();

		if (ImGui::IsItemHovered())
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
		if (ImGui::IsItemActive())
		{
			ImVec2 move_delta = _imgui_context->IO.MouseDelta;
			move_delta += ImGui::GetKeyMagnitude2d(ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight, ImGuiKey_GamepadLStickUp, ImGuiKey_GamepadLStickDown) * _imgui_context->IO.DeltaTime * 500.0f;

			_variable_editor_height = std::max(_variable_editor_height - move_delta.y, 0.0f);
			save_config();
		}

		if (_tutorial_index == 3)
		{
			tutorial_text = static_cast<std::string &&>(_(
				"This is the list of variables. It contains all tweakable options the active effects expose. Values here apply in real-time.\n\n"
				"Press 'Ctrl' and click on a widget to manually edit the value (can also hold 'Ctrl' while adjusting the value in a widget to have it ignore any minimum or maximum values).\n"
				"Use the right mouse button and click on an item to open a context menu with additional options.\n\n"
				"Once you have finished tweaking your preset, be sure to enable the 'Performance Mode' check box. "
				"This will reload all effects into a more optimal representation that can give a performance boost, but disables variable tweaking and this list."));

			ImGui::PushStyleColor(ImGuiCol_Border, COLOR_RED);
		}

		const float bottom_height = ImGui::GetFrameHeightWithSpacing() + _imgui_context->Style.ItemSpacing.y + (_tutorial_index == 3 ? 175 : 0);

		if (ImGui::BeginChild("##variables", ImVec2(0, -bottom_height), ImGuiChildFlags_Borders))
			draw_variable_editor();
		ImGui::EndChild();

		if (_tutorial_index == 3)
			ImGui::PopStyleColor();
	}

	if (_tutorial_index > 3)
	{
		ImGui::Spacing();

		if (ImGui::Button(ICON_FK_REFRESH " " + _("Reload"), ImVec2(-(auto_save_button_spacing + button_width), 0)))
		{
			load_config(); // Reload configuration too

			if (!_no_effect_cache && (_imgui_context->IO.KeyCtrl || _imgui_context->IO.KeyShift))
				clear_effect_cache();

			reload_effects();
		}

		ImGui::SetItemTooltip(_("Reload all effects (can hold 'Ctrl' while clicking to clear the effect cache before loading)."));

		ImGui::SameLine();

		if (ImGui::Checkbox(_("Performance Mode"), &_performance_mode))
		{
			save_config();
			reload_effects(); // Reload effects after switching
		}

		ImGui::SetItemTooltip(_("Reload all effects into a more optimal representation that can give a performance boost, but disables variable tweaking."));
	}
	else
	{
		const float max_frame_width = ImGui::GetContentRegionAvail().x;
		const float max_frame_height = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeight() - _imgui_context->Style.ItemSpacing.y;
		const float required_frame_height =
			ImGui::CalcTextSize(tutorial_text.data(), tutorial_text.data() + tutorial_text.size(), false, max_frame_width - _imgui_context->Style.FramePadding.x * 2).y +
			_imgui_context->Style.FramePadding.y * 2;

		if (ImGui::BeginChild("##tutorial", ImVec2(max_frame_width, std::min(max_frame_height, required_frame_height)), ImGuiChildFlags_FrameStyle))
		{
			ImGui::PushTextWrapPos();
			ImGui::TextUnformatted(tutorial_text.data(), tutorial_text.data() + tutorial_text.size());
			ImGui::PopTextWrapPos();
		}
		ImGui::EndChild();

		if (_tutorial_index == 0)
		{
			if (ImGui::Button(_("Continue") + "###tutorial_button", ImVec2(max_frame_width * 0.66666666f, 0)))
			{
				_tutorial_index++;

				save_config();
			}

			ImGui::SameLine();

			if (ImGui::Button(_("Skip Tutorial"), ImVec2(max_frame_width * 0.33333333f - _imgui_context->Style.ItemSpacing.x, 0)))
			{
				_tutorial_index = 4;

				save_config();
			}
		}
		else
		{
			if (ImGui::Button((_tutorial_index == 3 ? _("Finish") : _("Continue")) + "###tutorial_button", ImVec2(max_frame_width, 0)))
			{
				_tutorial_index++;

				if (_tutorial_index == 4)
					save_config();
			}
		}
	}
}

// === 配置文件位置（游戏 exe 目录下的 ReShadePath.ini 引导文件） ===

// 引导文件路径统一由 'get_config_guide_path' 产出（定义在 dll_main.cpp），读取与写入共用同一函数，
// 避免两处各自拼路径导致「设置看起来保存了、重启后不生效」的错位故障。

/// 目标目录是否可写：在目标目录创建一个临时文件再删除。
/// 只有游戏目录被安装到受保护位置（如 Program Files）时才会失败，此时写入会回退到 DLL 目录。
static bool is_directory_writable(const std::filesystem::path &dir)
{
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);

	const std::filesystem::path probe = dir / (L".reshade_write_probe_" + std::to_wstring(GetCurrentProcessId()));
	const HANDLE handle = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
		return false;

	CloseHandle(handle);
	std::filesystem::remove(probe, ec);
	return true;
}

/// 以显式 UTF-8（无 BOM）字节写入引导文件，用于库写入回读失败时的兜底。
/// 先写同目录临时文件再原子替换，避免异常中断留下半截文件。
static bool write_guide_bytes(const std::filesystem::path &guide_path, int mode, const std::filesystem::path &base_path)
{
	const std::string data = "[General]\r\nConfigMode=" + std::to_string(mode) + "\r\nBasePath=" +
		(base_path.empty() ? std::string() : base_path.u8string()) + "\r\n";

	std::filesystem::path temp_path = guide_path;
	temp_path += L".tmp";

	{
		const HANDLE handle = CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (handle == INVALID_HANDLE_VALUE)
			return false;

		DWORD written = 0;
		const bool ok = WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) != FALSE && written == data.size();
		FlushFileBuffers(handle);
		CloseHandle(handle);

		if (!ok)
		{
			std::error_code remove_ec;
			std::filesystem::remove(temp_path, remove_ec);
			return false;
		}
	}

	if (!MoveFileExW(temp_path.c_str(), guide_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		std::error_code remove_ec;
		std::filesystem::remove(temp_path, remove_ec);
		return false;
	}

	return true;
}

// 最近一次写入是否回退到了 DLL 目录（游戏目录不可写时），供设置页提示实际生效位置
static bool s_config_guide_fallback = false;

/// 将配置模式与自定义路径写回引导文件，并在写完后回读确认。
/// 文件只保留 'ConfigMode' 与 'BasePath' 两个键，不写任何注释行：'ini_file::save' 会整体重写文件并丢弃注释，
/// 因此模式语义的说明由设置页控件文案、tooltip 与启动日志承担，不再依赖文件内文字。
/// 写入后立刻用独立实例回读：一旦写入失败，就在当次会话以 error 日志暴露，而不是留到下次启动变成无声的不加载。
static bool save_config_guide_file(int mode, const std::filesystem::path &base_path)
{
	// 必须与读取同源：任何一处改用 base path 或 _config_path 的父目录，都会在模式 0 阶段被掩盖
	const std::filesystem::path guide_path = get_config_guide_path();

	// 游戏目录不可写（受保护安装位置）时回退到 DLL 目录，保证设置至少存得下来
	const bool guide_writable = is_directory_writable(guide_path.parent_path());
	const std::filesystem::path write_path = guide_writable ? guide_path : (g_reshade_dll_path.parent_path() / L"ReShadePath.ini");
	s_config_guide_fallback = !guide_writable;

	{
		// 'set' 会把文件标记为已修改，'save' 随后整体重写
		reshade::ini_file guide(write_path);
		guide.set("General", "ConfigMode", mode);
		// BasePath 为空时写入空字符串而非省略该键，保证文件结构稳定、便于人工排查
		guide.set("General", "BasePath", base_path.empty() ? std::string() : base_path.u8string());
		guide.save();
	}

	int check_mode = -1;
	const reshade::ini_file verify(write_path);
	if (verify.get("General", "ConfigMode", check_mode) && check_mode == mode)
		return true;

	if (!write_guide_bytes(write_path, mode, base_path))
	{
		reshade::log::message(reshade::log::level::error,
			"Failed to write configuration guide file '%s'!", write_path.u8string().c_str());
		return false;
	}

	return true;
}

static int  s_config_mode = -1;                        // -1 = 尚未从引导文件读取
static std::filesystem::path s_config_base_path;       // 模式 2 的自定义路径
static bool s_config_guide_missing = true;             // 引导文件当前是否存在

/// 首次进入设置页时从引导文件读取状态（仅在 s_config_mode < 0 时调用）。
static void load_config_guide_state()
{
	const std::filesystem::path guide_path = get_config_guide_path();

	std::error_code ec;
	s_config_guide_missing = !std::filesystem::exists(guide_path, ec);

	int mode = 0;
	std::string base_path;
	{
		const reshade::ini_file guide(guide_path);
		guide.get("General", "ConfigMode", mode);
		guide.get("General", "BasePath", base_path);
	}

	s_config_mode = (mode >= 0 && mode <= 2) ? mode : 0;
	s_config_base_path = base_path.empty() ? std::filesystem::path() : std::filesystem::u8path(base_path);
}


/// 计算某个模式在下一次启动时实际使用的配置根目录（返回空路径表示无法确定或目录无效）。
static std::filesystem::path resolve_config_mode_base_path(int mode, const std::filesystem::path &base_path)
{
	if (mode == 0)
		return g_target_executable_path.parent_path(); // 跟随游戏目录
	if (mode == 1)
		return g_reshade_dll_path.parent_path();       // 跟随 DLL 目录

	if (mode == 2)
	{
		if (base_path.empty())
			return {};

		// 'resolve_path' 以非常量引用就地解析，因此这里必须是可修改的局部变量
		std::error_code ec;
		std::filesystem::path custom_path = base_path;
		if (resolve_path(custom_path, ec, g_reshade_dll_path.parent_path()) && std::filesystem::is_directory(custom_path, ec))
			return custom_path;
	}

	return {};
}

/// 目标位置还没有 ReShade.ini 时，先把当前生效的配置复制过去。
/// 切换模式后首次启动时，新目录若没有配置文件，效果搜索路径会为空（加载不出任何效果），
/// 因此这里主动补一份，保证「重启后即生效」而不是要启动两次。
static void seed_config_ini_for_mode(int mode, const std::filesystem::path &base_path)
{
	const std::filesystem::path target_base = resolve_config_mode_base_path(mode, base_path);
	if (target_base.empty())
		return;

	std::error_code ec;
	const std::filesystem::path target_ini = target_base / L"ReShade.ini";
	if (std::filesystem::exists(target_ini, ec))
		return; // 已存在则绝不覆盖用户现有配置

	// 先把当前会话的配置整体落盘一次：既刷新尚未写出的改动，也能在源文件尚不存在时把它创建出来
	reshade::global_config().save();

	const std::filesystem::path source_ini = reshade::global_config().path();
	if (source_ini == target_ini || !std::filesystem::exists(source_ini, ec))
		return;

	std::filesystem::copy_file(source_ini, target_ini, std::filesystem::copy_options::skip_existing, ec);
}

void reshade::runtime::draw_gui_settings()
{
	if (ImGui::Button(ICON_FK_FOLDER " " + _("Open base folder in explorer"), ImVec2(ImGui::GetContentRegionAvail().x, 0)))
		utils::open_explorer(_config_path);

	ImGui::Spacing();

	bool modified = false;
	bool modified_custom_style = false;

	if (ImGui::CollapsingHeader(_("General"), ImGuiTreeNodeFlags_DefaultOpen))
	{
		if (_input != nullptr)
		{
			std::string input_processing_mode_items = _(
				"Pass on all input\n"
				"Block input when cursor is on overlay\n"
				"Block all input when overlay is visible\n");
			std::replace(input_processing_mode_items.begin(), input_processing_mode_items.end(), '\n', '\0');
			modified |= ImGui::Combo(_("Input processing"), reinterpret_cast<int *>(&_input_processing_mode), input_processing_mode_items.c_str());

			modified |= imgui::key_input_box(_("Overlay key"), _overlay_key_data, *_input);

			modified |= imgui::key_input_box(_("Effect toggle key"), _effects_key_data, *_input);
			modified |= imgui::key_input_box(_("Effect reload key"), _reload_key_data, *_input);

			modified |= imgui::key_input_box(_("Previous preset key"), _prev_preset_key_data, *_input);
			modified |= imgui::key_input_box(_("Next preset key"), _next_preset_key_data, *_input);

			modified |= ImGui::SliderInt(_("Preset transition duration"), reinterpret_cast<int *>(&_preset_transition_duration), 0, 10 * 1000);
			ImGui::SetItemTooltip(_(
				"Make a smooth transition when switching presets, but only for floating point values.\n"
				"Recommended for multiple presets that contain the same effects, otherwise set this to zero.\n"
				"Values are in milliseconds."));

			ImGui::Spacing();
		}

		modified |= imgui::file_input_box(_("Start-up preset"), nullptr, _startup_preset_path, _file_selection_path, { L".ini", L".txt" });
		ImGui::SetItemTooltip(_("When not empty, reset the current preset to this file during reloads."));

		ImGui::Spacing();

		modified |= imgui::path_list(_("Effect search paths"), _effect_search_paths, _file_selection_path, g_reshade_base_path);
		ImGui::SetItemTooltip(_("List of directory paths to be searched for effect files (.fx).\nPaths that end in \"\\**\" are searched recursively."));
		modified |= imgui::path_list(_("Texture search paths"), _texture_search_paths, _file_selection_path, g_reshade_base_path);
		ImGui::SetItemTooltip(_("List of directory paths to be searched for image files used as source for textures.\nPaths that end in \"\\**\" are searched recursively."));

		if (ImGui::Checkbox(_("Load only enabled effects"), &_effect_load_skipping))
		{
			modified = true;

			// Force load all effects in case some where skipped after load skipping was disabled
			reload_effects(!_effect_load_skipping);
		}

		if (ImGui::Button(_("Clear effect cache"), ImVec2(ImGui::CalcItemWidth(), 0)))
			clear_effect_cache();
		ImGui::SetItemTooltip(_("Clear effect cache located in \"%s\"."), _effect_cache_path.u8string().c_str());
	}

	if (ImGui::CollapsingHeader(_("Screenshots"), ImGuiTreeNodeFlags_DefaultOpen))
	{
		if (_input != nullptr)
		{
			modified |= imgui::key_input_box(_("Screenshot key"), _screenshot_key_data, *_input);
		}

		modified |= imgui::directory_input_box(_("Screenshot path"), _screenshot_path, _file_selection_path);

		char name[260];
		name[_screenshot_name.copy(name, sizeof(name) - 1)] = '\0';
		if (ImGui::InputText(_("Screenshot name"), name, sizeof(name), ImGuiInputTextFlags_CallbackCharFilter, &is_invalid_path_element))
		{
			modified = true;
			_screenshot_name = name;

			// Strip any leading slashes, to avoid starting at drive root, rather than the screenshot path
			_screenshot_name = trim(_screenshot_name, " \t\\");
		}

		if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
		{
			ImGui::SetTooltip(_(
				"Macros you can add that are resolved during saving:\n"
				"  %%AppName%%         Name of the application (%s)\n"
				"  %%PresetName%%      File name without extension of the current preset file (%s)\n"
				"  %%BeforeAfter%%     Term describing the moment the screenshot was taken ('Before', 'After' or 'Overlay')\n"
				"  %%Date%%            Current date in format '%s'\n"
				"  %%DateYear%%        Year component of current date\n"
				"  %%DateMonth%%       Month component of current date\n"
				"  %%DateDay%%         Day component of current date\n"
				"  %%Time%%            Current time in format '%s'\n"
				"  %%TimeHour%%        Hour component of current time\n"
				"  %%TimeMinute%%      Minute component of current time\n"
				"  %%TimeSecond%%      Second component of current time\n"
				"  %%TimeMS%%          Milliseconds fraction of current time\n"
				"  %%Count%%           Number of screenshots taken this session\n"),
				g_target_executable_path.stem().u8string().c_str(),
				_current_preset_path.stem().u8string().c_str(),
				"yyyy-MM-dd",
				"HH-mm-ss");
		}

		// HDR screenshots have no alpha channel
		if (_back_buffer_format == api::format::r16g16b16a16_float || _back_buffer_color_space == api::color_space::hdr10_pq)
		{
			int hdr_screenshot_format = _screenshot_format == 3 ? 1 : 0;
			if (ImGui::Combo(_("Screenshot format"), reinterpret_cast<int *>(&hdr_screenshot_format), "Portable Network Graphics (*.png)\0JPEG XL Lossless (*.jxl)\0"))
			{
				_screenshot_format = hdr_screenshot_format == 1 ? 3 : 1;
				modified = true;
			}
		}
		else
		{
			modified |= ImGui::Combo(_("Screenshot format"), reinterpret_cast<int *>(&_screenshot_format), "Bitmap (*.bmp)\0Portable Network Graphics (*.png)\0JPEG (*.jpeg)\0JPEG XL Lossless (*.jxl)\0");

			if (_screenshot_format == 2)
				modified |= ImGui::SliderInt(_("JPEG quality"), reinterpret_cast<int *>(&_screenshot_jpeg_quality), 1, 100, "%d", ImGuiSliderFlags_AlwaysClamp);
			else
				modified |= ImGui::Checkbox(_("Clear alpha channel"), &_screenshot_clear_alpha);
		}

		modified |= ImGui::Checkbox(_("Save current preset file"), &_screenshot_include_preset);
		modified |= ImGui::Checkbox(_("Save before and after images"), &_screenshot_save_before);
		modified |= ImGui::Checkbox(_("Save separate image with the overlay visible"), &_screenshot_save_gui);

		modified |= imgui::file_input_box(_("Screenshot sound"), "sound.wav", _screenshot_sound_path, _file_selection_path, { L".wav" });
		ImGui::SetItemTooltip(_("Audio file that is played when taking a screenshot."));

		modified |= imgui::file_input_box(_("Post-save command"), "command.bat", _screenshot_post_save_command, _file_selection_path, { L".exe", L".bat", L".cmd", L".ps1", L".py" });
		ImGui::SetItemTooltip(_(
			"Executable or script that is called after saving a screenshot.\n"
			"This can be used to perform additional processing on the image (e.g. compressing it with an image optimizer)."));

		char arguments[260];
		arguments[_screenshot_post_save_command_arguments.copy(arguments, sizeof(arguments) - 1)] = '\0';
		if (ImGui::InputText(_("Post-save command arguments"), arguments, sizeof(arguments)))
		{
			modified = true;
			_screenshot_post_save_command_arguments = arguments;
		}

		if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
		{
			const char *extension = "";
			switch (_screenshot_format)
			{
			case 0:
				extension = ".bmp";
				break;
			case 1:
				extension = ".png";
				break;
			case 2:
				extension = ".jpg";
				break;
			case 3:
				extension = ".jxl";
				break;
			}

			ImGui::SetTooltip(_(
				"Macros you can add that are resolved during command execution:\n"
				"  %%AppName%%         Name of the application (%s)\n"
				"  %%PresetName%%      File name without extension of the current preset file (%s)\n"
				"  %%BeforeAfter%%     Term describing the moment the screenshot was taken ('Before', 'After' or 'Overlay')\n"
				"  %%Date%%            Current date in format '%s'\n"
				"  %%DateYear%%        Year component of current date\n"
				"  %%DateMonth%%       Month component of current date\n"
				"  %%DateDay%%         Day component of current date\n"
				"  %%Time%%            Current time in format '%s'\n"
				"  %%TimeHour%%        Hour component of current time\n"
				"  %%TimeMinute%%      Minute component of current time\n"
				"  %%TimeSecond%%      Second component of current time\n"
				"  %%TimeMS%%          Milliseconds fraction of current time\n"
				"  %%TargetPath%%      Full path to the screenshot file (%s)\n"
				"  %%TargetDir%%       Full path to the screenshot directory (%s)\n"
				"  %%TargetFileName%%  File name of the screenshot file (%s)\n"
				"  %%TargetExt%%       File extension of the screenshot file (%s)\n"
				"  %%TargetName%%      File name without extension of the screenshot file (%s)\n"
				"  %%Count%%           Number of screenshots taken this session\n"),
				g_target_executable_path.stem().u8string().c_str(),
				_current_preset_path.stem().u8string().c_str(),
				"yyyy-MM-dd",
				"HH-mm-ss",
				(_screenshot_path / (_screenshot_name + extension)).u8string().c_str(),
				_screenshot_path.u8string().c_str(),
				(_screenshot_name + extension).c_str(),
				extension,
				_screenshot_name.c_str());
		}

		modified |= imgui::directory_input_box(_("Post-save command working directory"), _screenshot_post_save_command_working_directory, _file_selection_path);
		modified |= ImGui::Checkbox(_("Hide post-save command window"), &_screenshot_post_save_command_hide_window);
	}

	if (ImGui::CollapsingHeader(_("Overlay & Styling"), ImGuiTreeNodeFlags_DefaultOpen))
	{
#if RESHADE_LOCALIZATION
		{
			std::vector<std::string> languages = resources::get_languages();

			int lang_index = 0;
			if (const auto it = std::find(languages.begin(), languages.end(), _selected_language); it != languages.end())
				lang_index = static_cast<int>(std::distance(languages.begin(), it) + 1);

			if (ImGui::Combo(_("Language"), &lang_index,
				[](void *data, int idx) -> const char *{
					return idx == 0 ? "System Default" : (*static_cast<const std::vector<std::string> *>(data))[idx - 1].c_str();
				}, &languages, static_cast<int>(languages.size() + 1)))
			{
				modified = true;
				if (lang_index == 0)
					_selected_language.clear();
				else
					_selected_language = languages[lang_index - 1];

				// Rebuild font atlas in case language needs a special font or glyph range
				_rebuild_font_atlas = true;
			}
		}
#endif

		if (ImGui::Button(_("Restart tutorial"), ImVec2(ImGui::CalcItemWidth(), 0)))
			_tutorial_index = 0;

		modified |= ImGui::Checkbox(_("Show screenshot message"), &_show_screenshot_message);

		ImGui::BeginDisabled(_preset_transition_duration == 0);
		modified |= ImGui::Checkbox(_("Show preset transition message"), &_show_preset_transition_message);
		ImGui::EndDisabled();
		if (_preset_transition_duration == 0 && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
			ImGui::SetTooltip(_("Preset transition duration has to be non-zero for the preset transition message to show up."));

		modified |= ImGui::Checkbox("显示效果的文件名", &s_show_filename_in_list);
		ImGui::SetItemTooltip("取消勾选时，列表仅显示效果名称，文件名可通过右键菜单查看。");
		if (ImGui::Checkbox("显示效果耗时", &s_show_time_stats))
			modified = true;
		ImGui::SetItemTooltip("开启后显示每个效果的编译耗时，关闭可精简界面。");
		ImGui::Spacing();
	ImGui::TextUnformatted("界面背景图");
	ImGui::Separator();
	if (imgui::file_input_box("背景图片", nullptr, s_bg_image_path, _file_selection_path, { L".png", L".jpg", L".jpeg", L".bmp", L".tga", L".gif" }))
	{
		modified = true;
		s_bg_reload_needed = true;
	}
	ImGui::SetItemTooltip("选择图片作为 overlay 界面背景；路径留空则不使用自定义背景图。");
	if (s_bg_image_path.empty())
	{
		ImGui::TextDisabled("未选择背景图，当前使用默认外观。");
	}
	else
	{
		modified |= ImGui::Combo("自适应模式", &s_bg_image_mode, "拉伸\0适应\0填充\0平铺\0");
		ImGui::SetItemTooltip("拉伸：铺满面板（可能变形）；适应：完整显示并留边；填充：裁剪铺满；平铺：按原始尺寸重复。");
		if (s_bg_image_mode == 3)
			modified |= ImGui::SliderFloat("平铺缩放", &s_bg_tile_scale, 0.1f, 4.0f, "%.2f");
		modified |= ImGui::SliderFloat("背景不透明度", &s_bg_image_opacity, 0.0f, 1.0f, "%.2f");
		modified |= ImGui::SliderFloat("水平偏移", &s_bg_offset_x, -2000.0f, 2000.0f, "%.0f px");
		ImGui::SetItemTooltip("正值右移，负值左移。");
		modified |= ImGui::SliderFloat("垂直偏移", &s_bg_offset_y, -2000.0f, 2000.0f, "%.0f px");
		ImGui::SetItemTooltip("正值下移，负值上移。");
	}

		if (_effect_load_skipping)
			modified |= ImGui::Checkbox(_("Show \"Force load all effects\" button"), &_show_force_load_effects_button);

		modified |= ImGui::Checkbox(_("Group effect files with tabs instead of a tree"), &_variable_editor_tabs);

#pragma region Style
		if (ImGui::Combo(_("Global style"), &_style_index, "Dark\0Light\0Default\0Custom Simple\0Custom Advanced\0Solarized Dark\0Solarized Light\0Light Pink\0Nord\0Dracula\0Monokai\0Gruvbox Dark\0Tokyo Night\0Catppuccin Mocha\0"))
		{
			modified = true;
			load_custom_style();
		}

		if (_style_index == 3) // Custom Simple
		{
			ImVec4 *const colors = _imgui_context->Style.Colors;

			if (ImGui::BeginChild("##colors", ImVec2(0, 105), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_AlwaysVerticalScrollbar))
			{
				ImGui::PushItemWidth(-160);
				modified_custom_style |= ImGui::ColorEdit3("Background", &colors[ImGuiCol_WindowBg].x);
				modified_custom_style |= ImGui::ColorEdit3("ItemBackground", &colors[ImGuiCol_FrameBg].x);
				modified_custom_style |= ImGui::ColorEdit3("Text", &colors[ImGuiCol_Text].x);
				modified_custom_style |= ImGui::ColorEdit3("ActiveItem", &colors[ImGuiCol_ButtonActive].x);
				ImGui::PopItemWidth();
			}
			ImGui::EndChild();

			// Change all colors using the above as base
			if (modified_custom_style)
			{
				colors[ImGuiCol_PopupBg] = colors[ImGuiCol_WindowBg]; colors[ImGuiCol_PopupBg].w = 0.92f;

				colors[ImGuiCol_ChildBg] = colors[ImGuiCol_FrameBg]; colors[ImGuiCol_ChildBg].w = 0.00f;
				colors[ImGuiCol_MenuBarBg] = colors[ImGuiCol_FrameBg]; colors[ImGuiCol_MenuBarBg].w = 0.57f;
				colors[ImGuiCol_ScrollbarBg] = colors[ImGuiCol_FrameBg]; colors[ImGuiCol_ScrollbarBg].w = 1.00f;

				colors[ImGuiCol_TextDisabled] = colors[ImGuiCol_Text]; colors[ImGuiCol_TextDisabled].w = 0.58f;
				colors[ImGuiCol_Border] = colors[ImGuiCol_Text]; colors[ImGuiCol_Border].w = 0.30f;
				colors[ImGuiCol_Separator] = colors[ImGuiCol_Text]; colors[ImGuiCol_Separator].w = 0.32f;
				colors[ImGuiCol_SeparatorHovered] = colors[ImGuiCol_Text]; colors[ImGuiCol_SeparatorHovered].w = 0.78f;
				colors[ImGuiCol_SeparatorActive] = colors[ImGuiCol_Text]; colors[ImGuiCol_SeparatorActive].w = 1.00f;
				colors[ImGuiCol_PlotLines] = colors[ImGuiCol_Text]; colors[ImGuiCol_PlotLines].w = 0.63f;
				colors[ImGuiCol_PlotHistogram] = colors[ImGuiCol_Text]; colors[ImGuiCol_PlotHistogram].w = 0.63f;

				colors[ImGuiCol_FrameBgHovered] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_FrameBgHovered].w = 0.68f;
				colors[ImGuiCol_FrameBgActive] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_FrameBgActive].w = 1.00f;
				colors[ImGuiCol_TitleBg] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_TitleBg].w = 0.45f;
				colors[ImGuiCol_TitleBgCollapsed] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_TitleBgCollapsed].w = 0.35f;
				colors[ImGuiCol_TitleBgActive] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_TitleBgActive].w = 0.58f;
				colors[ImGuiCol_ScrollbarGrab] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_ScrollbarGrab].w = 0.31f;
				colors[ImGuiCol_ScrollbarGrabHovered] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_ScrollbarGrabHovered].w = 0.78f;
				colors[ImGuiCol_ScrollbarGrabActive] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_ScrollbarGrabActive].w = 1.00f;
				colors[ImGuiCol_CheckMark] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_CheckMark].w = 0.80f;
				colors[ImGuiCol_SliderGrab] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_SliderGrab].w = 0.24f;
				colors[ImGuiCol_SliderGrabActive] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_SliderGrabActive].w = 1.00f;
				colors[ImGuiCol_Button] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_Button].w = 0.44f;
				colors[ImGuiCol_ButtonHovered] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_ButtonHovered].w = 0.86f;
				colors[ImGuiCol_Header] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_Header].w = 0.76f;
				colors[ImGuiCol_HeaderHovered] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_HeaderHovered].w = 0.86f;
				colors[ImGuiCol_HeaderActive] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_HeaderActive].w = 1.00f;
				colors[ImGuiCol_ResizeGrip] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_ResizeGrip].w = 0.20f;
				colors[ImGuiCol_ResizeGripHovered] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_ResizeGripHovered].w = 0.78f;
				colors[ImGuiCol_ResizeGripActive] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_ResizeGripActive].w = 1.00f;
				colors[ImGuiCol_PlotLinesHovered] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_PlotLinesHovered].w = 1.00f;
				colors[ImGuiCol_PlotHistogramHovered] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_PlotHistogramHovered].w = 1.00f;
				colors[ImGuiCol_TextSelectedBg] = colors[ImGuiCol_ButtonActive]; colors[ImGuiCol_TextSelectedBg].w = 0.43f;

				colors[ImGuiCol_Tab] = colors[ImGuiCol_Button];
				colors[ImGuiCol_TabSelected] = colors[ImGuiCol_ButtonActive];
				colors[ImGuiCol_TabSelectedOverline] = colors[ImGuiCol_TabSelected];
				colors[ImGuiCol_TabHovered] = colors[ImGuiCol_ButtonHovered];
				colors[ImGuiCol_TabDimmed] = ImLerp(colors[ImGuiCol_Tab], colors[ImGuiCol_TitleBg], 0.80f);
				colors[ImGuiCol_TabDimmedSelected] = ImLerp(colors[ImGuiCol_TabSelected], colors[ImGuiCol_TitleBg], 0.40f);
				colors[ImGuiCol_TabDimmedSelectedOverline] = colors[ImGuiCol_TabDimmedSelected];
				colors[ImGuiCol_DockingPreview] = colors[ImGuiCol_Header] * ImVec4(1.0f, 1.0f, 1.0f, 0.7f);
				colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.20f, 0.20f, 0.20f, 1.00f);
			}
		}
		if (_style_index == 4) // Custom Advanced
		{
			if (ImGui::BeginChild("##colors", ImVec2(0, 300), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_AlwaysVerticalScrollbar))
			{
				ImGui::PushItemWidth(-160);
				for (ImGuiCol i = 0; i < ImGuiCol_COUNT; i++)
				{
					ImGui::PushID(i);
					modified_custom_style |= ImGui::ColorEdit4("##color", &_imgui_context->Style.Colors[i].x, ImGuiColorEditFlags_AlphaBar);
					ImGui::SameLine();
					ImGui::TextUnformatted(ImGui::GetStyleColorName(i));
					ImGui::PopID();
				}
				ImGui::PopItemWidth();
			}
			ImGui::EndChild();
		}
#pragma endregion

#pragma region Editor Style
		if (ImGui::Combo(_("Text editor style"), &_editor_style_index, "Dark\0Light\0Custom\0Solarized Dark\0Solarized Light\0"))
		{
			modified = true;
			load_custom_style();
		}

		if (_editor_style_index == 2)
		{
			if (ImGui::BeginChild("##editor_colors", ImVec2(0, 300), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_AlwaysVerticalScrollbar))
			{
				ImGui::PushItemWidth(-160);
				for (ImGuiCol i = 0; i < imgui::code_editor::color_palette_max; i++)
				{
					ImVec4 color = ImGui::ColorConvertU32ToFloat4(_editor_palette[i]);
					ImGui::PushID(i);
					modified_custom_style |= ImGui::ColorEdit4("##editor_color", &color.x, ImGuiColorEditFlags_AlphaBar);
					ImGui::SameLine();
					ImGui::TextUnformatted(imgui::code_editor::get_palette_color_name(i));
					ImGui::PopID();
					_editor_palette[i] = ImGui::ColorConvertFloat4ToU32(color);
				}
				ImGui::PopItemWidth();
			}
			ImGui::EndChild();
		}
#pragma endregion

		if (imgui::font_input_box(_("Global font"), _default_font_path.empty() ? "ProggyClean.ttf" : _default_font_path.u8string().c_str(), _font_path, _file_selection_path, _font_size))
		{
			modified = true;
			_rebuild_font_atlas = true;
		}

		if (_imgui_context->IO.Fonts->Fonts[0]->Sources.Size > 2 && // Latin font + main font + icon font
			imgui::font_input_box(_("Latin font"), "ProggyClean.ttf", _latin_font_path, _file_selection_path, _font_size))
		{
			modified = true;
			_rebuild_font_atlas = true;
		}

		if (imgui::font_input_box(_("Text editor font"), _default_editor_font_path.empty() ? "ProggyClean.ttf" : _default_editor_font_path.u8string().c_str(), _editor_font_path, _file_selection_path, _editor_font_size))
		{
			modified = true;
			_rebuild_font_atlas = true;
		}

		if (float &alpha = _imgui_context->Style.Alpha; ImGui::SliderFloat(_("Global alpha"), &alpha, 0.1f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp))

		{
			// Prevent user from setting alpha to zero
			alpha = std::max(alpha, 0.1f);
			modified = true;
		}

		// Only show on possible HDR swap chains
		if (_back_buffer_format == api::format::r16g16b16a16_float || _back_buffer_color_space == api::color_space::hdr10_pq)
		{
			if (ImGui::SliderFloat(_("HDR overlay brightness"), &_hdr_overlay_brightness, 20.f, 400.f, "%.0f nits", ImGuiSliderFlags_AlwaysClamp))
				modified = true;

			if (ImGui::Combo(_("Overlay color space"), reinterpret_cast<int *>(&_hdr_overlay_overwrite_color_space), "Auto\0SDR\0scRGB\0HDR10\0HLG\0"))
				modified = true;
		}

		if (float &rounding = _imgui_context->Style.FrameRounding; ImGui::SliderFloat(_("Frame rounding"), &rounding, 0.0f, 12.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp))
		{
			// Apply the same rounding to everything
			_imgui_context->Style.WindowRounding = rounding;
			_imgui_context->Style.ChildRounding = rounding;
			_imgui_context->Style.PopupRounding = rounding;
			_imgui_context->Style.ScrollbarRounding = rounding;
			_imgui_context->Style.GrabRounding = rounding;
			_imgui_context->Style.TabRounding = rounding;
			modified = true;
		}

		if (!_is_vr)
		{
			ImGui::Spacing();

			ImGui::BeginGroup();
			modified |= imgui::checkbox_tristate(_("Show clock"), &_show_clock);
			ImGui::SameLine(0, 10);
			modified |= imgui::checkbox_tristate(_("Show FPS"), &_show_fps);
			ImGui::SameLine(0, 10);
			modified |= imgui::checkbox_tristate(_("Show frame time"), &_show_frametime);
			modified |= imgui::checkbox_tristate(_("Show preset name"), &_show_preset_name);
			ImGui::EndGroup();
			ImGui::SetItemTooltip(_("Check to always show, fill out to only show while overlay is open."));

			if (_input != nullptr)
			{
				modified |= imgui::key_input_box(_("FPS key"), _fps_key_data, *_input);
				modified |= imgui::key_input_box(_("Frame time key"), _frametime_key_data, *_input);
			}

			if (_show_clock)
				modified |= ImGui::Combo(_("Clock format"), reinterpret_cast<int *>(&_clock_format), "HH:mm\0HH:mm:ss\0yyyy-MM-dd HH:mm:ss\0");

			modified |= ImGui::SliderFloat(_("OSD text size"), &_fps_scale, 0.2f, 2.5f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
			modified |= ImGui::ColorEdit4(_("OSD text color"), _fps_col, ImGuiColorEditFlags_AlphaBar);

			std::string fps_pos_items = _("Top left\nTop right\nBottom left\nBottom right\n");
			std::replace(fps_pos_items.begin(), fps_pos_items.end(), '\n', '\0');
			modified |= ImGui::Combo(_("OSD position on screen"), reinterpret_cast<int *>(&_fps_pos), fps_pos_items.c_str());
		}
	}


	// === 配置文件位置（写入游戏 exe 目录下的 ReShadePath.ini 引导文件，不参与预设保存逻辑） ===
	if (ImGui::CollapsingHeader("配置文件位置"))
	{
		if (s_config_mode < 0)
			load_config_guide_state();

		const char *config_mode_items =
			"跟随游戏目录（官方默认）\0"
			"跟随 DLL 目录（便携模式）\0"
			"自定义路径\0";
		if (ImGui::Combo("配置模式", &s_config_mode, config_mode_items))
		{
			// 选中值即时写回引导文件的 ConfigMode
			// 写入后回读确认，失败时文件可能未落盘，仍按「引导文件不存在」提示
			s_config_guide_missing = !save_config_guide_file(s_config_mode, s_config_base_path);

			// 新位置若还没有 ReShade.ini，先把当前生效的配置补一份过去，
			// 否则重启后首次启动该目录缺少配置文件，会加载不出效果
			seed_config_ini_for_mode(s_config_mode, s_config_base_path);
		}
		ImGui::SetItemTooltip(
			"配置文件（ReShade.ini）、日志与预设的存放位置。\n"
			"引导文件：%s", get_config_guide_path().u8string().c_str());

		if (s_config_mode == 2)
		{
			ImGui::Indent();

			// 与文件内其它路径设置项保持一致：直接使用原生的目录选择控件，不再自绘 Shell 对话框
			// 'directory_input_box' 不负责拼接绝对路径，相对路径在此按 DLL 目录补全后写入引导文件，
			// 与 'get_base_path' 中 'resolve_path(..., reshade_dll_parent_path)' 的解析基准严格对齐
			if (s_config_base_path.empty())
				s_config_base_path = g_reshade_base_path;

			if (imgui::directory_input_box("自定义路径", s_config_base_path, _file_selection_path))
			{
				std::filesystem::path write_path = s_config_base_path;
				if (!write_path.empty() && write_path.is_relative())
					write_path = (g_reshade_dll_path.parent_path() / write_path).lexically_normal();

				// 写入后回读确认，失败时文件可能未落盘，仍按「引导文件不存在」提示
				s_config_guide_missing = !save_config_guide_file(2, write_path);

				// 新位置若还没有 ReShade.ini，先把当前生效的配置补一份过去，
				// 否则重启后首次启动该目录缺少配置文件，会加载不出效果
				seed_config_ini_for_mode(2, write_path);
			}
			ImGui::SetItemTooltip("配置、日志与预设的存放目录。相对路径以 DLL 目录为基准解析。目录需包含 ReShade\\Shaders、ReShade\\Textures、Presets 等子目录。");

			// 目录校验提示：无效目录在下次加载时会被静默回退到默认逻辑
			std::error_code check_ec;
			if (s_config_base_path.empty())
				ImGui::TextColored(COLOR_YELLOW, "尚未选择目录，当前回退为默认位置：%s", g_reshade_base_path.u8string().c_str());
			else if (!std::filesystem::is_directory(s_config_base_path, check_ec))
				ImGui::TextColored(COLOR_YELLOW, "目录不存在或不是有效目录，将回退为默认位置：%s", g_reshade_base_path.u8string().c_str());
			else
				ImGui::TextUnformatted("目录有效。");

			ImGui::Unindent();
		}

		if (s_config_guide_fallback)
			ImGui::TextColored(COLOR_YELLOW, "游戏目录不可写，引导文件已改写至 DLL 目录：%s", (g_reshade_dll_path.parent_path() / L"ReShadePath.ini").u8string().c_str());

		if (s_config_guide_missing)
			ImGui::TextColored(COLOR_YELLOW, "引导文件尚不存在，将在修改本页设置后自动创建：%s", get_config_guide_path().u8string().c_str());

		ImGui::Spacing();
		ImGui::TextColored(COLOR_YELLOW, "更改将在重新注入/重启游戏后生效（配置根路径无法在运行期热切换）。");
		ImGui::TextUnformatted("自定义目录需包含 ReShade\\Shaders、ReShade\\Textures、Presets 等子目录，否则相对路径解析会失败。");

		ImGui::Spacing();
	}

	if (modified)
		save_config();
	if (modified_custom_style)
		save_custom_style();
}
void reshade::runtime::draw_gui_statistics()
{
	unsigned int gpu_digits = 1;
	unsigned int cpu_digits = 1;
	uint64_t post_processing_time_cpu = 0;
	uint64_t post_processing_time_gpu = 0;

	if (!is_loading() && _effects_enabled)
	{
		for (const technique &tech : _techniques)
		{
			cpu_digits = std::max(cpu_digits, tech.average_cpu_duration >= 100'000'000 ? 3u : tech.average_cpu_duration >= 10'000'000 ? 2u : 1u);
			post_processing_time_cpu += tech.average_cpu_duration;
			gpu_digits = std::max(gpu_digits, tech.average_gpu_duration >= 100'000'000 ? 3u : tech.average_gpu_duration >= 10'000'000 ? 2u : 1u);
			post_processing_time_gpu += tech.average_gpu_duration;
		}
	}

	if (ImGui::CollapsingHeader(_("General"), ImGuiTreeNodeFlags_DefaultOpen))
	{
		_gather_gpu_statistics = true;

		// #7 性能摘要：FPS + 帧时（按 16.7/33.3ms 阈值着色，颜色随帧时变化）
			{
				const float jt_fps = ImGui::GetIO().Framerate;
				const float jt_ft = jt_fps > 0.0f ? 1000.0f / jt_fps : 0.0f;
				ImGui::Text(_("%.1f FPS"), jt_fps);
				ImGui::SameLine();
				const ImVec4 jt_ft_col = jt_ft > 33.3f
					? ImVec4(0.90f, 0.35f, 0.35f, 1.0f)
					: (jt_ft > 16.7f ? ImVec4(0.90f, 0.75f, 0.30f, 1.0f) : ImVec4(0.45f, 0.80f, 0.45f, 1.0f));
				ImGui::TextColored(jt_ft_col, _("| %.2f ms/frame"), jt_ft);
			}
			ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
			ImGui::PlotLines("##framerate",
			_imgui_context->FramerateSecPerFrame, static_cast<int>(std::size(_imgui_context->FramerateSecPerFrame)),
			_imgui_context->FramerateSecPerFrameIdx,
			nullptr,
			_imgui_context->FramerateSecPerFrameAccum / static_cast<int>(std::size(_imgui_context->FramerateSecPerFrame)) * 0.5f,
			_imgui_context->FramerateSecPerFrameAccum / static_cast<int>(std::size(_imgui_context->FramerateSecPerFrame)) * 1.5f,
			ImVec2(0, 50));

		const std::time_t t = std::chrono::system_clock::to_time_t(_current_time);
		struct tm tm; localtime_s(&tm, &t);

		ImGui::BeginGroup();

		ImGui::TextUnformatted(_("API:"));
		ImGui::TextUnformatted(_("Hardware:"));
		ImGui::TextUnformatted(_("Application:"));
		ImGui::TextUnformatted(_("Time:"));
		ImGui::TextUnformatted(_("Resolution:"));
		ImGui::Text(_("Frame %llu:"), _frame_count + 1);
		ImGui::TextUnformatted(_("Post-Processing:"));

		ImGui::EndGroup();
		ImGui::SameLine(ImGui::GetWindowWidth() * 0.33333333f);
		ImGui::BeginGroup();

		const char *api_name = "Unknown";
		switch (_device->get_api())
		{
		case api::device_api::d3d9:
			api_name = "D3D9";
			break;
		case api::device_api::d3d10:
			api_name = "D3D10";
			break;
		case api::device_api::d3d11:
			api_name = "D3D11";
			break;
		case api::device_api::d3d12:
			api_name = "D3D12";
			break;
		case api::device_api::opengl:
			api_name = "OpenGL";
			break;
		case api::device_api::vulkan:
			api_name = "Vulkan";
			break;
		}

		ImGui::TextUnformatted(api_name);
		if (_vendor_id != 0)
			ImGui::Text("VEN_%X", _vendor_id);
		else
			ImGui::TextUnformatted("Unknown");
		ImGui::TextUnformatted(g_target_executable_path.filename().u8string().c_str());
		ImGui::Text("%.4d-%.2d-%.2d %d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
		ImGui::Text("%ux%u", _effect_permutations[0].width, _effect_permutations[0].height);
		ImGui::Text("%.2f fps", _imgui_context->IO.Framerate);
		ImGui::Text("%*.3f ms CPU", cpu_digits + 4, post_processing_time_cpu * 1e-6f);

		ImGui::EndGroup();
		ImGui::SameLine(ImGui::GetWindowWidth() * 0.66666666f);
		ImGui::BeginGroup();

		ImGui::Text("0x%X", _renderer_id);
		if (_device_id != 0)
			ImGui::Text("DEV_%X", _device_id);
		else
			ImGui::TextUnformatted("Unknown");
		ImGui::Text("0x%X", static_cast<unsigned int>(std::hash<std::string>()(g_target_executable_path.stem().u8string()) & 0xFFFFFFFF));
		ImGui::Text("%.0f ms", std::chrono::duration_cast<std::chrono::nanoseconds>(_last_present_time - _start_time).count() * 1e-6f);
		ImGui::Text("Format %u (%u bpc)", static_cast<unsigned int>(_effect_permutations[0].color_format), api::format_bit_depth(_effect_permutations[0].color_format));
		ImGui::Text("%*.3f ms", gpu_digits + 4, _last_frame_duration.count() * 1e-6f);
		if (_gather_gpu_statistics && post_processing_time_gpu != 0)
			ImGui::Text("%*.3f ms GPU", gpu_digits + 4, (post_processing_time_gpu * 1e-6f));

		ImGui::EndGroup();
	}

	if (ImGui::CollapsingHeader(_("Techniques"), ImGuiTreeNodeFlags_DefaultOpen) && !is_loading() && _effects_enabled)
	{
		// Only need to gather GPU statistics if the statistics are actually visible
		_gather_gpu_statistics = true;

		ImGui::BeginGroup();

		size_t total_pass_count = 0;
		for (const technique &tech : _techniques)
			total_pass_count += tech.permutations[0].passes.size();
		std::vector<bool> long_technique_name(_techniques.size() + total_pass_count);

		total_pass_count = _techniques.size();

		for (size_t technique_index : _technique_sorting)
		{
			const reshade::technique &tech = _techniques[technique_index];

			if (!tech.enabled)
				continue;

			if (tech.permutations[0].passes.size() > 1)
				ImGui::Text("%s (%zu passes)", tech.name.c_str(), tech.permutations[0].passes.size());
			else
				ImGui::TextUnformatted(tech.name.c_str(), tech.name.c_str() + tech.name.size());

			long_technique_name[technique_index] = (ImGui::GetItemRectSize().x + 10.0f) > (ImGui::GetWindowWidth() * 0.33333333f);
			if (long_technique_name[technique_index])
				ImGui::NewLine();

			for (size_t pass_index = 0; pass_index < tech.permutations[0].passes.size(); ++pass_index, ++total_pass_count)
			{
				const reshade::technique::pass &pass = tech.permutations[0].passes[pass_index];

				if (pass.name.empty())
					ImGui::Text("  pass %-2zu", pass_index);
				else
					ImGui::Text("  pass %-2zu %s", pass_index, pass.name.c_str());

				long_technique_name[total_pass_count] = (ImGui::GetItemRectSize().x + 10.0f) > (ImGui::GetWindowWidth() * 0.66666666f);
				if (long_technique_name[total_pass_count])
					ImGui::NewLine();
			}
		}

		ImGui::EndGroup();
		ImGui::SameLine(ImGui::GetWindowWidth() * 0.33333333f);
		ImGui::BeginGroup();

		total_pass_count = _techniques.size();

		for (size_t technique_index : _technique_sorting)
		{
			const reshade::technique &tech = _techniques[technique_index];

			if (!tech.enabled)
				continue;

			if (long_technique_name[technique_index])
				ImGui::NewLine();

			if (tech.average_cpu_duration != 0)
				ImGui::Text("%*.3f ms CPU", cpu_digits + 4, tech.average_cpu_duration * 1e-6f);
			else
				ImGui::NewLine();

			for (size_t pass_index = 0; pass_index < tech.permutations[0].passes.size(); ++pass_index, ++total_pass_count)
			{
				ImGui::NewLine();

				if (long_technique_name[total_pass_count])
					ImGui::NewLine();
			}
		}

		ImGui::EndGroup();
		ImGui::SameLine(ImGui::GetWindowWidth() * 0.66666666f);
		ImGui::BeginGroup();

		total_pass_count = _techniques.size();

		for (size_t technique_index : _technique_sorting)
		{
			const reshade::technique &tech = _techniques[technique_index];

			if (!tech.enabled)
				continue;

			if (long_technique_name[technique_index])
				ImGui::NewLine();

			// GPU timings are not available for all APIs
			if (_gather_gpu_statistics && tech.average_gpu_duration != 0)
				ImGui::Text("%*.3f ms GPU", gpu_digits + 4, tech.average_gpu_duration * 1e-6f);
			else
				ImGui::NewLine();

			for (size_t pass_index = 0; pass_index < tech.permutations[0].passes.size(); ++pass_index, ++total_pass_count)
			{
				const reshade::technique::pass &pass = tech.permutations[0].passes[pass_index];

				if (long_technique_name[total_pass_count])
					ImGui::NewLine();

				if (_gather_gpu_statistics && pass.average_gpu_duration != 0)
					ImGui::Text("%*.3f ms GPU", gpu_digits + 4, pass.average_gpu_duration * 1e-6f);
				else
					ImGui::NewLine();
			}
		}

		ImGui::EndGroup();
	}

	if (ImGui::CollapsingHeader(_("Render Targets & Textures"), ImGuiTreeNodeFlags_DefaultOpen) && !is_loading())
	{
		struct texture_format_info
		{
			explicit texture_format_info(reshadefx::texture_format format)
			{
				switch (format)
				{
				default:
					assert(false);
					[[fallthrough]];
				case reshadefx::texture_format::unknown:
					name = "unknown";
					bytes_per_pixel = 0;
					components = 0;
					break;
				case reshadefx::texture_format::r8:
					name = "R8";
					bytes_per_pixel = 1;
					components = 1;
					break;
				case reshadefx::texture_format::r16f:
					name = "R16F";
					bytes_per_pixel = 2;
					components = 1;
					break;
				case reshadefx::texture_format::r16:
					name = "R16";
					bytes_per_pixel = 2;
					components = 1;
					break;
				case reshadefx::texture_format::r32f:
					name = "R32F";
					bytes_per_pixel = 4;
					components = 1;
					break;
				case reshadefx::texture_format::r32u:
					name = "R32U";
					bytes_per_pixel = 4;
					components = 1;
					break;
				case reshadefx::texture_format::r32i:
					name = "R32I";
					bytes_per_pixel = 4;
					components = 1;
					break;
				case reshadefx::texture_format::rg8:
					name = "RG8";
					bytes_per_pixel = 2;
					components = 2;
					break;
				case reshadefx::texture_format::rg16f:
					name = "RG16F";
					bytes_per_pixel = 4;
					components = 2;
					break;
				case reshadefx::texture_format::rg16:
					name = "RG16";
					bytes_per_pixel = 4;
					components = 2;
					break;
				case reshadefx::texture_format::rg32f:
					name = "RG32F";
					bytes_per_pixel = 8;
					components = 2;
					break;
				case reshadefx::texture_format::rgba8:
					name = "RGBA8";
					bytes_per_pixel = 4;
					components = 4;
					break;
				case reshadefx::texture_format::rgba16f:
					name = "RGBA16F";
					bytes_per_pixel = 8;
					components = 4;
					break;
				case reshadefx::texture_format::rgba16:
					name = "RGBA16";
					bytes_per_pixel = 8;
					components = 4;
					break;
				case reshadefx::texture_format::rgba32f:
					name = "RGBA32F";
					bytes_per_pixel = 16;
					components = 4;
					break;
				case reshadefx::texture_format::rgba32u:
					name = "RGBA32U";
					bytes_per_pixel = 16;
					components = 4;
					break;
				case reshadefx::texture_format::rgba32i:
					name = "RGBA32I";
					bytes_per_pixel = 16;
					components = 4;
					break;
				case reshadefx::texture_format::rgb10a2:
					name = "RGB10A2";
					bytes_per_pixel = 4;
					components = 4;
					break;
				case reshadefx::texture_format::rg11b10f:
					name = "RG11B10F";
					bytes_per_pixel = 4;
					components = 3;
					break;
				}
			}

			const char *name;
			int bytes_per_pixel;
			int components;
		};

		const float total_width = ImGui::GetContentRegionAvail().x;
		int texture_count = 0;
		const unsigned int num_columns = std::max(1u, static_cast<unsigned int>(std::ceil(total_width / (55.0f * ImGui::GetFontSize()))));
		const float single_image_width = (total_width / num_columns) - 5.0f;

		// Variables used to calculate memory size of textures
		size_t post_processing_memory_size = 0;
		const float memory_size_unit = 1024 * 1024;

		for (size_t texture_index = 0; texture_index < _textures.size(); ++texture_index)
		{
			const texture &tex = _textures[texture_index];

			if (tex.resource == 0 || !tex.semantic.empty() ||
				!std::any_of(tex.shared.cbegin(), tex.shared.cend(),
				[this](size_t effect_index) { return _effects[effect_index].rendering; }))
				continue;

			const texture_format_info format_info(tex.format);

			ImGui::PushID(texture_count);
			ImGui::BeginGroup();

			size_t memory_size = 0;

			for (uint32_t level = 0, width = tex.width, height = tex.height, depth = tex.depth; level < tex.levels; ++level, width /= 2, height /= 2, depth /= 2)
				memory_size += static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(depth) * texture_format_info(tex.format).bytes_per_pixel;

			post_processing_memory_size += memory_size;

			ImGui::TextColored(ImVec4(1, 1, 1, 1), "%s%s", tex.unique_name.c_str(), tex.shared.size() > 1 ? " (pooled)" : "");
			switch (tex.type)
			{
			case reshadefx::texture_type::texture_1d:
				ImGui::Text("%u | %u mipmap(s) | %s | %.3f MiB",
					tex.width,
					tex.levels - 1,
					format_info.name,
					memory_size / memory_size_unit);
				break;
			case reshadefx::texture_type::texture_2d:
				ImGui::Text("%ux%u | %u mipmap(s) | %s | %.3f MiB",
					tex.width,
					tex.height,
					tex.levels - 1,
					format_info.name,
					memory_size / memory_size_unit);
				break;
			case reshadefx::texture_type::texture_3d:
				ImGui::Text("%ux%ux%u | %u mipmap(s) | %s | %.3f MiB",
					tex.width,
					tex.height,
					tex.depth,
					tex.levels - 1,
					format_info.name,
					memory_size / memory_size_unit);
				break;
			}

			size_t num_referenced_passes = 0;
			std::vector<std::pair<size_t, std::vector<std::string>>> references;
			for (const technique &tech : _techniques)
			{
				if (std::find(tex.shared.cbegin(), tex.shared.cend(), tech.effect_index) == tex.shared.cend())
					continue;

				std::pair<size_t, std::vector<std::string>> &reference = references.emplace_back();
				reference.first = tech.effect_index;

				for (size_t pass_index = 0; pass_index < tech.permutations[0].passes.size(); ++pass_index)
				{
					std::string pass_name = tech.permutations[0].passes[pass_index].name;
					if (pass_name.empty())
						pass_name = "pass " + std::to_string(pass_index);
					pass_name = tech.name + ' ' + pass_name;

					bool referenced = false;
					for (const reshadefx::texture_binding &binding : tech.permutations[0].passes[pass_index].texture_bindings)
					{
						if (_effects[tech.effect_index].permutations[0].module.samplers[binding.index].texture_name == tex.unique_name)
						{
							referenced = true;
							reference.second.emplace_back(pass_name + " (sampler)");
							break;
						}
					}

					for (const reshadefx::storage_binding &binding : tech.permutations[0].passes[pass_index].storage_bindings)
					{
						if (_effects[tech.effect_index].permutations[0].module.storages[binding.index].texture_name == tex.unique_name)
						{
							referenced = true;
							reference.second.emplace_back(pass_name + " (storage)");
							break;
						}
					}

					for (const std::string &render_target : tech.permutations[0].passes[pass_index].render_target_names)
					{
						if (render_target == tex.unique_name)
						{
							referenced = true;
							reference.second.emplace_back(pass_name + " (render target)");
							break;
						}
					}

					if (referenced)
						num_referenced_passes++;
				}
			}

			const bool supports_saving = (tex.type != reshadefx::texture_type::texture_3d) && (
				tex.format == reshadefx::texture_format::r8 ||
				tex.format == reshadefx::texture_format::rg8 ||
				tex.format == reshadefx::texture_format::rgba8 ||
				tex.format == reshadefx::texture_format::rgb10a2);

			const float button_size = ImGui::GetFrameHeight();
			const float button_spacing = _imgui_context->Style.ItemInnerSpacing.x;
			ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
			if (const std::string label = "Referenced by " + std::to_string(num_referenced_passes) + " pass(es) in " + std::to_string(tex.shared.size()) + " effect(s) ...";
				ImGui::ButtonEx(label.c_str(), ImVec2(single_image_width - (supports_saving ? button_spacing + button_size : 0), 0)))
				ImGui::OpenPopup("##references");
			if (supports_saving)
			{
				ImGui::SameLine(0, button_spacing);
				if (ImGui::Button(ICON_FK_FLOPPY, ImVec2(button_size, 0)))
					save_texture(tex);
				ImGui::SetItemTooltip(_("Save %s"), tex.unique_name.c_str());
			}
			ImGui::PopStyleVar();

			if (!references.empty() && ImGui::BeginPopup("##references"))
			{
				bool is_open = false;
				size_t effect_index = std::numeric_limits<size_t>::max();

				for (const std::pair<size_t, std::vector<std::string>> &reference : references)
				{
					if (reference.first != effect_index)
					{
						effect_index = reference.first;
						is_open = ImGui::TreeNodeEx(_effects[effect_index].source_file.filename().u8string().c_str(), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_NoTreePushOnOpen);
					}

					if (is_open)
					{
						for (const std::string &pass : reference.second)
						{
							ImGui::Dummy(ImVec2(_imgui_context->Style.IndentSpacing, 0.0f));
							ImGui::SameLine(0.0f, 0.0f);
							ImGui::TextUnformatted(pass.c_str(), pass.c_str() + pass.size());
						}
					}
				}

				ImGui::EndPopup();
			}

			if (tex.type == reshadefx::texture_type::texture_2d)
			{
				if (bool check = _preview_texture == texture_index && _preview_size[0] == 0; ImGui::RadioButton(_("Preview scaled"), check))
				{
					_preview_size[0] = 0;
					_preview_size[1] = 0;
					_preview_texture = !check ? texture_index : std::numeric_limits<size_t>::max();
				}
				ImGui::SameLine();
				if (bool check = _preview_texture == texture_index && _preview_size[0] != 0; ImGui::RadioButton(_("Preview original"), check))
				{
					_preview_size[0] = tex.width;
					_preview_size[1] = tex.height;
					_preview_texture = !check ? texture_index : std::numeric_limits<size_t>::max();
				}

				bool r = (_preview_size[2] & 0x000000FF) != 0;
				bool g = (_preview_size[2] & 0x0000FF00) != 0;
				bool b = (_preview_size[2] & 0x00FF0000) != 0;
				ImGui::SameLine();
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(_imgui_context->Style.FramePadding.x, 0));
				ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1, 0, 0, 1));
				imgui::toggle_button("R", r, 0.0f, ImGuiButtonFlags_AlignTextBaseLine);
				ImGui::PopStyleColor();
				if (format_info.components >= 2)
				{
					ImGui::SameLine(0, 1);
					ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0, 1, 0, 1));
					imgui::toggle_button("G", g, 0.0f, ImGuiButtonFlags_AlignTextBaseLine);
					ImGui::PopStyleColor();
					if (format_info.components >= 3)
					{
						ImGui::SameLine(0, 1);
						ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0, 0, 1, 1));
						imgui::toggle_button("B", b, 0.0f, ImGuiButtonFlags_AlignTextBaseLine);
						ImGui::PopStyleColor();
					}
				}
				ImGui::PopStyleVar();
				_preview_size[2] = (r ? 0x000000FF : 0) | (g ? 0x0000FF00 : 0) | (b ? 0x00FF0000 : 0) | 0xFF000000;

				const float aspect_ratio = static_cast<float>(tex.width) / static_cast<float>(tex.height);
				imgui::image_with_checkerboard_background(tex.srv[0].handle, ImVec2(single_image_width, single_image_width / aspect_ratio), _preview_size[2]);
			}

			ImGui::EndGroup();
			ImGui::PopID();

			if ((texture_count++ % num_columns) != (num_columns - 1))
				ImGui::SameLine(0.0f, 5.0f);
			else
				ImGui::Spacing();
		}

		if ((texture_count % num_columns) != 0)
			ImGui::NewLine(); // Reset ImGui::SameLine() so the following starts on a new line

		ImGui::Separator();

		ImGui::Text(_("Total memory usage: %.3f MiB"), post_processing_memory_size / memory_size_unit);
	}
}
void reshade::runtime::draw_gui_log()
{
	std::error_code ec;
	std::filesystem::path log_path = global_config().path();
	log_path.replace_extension(L".log");

	const bool filter_changed = imgui::search_input_box(_log_filter, sizeof(_log_filter), -(ImGui::GetFrameHeight() + 8.0f * ImGui::GetFontSize() + 2 * _imgui_context->Style.ItemSpacing.x));

	ImGui::SameLine();

	if (ImGui::Button(ICON_FK_FOLDER, ImVec2(ImGui::GetFrameHeight(), 0.0f)))
		utils::open_explorer(log_path);
	ImGui::SetItemTooltip(_("Open folder in explorer"));

	ImGui::SameLine();

	if (ImGui::Button(_("Clear Log"), ImVec2(8.0f * ImGui::GetFontSize(), 0.0f)))
		// Close and open the stream again, which will clear the file too
		log::open_log_file(log_path, ec);

	ImGui::Spacing();

	const uintmax_t file_size = std::filesystem::file_size(log_path, ec);
	// Defer log reloading during user interface interactions to avoid interfering with tab switching
	if (filter_changed || (_last_log_size != file_size && !ImGui::IsAnyItemActive() && !ImGui::IsAnyItemFocused() && !_log_editor.has_selection()))
	{
		_log_editor.set_readonly(true);

		if (FILE *const file = _wfsopen(log_path.c_str(), L"r", SH_DENYNO))
		{
			if (filter_changed || file_size <= _last_log_size)
				_log_editor.clear_text();
			else
				fseek(file, static_cast<long>(_last_log_size), SEEK_SET);

			char line_data[2048];
			while (fgets(line_data, sizeof(line_data), file))
			{
				const std::string_view line(line_data);
				if (string_contains(line, _log_filter))
				{
					if (line.back() != '\n')
						continue;

					const imgui::code_editor::text_pos line_pos_beg = _log_editor.get_text_end();
					_log_editor.append_text(line);
					const imgui::code_editor::text_pos line_pos_end = _log_editor.get_text_end();

					imgui::code_editor::color col = imgui::code_editor::color_default;
					/**/ if (line.find("ERROR |") != std::string_view::npos)
						col = imgui::code_editor::color_error_marker;
					else if (line.find("WARN  |") != std::string_view::npos)
						col = imgui::code_editor::color_warning_marker;
					else if (line.find("DEBUG |") != std::string_view::npos)
						col = imgui::code_editor::color_comment;
					else if (line.find("error") != std::string_view::npos)
						col = imgui::code_editor::color_error_marker;
					else if (line.find("warning") != std::string_view::npos)
						col = imgui::code_editor::color_warning_marker;

					_log_editor.colorize(line_pos_beg, line_pos_end, col);
				}
			}

			fclose(file);
		}

		_last_log_size = file_size;
	}

	uint32_t palette[imgui::code_editor::color_palette_max];
	std::copy_n(_editor_palette, imgui::code_editor::color_palette_max, palette);
	palette[imgui::code_editor::color_error_marker] = ImColor(COLOR_RED);
	palette[imgui::code_editor::color_warning_marker] = ImColor(COLOR_YELLOW);
	palette[imgui::code_editor::color_comment] = ImColor(100, 100, 255);

	_log_editor.render("##log", palette, true);
}
void reshade::runtime::draw_gui_about()
{
	ImGui::TextUnformatted(VERSION_STRING_PRODUCT " 改自ReShade6.8.0");

	ImGui::SameLine(ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("ZM极域").x - ImGui::GetStyle().ItemSpacing.x, ImGui::GetStyle().ItemSpacing.x);
	if (ImGui::SmallButton("ZM极域"))
		ShellExecuteW(nullptr, L"open", L"https://qun.qq.com/universal-share/share?ac=1&authKey=Xme4OKBK3TnvDx+s1MHN2Uki0bySKZc/kEsOwGIZ6nhf8HKhaxWBhr9r+Nixc2k7&busi_data=eyJncm91cENvZGUiOiI4MjY4Nzk4NjkiLCJ0b2tlbiI6IllrS2lVcGpLYkN6QTdMeFdTQk5yWER2WVYrU0dVb2xwZkkxUWdWNmloODZ6c2J2b0FRaFJUQVkwMnBhSWI0VWciLCJ1aW4iOiIzNDM0NzY4OTYxIn0=&data=a6kMwKmWZlPCavrfZe8vGM02fC_GJy37XeHtiMJKQwrQGyxR8Hiy95q4jRC9VC9Ot8tgp-TrqmaDJCeymAZUyk41nSpmQZ6qIxpEh275V1g&svctype=5&tempid=h5_group_info", nullptr, nullptr, SW_SHOWNORMAL);


	ImGui::Separator();

	ImGui::PushTextWrapPos();

	ImGui::TextUnformatted(_("Developed and maintained by crosire."));
	ImGui::TextUnformatted(_("This project makes use of several open source libraries, licenses of which are listed below:"));

	if (ImGui::CollapsingHeader("ReShade", ImGuiTreeNodeFlags_DefaultOpen))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_RESHADE);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("MinHook"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_MINHOOK);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("Dear ImGui"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_IMGUI);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("ImGuiColorTextEdit"))
	{
		ImGui::TextUnformatted("Copyright (C) 2017 BalazsJako\
\
Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the \"Software\"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:\
\
The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.\
\
THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.");
	}
	if (ImGui::CollapsingHeader("glad"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_GLAD);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("UTF8-CPP"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_UTFCPP);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("stb_image, stb_image_write"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_STB);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("DDS loading from SOIL"))
	{
		ImGui::TextUnformatted("Jonathan \"lonesock\" Dummer");
	}
	if (ImGui::CollapsingHeader("fpng"))
	{
		ImGui::TextUnformatted("Public Domain (https://github.com/richgel999/fpng)");
	}
	if (ImGui::CollapsingHeader("SPIR-V"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_SPIRV);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("Vulkan Memory Allocator"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_VMA);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("OpenVR"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_OPENVR);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("OpenXR"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_OPENXR);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}
	if (ImGui::CollapsingHeader("Solarized"))
	{
		ImGui::TextUnformatted("Copyright (C) 2011 Ethan Schoonover\
\
Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the \"Software\"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:\
\
The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.\
\
THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.");
	}
	if (ImGui::CollapsingHeader("Fork Awesome"))
	{
		ImGui::TextUnformatted("Copyright (C) 2018 Fork Awesome (https://forkawesome.github.io)\
\
This Font Software is licensed under the SIL Open Font License, Version 1.1. (http://scripts.sil.org/OFL)");
	}
	if (ImGui::CollapsingHeader("libjxl simple lossless encoder"))
	{
		const resources::data_resource resource = resources::load_data_resource(IDR_LICENSE_S_JXL);
		ImGui::TextUnformatted(static_cast<const char *>(resource.data), static_cast<const char *>(resource.data) + resource.data_size);
	}

	ImGui::PopTextWrapPos();
}
#if RESHADE_ADDON
void reshade::runtime::draw_gui_addons()
{
	ini_file &config = global_config();

#if RESHADE_ADDON == 1
	if (!addon_enabled)
	{
		ImGui::PushTextWrapPos();
		ImGui::TextColored(COLOR_YELLOW, _("High network activity discovered.\nAll add-ons are disabled to prevent exploitation."));
		ImGui::PopTextWrapPos();
		return;
	}

	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(_("This build of ReShade has only limited add-on functionality."));
#else
	std::filesystem::path addon_search_path = L".\\";
	config.get("ADDON", "AddonPath", addon_search_path);
	if (imgui::directory_input_box(_("Add-on search path"), addon_search_path, _file_selection_path))
		config.set("ADDON", "AddonPath", addon_search_path);
#endif

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	imgui::search_input_box(_addons_filter, sizeof(_addons_filter));

	ImGui::Spacing();

	if (!addon_all_loaded)
	{
		ImGui::PushTextWrapPos();
#if RESHADE_ADDON == 1
		ImGui::TextColored(COLOR_YELLOW, _("Some add-ons were not loaded because this build of ReShade has only limited add-on functionality."));
#else
		ImGui::PushStyleColor(ImGuiCol_Text, COLOR_RED);
		ImGui::TextUnformatted(_("There were errors loading some add-ons."));
		ImGui::TextUnformatted(_("Check the log for more details."));
		ImGui::PopStyleColor();
#endif
		ImGui::PopTextWrapPos();
		ImGui::Spacing();
	}

	if (ImGui::BeginChild("##addons", ImVec2(0, -(ImGui::GetFrameHeightWithSpacing() + _imgui_context->Style.ItemSpacing.y)), ImGuiChildFlags_NavFlattened))
	{
		std::vector<std::string> disabled_addons;
		config.get("ADDON", "DisabledAddons", disabled_addons);
		std::vector<std::string> collapsed_or_expanded_addons;
		config.get("ADDON", "OverlayCollapsed", collapsed_or_expanded_addons);

		const float child_window_width = ImGui::GetContentRegionAvail().x;

		for (addon_info &info : addon_loaded_info)
		{
			if (!string_contains(info.name, _addons_filter))
				continue;

			ImGui::BeginChild(info.name.c_str(), ImVec2(child_window_width, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);

			const bool builtin = !info.external && info.file.empty();
			const std::string unique_name = builtin ? info.name : info.name + '@' + info.file;

			const auto collapsed_it = std::find(collapsed_or_expanded_addons.begin(), collapsed_or_expanded_addons.end(), unique_name);

			bool open = ImGui::GetStateStorage()->GetBool(ImGui::GetID("##addon_open"), builtin ? collapsed_it == collapsed_or_expanded_addons.end() : collapsed_it != collapsed_or_expanded_addons.end());
			if (ImGui::ArrowButton("##addon_open", open ? ImGuiDir_Down : ImGuiDir_Right))
			{
				ImGui::GetStateStorage()->SetBool(ImGui::GetID("##addon_open"), open = !open);

				if (builtin ? open : !open)
				{
					if (collapsed_it != collapsed_or_expanded_addons.end())
						collapsed_or_expanded_addons.erase(collapsed_it);
				}
				else
				{
					if (collapsed_it == collapsed_or_expanded_addons.end())
						collapsed_or_expanded_addons.push_back(unique_name);
				}

				config.set("ADDON", "OverlayCollapsed", collapsed_or_expanded_addons);
			}

			ImGui::SameLine();

			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(info.handle != nullptr ? ImGuiCol_Text : ImGuiCol_TextDisabled));

			const auto disabled_it = std::find_if(disabled_addons.begin(), disabled_addons.end(),
				[&info](const std::string_view addon_name) {
					const size_t at_pos = addon_name.find('@');
					if (at_pos == std::string_view::npos)
						return addon_name == info.name;
					return (at_pos == 0 || addon_name.substr(0, at_pos) == info.name) && addon_name.substr(at_pos + 1) == info.file;
				});

			bool enabled = (disabled_it == disabled_addons.end());
			if (ImGui::Checkbox(info.name.c_str(), &enabled))
			{
				if (enabled)
					disabled_addons.erase(disabled_it);
				else
					disabled_addons.push_back(unique_name);

				config.set("ADDON", "DisabledAddons", disabled_addons);
			}

			ImGui::PopStyleColor();

			if (enabled == (info.handle == nullptr))
			{
				ImGui::SameLine();
				ImGui::TextUnformatted(enabled ? _("(will be enabled on next application restart)") : _("(will be disabled on next application restart)"));
			}

			if (open)
			{
				ImGui::Spacing();
				ImGui::BeginGroup();

				if (!builtin)
					ImGui::Text(_("File:"));
				if (!info.author.empty())
					ImGui::Text(_("Author:"));
				if (info.version.value)
					ImGui::Text(_("Version:"));
				if (!info.description.empty())
					ImGui::Text(_("Description:"));
				if (!info.website_url.empty())
					ImGui::Text(_("Website:"));
				if (!info.issues_url.empty())
					ImGui::Text(_("Issues:"));

				ImGui::EndGroup();
				ImGui::SameLine(ImGui::GetWindowWidth() * 0.25f);
				ImGui::BeginGroup();

				if (!builtin)
					ImGui::TextUnformatted(info.file.c_str(), info.file.c_str() + info.file.size());
				if (!info.author.empty())
					ImGui::TextUnformatted(info.author.c_str(), info.author.c_str() + info.author.size());
				if (info.version.value)
					ImGui::Text("%u.%u.%u.%u", info.version.number.major, info.version.number.minor, info.version.number.build, info.version.number.revision);
				if (!info.description.empty())
				{
					ImGui::PushTextWrapPos();
					ImGui::TextUnformatted(info.description.c_str(), info.description.c_str() + info.description.size());
					ImGui::PopTextWrapPos();
				}
				if (!info.website_url.empty())
					ImGui::TextLinkOpenURL(info.website_url.c_str());
				if (!info.issues_url.empty())
					ImGui::TextLinkOpenURL(info.issues_url.c_str());

				ImGui::EndGroup();

				if (info.settings_overlay_callback != nullptr)
				{
					ImGui::Spacing();
					ImGui::Separator();
					ImGui::Spacing();

					info.settings_overlay_callback(this);
				}
			}

			ImGui::EndChild();
		}
	}
	ImGui::EndChild();

	ImGui::Spacing();

	ImGui::SetCursorPosX((ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(_("Open developer documentation")).x) / 2);
	ImGui::TextLinkOpenURL(_("Open developer documentation"), "https://reshade.me/docs");
}
#endif

void reshade::runtime::draw_variable_editor()
{
	ImGui::BeginDisabled(_is_in_preset_transition);

	const ImVec2 popup_pos = ImGui::GetCursorScreenPos() + ImVec2(std::max(0.f, ImGui::GetContentRegionAvail().x * 0.5f - 200.0f), ImGui::GetFrameHeightWithSpacing());

	if (imgui::popup_button(_("Edit global preprocessor definitions"), ImGui::GetContentRegionAvail().x, ImGuiWindowFlags_NoMove))
	{
		ImGui::SetWindowPos(popup_pos);

		bool global_modified = false, preset_modified = false;
		float popup_height = (std::max(_global_preprocessor_definitions.size(), _preset_preprocessor_definitions[{}].size()) + 3) *ImGui::GetFrameHeightWithSpacing();
		popup_height = std::min(popup_height, ImGui::GetWindowViewport()->Size.y - popup_pos.y - 20.0f);
		popup_height = std::max(popup_height, 42.0f); // Ensure window always has a minimum height
		const float button_size = ImGui::GetFrameHeight();
		const float button_spacing = _imgui_context->Style.ItemInnerSpacing.x;

		ImGui::BeginChild("##definitions", ImVec2(30.0f * ImGui::GetFontSize(), popup_height));

		const float content_region_width = ImGui::GetContentRegionAvail().x;

		if (ImGui::BeginTabBar("##definition_types", ImGuiTabBarFlags_NoTooltip))
		{
			struct
			{
				std::string name;
				std::vector<std::pair<std::string, std::string>> &definitions;
				bool &modified;
			} const definition_types[] = {
				{ _("Global"), _global_preprocessor_definitions, global_modified },
				{ _("Current Preset"), _preset_preprocessor_definitions[{}], preset_modified },
			};

			for (const auto &type : definition_types)
			{
				if (ImGui::BeginTabItem(type.name.c_str()))
				{
					ImGui::Dummy(ImVec2());
					ImGui::SameLine(0, button_spacing);
					ImGui::TextUnformatted(_("Name"));
					ImGui::SameLine(content_region_width * 0.66666666f, button_spacing);
					ImGui::TextUnformatted(_("Value"));

					if (&type.modified == &preset_modified)
						ImGui::BeginDisabled(!_auto_save_preset);

					for (auto it = type.definitions.begin(); it != type.definitions.end();)
					{
						char name[128];
						name[it->first.copy(name, sizeof(name) - 1)] = '\0';
						char value[256];
						value[it->second.copy(value, sizeof(value) - 1)] = '\0';

						ImGui::PushID(static_cast<int>(std::distance(type.definitions.begin(), it)));

						ImGui::SetNextItemWidth(content_region_width * 0.66666666f - (button_spacing));
						type.modified |= ImGui::InputText("##name", name, sizeof(name), ImGuiInputTextFlags_CharsNoBlank | ImGuiInputTextFlags_CallbackCharFilter,
							[](ImGuiInputTextCallbackData *data) -> int { return data->EventChar == '=' || (data->EventChar != '_' && !isalnum(data->EventChar)); }); // Filter out invalid characters

						ImGui::SameLine(0, button_spacing);

						ImGui::SetNextItemWidth(content_region_width * 0.33333333f - (button_spacing + button_size));
						type.modified |= ImGui::InputText("##value", value, sizeof(value));

						ImGui::SameLine(0, button_spacing);

						if (imgui::confirm_button(ICON_FK_MINUS, button_size, _("Do you really want to remove the preprocessor definition '%s'?"), name))
						{
							type.modified = true;
							it = type.definitions.erase(it);
						}
						else
						{
							if (type.modified)
							{
								it->first = name;
								it->second = value;
							}

							++it;
						}

						ImGui::PopID();
					}

					ImGui::Dummy(ImVec2());
					ImGui::SameLine(0, content_region_width - button_size);
					if (ImGui::Button(ICON_FK_PLUS, ImVec2(button_size, 0)))
						type.definitions.emplace_back();

					if (&type.modified == &preset_modified)
						ImGui::EndDisabled();

					ImGui::EndTabItem();
				}
			}

			ImGui::EndTabBar();
		}

		ImGui::EndChild();

		const float apply_button_size = 8.0f * ImGui::GetFontSize();

		ImGui::Dummy(ImVec2());
		ImGui::SameLine(0, content_region_width - apply_button_size);
		if (ImGui::Button(ICON_FK_OK " " + _("Apply"), ImVec2(apply_button_size, 0)))
			ImGui::CloseCurrentPopup();

		if (global_modified)
			save_config();
		if (preset_modified)
			save_current_preset();
		if (global_modified || preset_modified)
			_was_preprocessor_popup_edited = true;

		ImGui::EndPopup();
	}
	else if (_was_preprocessor_popup_edited)
	{
		reload_effects();
		_was_preprocessor_popup_edited = false;
	}

	ImGui::BeginChild("##variables", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
	if (_variable_editor_tabs)
		ImGui::BeginTabBar("##variables", ImGuiTabBarFlags_TabListPopupButton | ImGuiTabBarFlags_FittingPolicyScroll);

	for (size_t effect_index = 0, id = 0; effect_index < _effects.size(); ++effect_index)
	{
		reshade::effect &effect = _effects[effect_index];

		// Hide variables that are not currently used in any of the active effects
		// Also skip showing this effect in the variable list if it doesn't have any uniform variables to show
		if (!effect.rendering || (effect.uniforms.empty() && effect.definitions.empty()))
			continue;
		assert(effect.compiled);

		bool force_reload_effect = false;
		const bool is_focused = _focused_effect == effect_index;
		const std::string effect_name = effect.source_file.filename().u8string();

		// Create separate tab for every effect file
		if (_variable_editor_tabs)
		{
			ImGuiTabItemFlags flags = 0;
			if (is_focused)
				flags |= ImGuiTabItemFlags_SetSelected;

			if (!ImGui::BeginTabItem(effect_name.c_str(), nullptr, flags))
				continue;
			// Begin a new child here so scrolling through variables does not move the tab itself too
			ImGui::BeginChild("##tab");
		}
		else
		{
			if (is_focused || _effects_expanded_state & 1)
				ImGui::SetNextItemOpen(is_focused || (_effects_expanded_state >> 1) != 0);

			if (!ImGui::TreeNodeEx(effect_name.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
				continue; // Skip rendering invisible items
		}

		if (is_focused)
		{
			ImGui::SetScrollHereY(0.0f);
			_focused_effect = std::numeric_limits<size_t>::max();
		}

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(_imgui_context->Style.FramePadding.x, 0));
		if (imgui::confirm_button(
			ICON_FK_UNDO " " + _("Reset all to default"),
			_variable_editor_tabs ? ImGui::GetContentRegionAvail().x : ImGui::CalcItemWidth(),
			_("Do you really want to reset all values in '%s' to their defaults?"), effect_name.c_str()))
		{
			// Reset all uniform variables
			for (uniform &variable_it : effect.uniforms)
				if (variable_it.special == special_uniform::none && !variable_it.annotation_as_uint("noreset"))
					reset_uniform_value(variable_it);

			// Reset all preprocessor definitions
			if (const auto preset_it = _preset_preprocessor_definitions.find({});
				preset_it != _preset_preprocessor_definitions.end() && !preset_it->second.empty())
			{
				for (const std::pair<std::string, std::string> &definition : effect.definitions)
				{
					if (const auto it = std::remove_if(preset_it->second.begin(), preset_it->second.end(),
						[&definition](const std::pair<std::string, std::string> &preset_definition) { return preset_definition.first == definition.first; });
						it != preset_it->second.end())
					{
						preset_it->second.erase(it, preset_it->second.end());
						force_reload_effect = true; // Need to reload after changing preprocessor defines so to get accurate defaults again
					}
				}
			}

			if (const auto preset_it = _preset_preprocessor_definitions.find(effect_name);
				preset_it != _preset_preprocessor_definitions.end() && !preset_it->second.empty())
			{
				_preset_preprocessor_definitions.erase(preset_it);
				force_reload_effect = true;
			}

			if (_auto_save_preset)
				save_current_preset();
			else
				_preset_is_modified = true;
		}
		ImGui::PopStyleVar();

		bool category_closed = false;
		bool category_visible = true;
		std::string current_category;

		size_t active_variable = 0;
		size_t active_variable_index = std::numeric_limits<size_t>::max();
		size_t hovered_variable = 0;
		size_t hovered_variable_index = std::numeric_limits<size_t>::max();

		for (size_t variable_index = 0; variable_index < effect.uniforms.size(); ++variable_index)
		{
			reshade::uniform &variable = effect.uniforms[variable_index];

			// Skip hidden and special variables
			if (variable.annotation_as_int("hidden") || variable.special != special_uniform::none)
			{
				if (variable.special == special_uniform::overlay_active)
					active_variable_index = variable_index;
				else if (variable.special == special_uniform::overlay_hovered)
					hovered_variable_index = variable_index;
				continue;
			}

			if (const std::string_view category = variable.annotation_as_string("ui_category");
				category != current_category)
			{
				current_category = category;

				if (!current_category.empty())
				{
					std::string category_label(get_localized_annotation(variable, "ui_category", _current_language));
					if (!_variable_editor_tabs)
					{
						size_t num_spaces = 0;
						for (float x = 0, space_x = ImGui::CalcTextSize(" ").x, width = (ImGui::CalcItemWidth() - ImGui::CalcTextSize(category_label.data()).x - 45) / 2; x < width; x += space_x)
							num_spaces++;
						category_label.insert(0, num_spaces, ' ');
						// Ensure widget ID does not change with varying width
						category_label += "###" + current_category;
						// Append a unique value so that the context menu does not contain duplicated widgets when a category is made current multiple times
						category_label += std::to_string(variable_index);
					}

					if (category_visible = true;
						variable.annotation_as_uint("ui_category_toggle") != 0)
						get_uniform_value(variable, &category_visible);

					if (category_visible)
					{
						ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_NoTreePushOnOpen;
						if (!variable.annotation_as_int("ui_category_closed"))
							flags |= ImGuiTreeNodeFlags_DefaultOpen;

						category_closed = !ImGui::TreeNodeEx(category_label.c_str(), flags);

						if (ImGui::BeginPopupContextItem(category_label.c_str()))
						{
							char label[64] = "";
							ImFormatString(label, IM_ARRAYSIZE(label), ICON_FK_UNDO " " + _("Reset all in '%s' to default"), current_category.c_str());

							if (imgui::confirm_button(
								label,
								ImGui::GetContentRegionAvail().x,
								_("Do you really want to reset all values in '%s' to their defaults?"), current_category.c_str()))
							{
								for (uniform &variable_it : effect.uniforms)
									if (variable_it.special == special_uniform::none && !variable_it.annotation_as_uint("noreset") &&
										variable_it.annotation_as_string("ui_category") == category)
										reset_uniform_value(variable_it);

								if (_auto_save_preset)
									save_current_preset();
								else
									_preset_is_modified = true;
							}

							ImGui::EndPopup();
						}
					}
					else
					{
						category_closed = false;
					}
				}
				else
				{
					category_closed = false;
					category_visible = true;
				}
			}

			// Skip rendering invisible items
			if (category_closed || (!category_visible && !variable.annotation_as_uint("ui_category_toggle")))
				continue;

			bool modified = false;
			bool is_default_value = true;

			ImGui::PushID(static_cast<int>(id++));

			reshadefx::constant value;
			switch (variable.type.base)
			{
			case reshadefx::type::t_bool:
				get_uniform_value(variable, value.as_uint, variable.type.components());
				for (size_t i = 0; is_default_value && i < variable.type.components(); i++)
					is_default_value = (value.as_uint[i] != 0) == (variable.initializer_value.as_uint[i] != 0);
				break;
			case reshadefx::type::t_int:
			case reshadefx::type::t_uint:
				get_uniform_value(variable, value.as_int, variable.type.components());
				is_default_value = std::memcmp(value.as_int, variable.initializer_value.as_int, variable.type.components() * sizeof(int)) == 0;
				break;
			case reshadefx::type::t_float:
				const float threshold = variable.annotation_as_float("ui_step", 0, 0.001f) * 0.75f + FLT_EPSILON;
				get_uniform_value(variable, value.as_float, variable.type.components());
				for (size_t i = 0; is_default_value && i < variable.type.components(); i++)
					is_default_value = std::abs(value.as_float[i] - variable.initializer_value.as_float[i]) < threshold;
				break;
			}

#if RESHADE_ADDON
			if (invoke_addon_event<addon_event::reshade_overlay_uniform_variable>(this, api::effect_uniform_variable { reinterpret_cast<uintptr_t>(&variable) }))
			{
				reshadefx::constant new_value;
				switch (variable.type.base)
				{
				case reshadefx::type::t_bool:
					get_uniform_value(variable, new_value.as_uint, variable.type.components());
					for (size_t i = 0; !modified && i < variable.type.components(); i++)
						modified = (new_value.as_uint[i] != 0) != (value.as_uint[i] != 0);
					break;
				case reshadefx::type::t_int:
				case reshadefx::type::t_uint:
					get_uniform_value(variable, new_value.as_int, variable.type.components());
					modified = std::memcmp(new_value.as_int, value.as_int, variable.type.components() * sizeof(int)) != 0;
					break;
				case reshadefx::type::t_float:
					get_uniform_value(variable, new_value.as_float, variable.type.components());
					for (size_t i = 0; !modified && i < variable.type.components(); i++)
						modified = std::abs(new_value.as_float[i] - value.as_float[i]) > FLT_EPSILON;
					break;
				}
			}
			else
#endif
			{
				// Add spacing before variable widget
				for (int i = 0, spacing = variable.annotation_as_int("ui_spacing"); i < spacing; ++i)
					ImGui::Spacing();

				// Add user-configurable text before variable widget
				if (const std::string_view text = get_localized_annotation(variable, "ui_text", _current_language);
					!text.empty())
				{
					ImGui::PushTextWrapPos();
					ImGui::TextUnformatted(text.data(), text.data() + text.size());
					ImGui::PopTextWrapPos();
				}

				ImGui::BeginDisabled(variable.annotation_as_uint("noedit") != 0);

				std::string_view label = get_localized_annotation(variable, "ui_label", _current_language);
				if (label.empty())
					label = variable.name;
				const std::string_view ui_type = variable.annotation_as_string("ui_type");

				switch (variable.type.base)
				{
				case reshadefx::type::t_bool:
				{
					if (ui_type == "button")
					{
						if (ImGui::Button(label.data(), ImVec2(ImGui::CalcItemWidth(), 0)))
						{
							value.as_uint[0] = 1;
							modified = true;
						}
						else if (value.as_uint[0] != 0)
						{
							// Reset value again next frame after button was pressed
							value.as_uint[0] = 0;
							modified = true;
						}
					}
					else if (ui_type == "combo")
						modified = imgui::combo_with_buttons(label.data(), reinterpret_cast<bool *>(&value.as_uint[0]));
					else
						modified = imgui::checkbox_list(label.data(), get_localized_annotation(variable, "ui_items", _current_language), value.as_uint, variable.type.components());

					if (modified)
						set_uniform_value(variable, value.as_uint, variable.type.components());
				}
				break;
				case reshadefx::type::t_int:
				case reshadefx::type::t_uint:
				{
					const int ui_min_val = variable.annotation_as_int("ui_min", 0, ui_type == "slider" ? 0 : std::numeric_limits<int>::lowest());
					const int ui_max_val = variable.annotation_as_int("ui_max", 0, ui_type == "slider" ? 1 : std::numeric_limits<int>::max());
					const int ui_stp_val = variable.annotation_as_int("ui_step", 0, 1);

					// Append units
					std::string format = "%d";
					format += get_localized_annotation(variable, "ui_units", _current_language);

					if (ui_type == "slider")
						modified = imgui::slider_with_buttons(label.data(), variable.type.is_signed() ? ImGuiDataType_S32 : ImGuiDataType_U32, value.as_int, variable.type.rows, &ui_stp_val, &ui_min_val, &ui_max_val, format.c_str());
					else if (ui_type == "drag")
						modified = variable.annotation_as_int("ui_step") == 0 ?
						ImGui::DragScalarN(label.data(), variable.type.is_signed() ? ImGuiDataType_S32 : ImGuiDataType_U32, value.as_int, variable.type.rows, 1.0f, &ui_min_val, &ui_max_val, format.c_str()) :
						imgui::drag_with_buttons(label.data(), variable.type.is_signed() ? ImGuiDataType_S32 : ImGuiDataType_U32, value.as_int, variable.type.rows, &ui_stp_val, &ui_min_val, &ui_max_val, format.c_str());
					else if (ui_type == "list")
						modified = imgui::list_with_buttons(label.data(), get_localized_annotation(variable, "ui_items", _current_language), &value.as_int[0]);
					else if (ui_type == "combo")
						modified = imgui::combo_with_buttons(label.data(), get_localized_annotation(variable, "ui_items", _current_language), &value.as_int[0]);
					else if (ui_type == "radio")
						modified = imgui::radio_list(label.data(), get_localized_annotation(variable, "ui_items", _current_language), &value.as_int[0]);
					else if (variable.type.is_matrix())
						for (unsigned int row = 0; row < variable.type.rows; ++row)
							modified |= ImGui::InputScalarN((std::string(label) + " [row " + std::to_string(row) + ']').c_str(), variable.type.is_signed() ? ImGuiDataType_S32 : ImGuiDataType_U32, &value.as_int[variable.type.cols * row], variable.type.cols) || modified;
					else
						modified = ImGui::InputScalarN(label.data(), variable.type.is_signed() ? ImGuiDataType_S32 : ImGuiDataType_U32, value.as_int, variable.type.rows);

					if (modified)
						set_uniform_value(variable, value.as_int, variable.type.components());
				}
				break;
				case reshadefx::type::t_float:
				{
					const float ui_min_val = variable.annotation_as_float("ui_min", 0, ui_type == "slider" ? 0.0f : std::numeric_limits<float>::lowest());
					const float ui_max_val = variable.annotation_as_float("ui_max", 0, ui_type == "slider" ? 1.0f : std::numeric_limits<float>::max());
					const float ui_stp_val = variable.annotation_as_float("ui_step", 0, 0.001f);

					// Calculate display precision based on step value
					std::string precision_format = "%.0f";
					for (float x = 1.0f; x * ui_stp_val < 1.0f && precision_format[2] < '9'; x *= 10.0f)
						++precision_format[2]; // This changes the text to "%.1f", "%.2f", "%.3f", ...

					// Append units
					precision_format += get_localized_annotation(variable, "ui_units", _current_language);

					if (ui_type == "slider")
						modified = imgui::slider_with_buttons(label.data(), ImGuiDataType_Float, value.as_float, variable.type.rows, &ui_stp_val, &ui_min_val, &ui_max_val, precision_format.c_str());
					else if (ui_type == "drag")
						modified = variable.annotation_as_float("ui_step") == 0.0f ?
						ImGui::DragScalarN(label.data(), ImGuiDataType_Float, value.as_float, variable.type.rows, ui_stp_val, &ui_min_val, &ui_max_val, precision_format.c_str()) :
						imgui::drag_with_buttons(label.data(), ImGuiDataType_Float, value.as_float, variable.type.rows, &ui_stp_val, &ui_min_val, &ui_max_val, precision_format.c_str());
					else if (ui_type == "color" && variable.type.rows == 1)
						modified = imgui::slider_for_alpha_value(label.data(), value.as_float);
					else if (ui_type == "color" && variable.type.rows == 3)
						modified = ImGui::ColorEdit3(label.data(), value.as_float, ImGuiColorEditFlags_NoOptions);
					else if (ui_type == "color" && variable.type.rows == 4)
						modified = ImGui::ColorEdit4(label.data(), value.as_float, ImGuiColorEditFlags_NoOptions | ImGuiColorEditFlags_AlphaBar);
					else if (variable.type.is_matrix())
						for (unsigned int row = 0; row < variable.type.rows; ++row)
							modified |= ImGui::InputScalarN((std::string(label) + " [row " + std::to_string(row) + ']').c_str(), ImGuiDataType_Float, &value.as_float[variable.type.cols * row], variable.type.cols) || modified;
					else
						modified = ImGui::InputScalarN(label.data(), ImGuiDataType_Float, value.as_float, variable.type.rows);

					if (modified)
						set_uniform_value(variable, value.as_float, variable.type.components());
				}
				break;
				}

				ImGui::EndDisabled();

				// Display tooltip
				if (const std::string_view tooltip = get_localized_annotation(variable, "ui_tooltip", _current_language);
					!tooltip.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
				{
					if (ImGui::BeginTooltip())
					{
						ImGui::TextUnformatted(tooltip.data(), tooltip.data() + tooltip.size());
						ImGui::EndTooltip();
					}
				}
			}

			if (ImGui::IsItemActive())
				active_variable = variable_index + 1;
			if (ImGui::IsItemHovered())
				hovered_variable = variable_index + 1;

			// Create context menu
			if (ImGui::BeginPopupContextItem("##context"))
			{
				ImGui::SetNextItemWidth(18.0f * ImGui::GetFontSize());
				if (variable.supports_toggle_key() &&
					_input != nullptr &&
					imgui::key_input_box("##toggle_key", variable.toggle_key_data, *_input))
					modified = true;

				if (ImGui::Button(ICON_FK_UNDO " " + _("Reset to default"), ImVec2(18.0f * ImGui::GetFontSize(), 0)))
				{
					modified = true;
					reset_uniform_value(variable);
					ImGui::CloseCurrentPopup();
				}

				ImGui::EndPopup();
			}

			if (!is_default_value && !variable.annotation_as_uint("noreset"))
			{
				ImGui::SameLine();
				if (ImGui::SmallButton(ICON_FK_UNDO))
				{
					modified = true;
					reset_uniform_value(variable);
				}
			}

			if (variable.toggle_key_data[0] != 0)
			{
				ImGui::SameLine(ImGui::GetContentRegionAvail().x - 120);
				ImGui::TextDisabled("%s", input::key_name(variable.toggle_key_data).c_str());
			}

			ImGui::PopID();

			// A value has changed, so save the current preset
			if (modified && !variable.annotation_as_uint("nosave"))
			{
				if (_auto_save_preset)
					save_current_preset();
				else
					_preset_is_modified = true;
			}
		}

		if (active_variable_index < effect.uniforms.size())
			set_uniform_value(effect.uniforms[active_variable_index], static_cast<uint32_t>(active_variable));
		if (hovered_variable_index < effect.uniforms.size())
			set_uniform_value(effect.uniforms[hovered_variable_index], static_cast<uint32_t>(hovered_variable));

		// Draw preprocessor definition list after all uniforms of an effect file
		std::vector<std::pair<std::string, std::string>> &effect_definitions = _preset_preprocessor_definitions[effect_name];
		std::vector<std::pair<std::string, std::string>>::iterator modified_definition;

		if (!effect.definitions.empty())
		{
			std::string category_label = _("Preprocessor definitions");
			if (!_variable_editor_tabs)
			{
				for (float x = 0, space_x = ImGui::CalcTextSize(" ").x, width = (ImGui::CalcItemWidth() - ImGui::CalcTextSize(category_label.c_str()).x - 45) / 2; x < width; x += space_x)
					category_label.insert(0, " ");
				category_label += "###ppdefinitions";
			}

			if (ImGui::TreeNodeEx(category_label.c_str(), ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_DefaultOpen))
			{
				for (const std::pair<std::string, std::string> &definition : effect.definitions)
				{
					std::vector<std::pair<std::string, std::string>> *definition_scope = nullptr;
					std::vector<std::pair<std::string, std::string>>::iterator definition_it;

					char value[256];
					if (get_preprocessor_definition(effect_name, definition.first, 0b111, definition_scope, definition_it))
						value[definition_it->second.copy(value, sizeof(value) - 1)] = '\0';
					else
						value[0] = '\0';

					if (ImGui::InputTextWithHint(definition.first.c_str(), definition.second.c_str(), value, sizeof(value), ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue))
					{
						if (value[0] == '\0') // An empty value removes the definition
						{
							if (definition_scope == &effect_definitions)
							{
								force_reload_effect = true;
								definition_scope->erase(definition_it);
							}
						}
						else
						{
							force_reload_effect = true;

							if (definition_scope == &effect_definitions)
							{
								definition_it->second = value;
								modified_definition = definition_it;
							}
							else
							{
								effect_definitions.emplace_back(definition.first, value);
								modified_definition = effect_definitions.end() - 1;
							}
						}
					}

					if (force_reload_effect) // Cannot compare iterators if definitions were just modified above
						continue;

					if (ImGui::BeginPopupContextItem())
					{
						if (ImGui::Button(ICON_FK_UNDO " " + _("Reset to default"), ImVec2(18.0f * ImGui::GetFontSize(), 0)))
						{
							if (definition_scope != nullptr)
							{
								force_reload_effect = true;
								definition_scope->erase(definition_it);
							}

							ImGui::CloseCurrentPopup();
						}

						ImGui::EndPopup();
					}

					if (definition_scope == &effect_definitions)
					{
						ImGui::PushID(definition_it->first.c_str());

						ImGui::SameLine();
						if (ImGui::SmallButton(ICON_FK_UNDO))
						{
							force_reload_effect = true;
							definition_scope->erase(definition_it);
						}

						ImGui::PopID();
					}
				}
			}
		}

		if (_variable_editor_tabs)
		{
			ImGui::EndChild();
			ImGui::EndTabItem();
		}
		else
		{
			ImGui::TreePop();
		}

		if (force_reload_effect)
		{
			save_current_preset();

			_preset_is_modified = false;

			const bool reload_successful_before = _last_reload_successful;

			// Reload current effect file
			if (!reload_effect(effect_index) && modified_definition != std::vector<std::pair<std::string, std::string>>::iterator())
			{
				// The preprocessor definition that was just modified caused the effect to not compile, so reset to default and try again
				effect_definitions.erase(modified_definition);

				if (reload_effect(effect_index))
				{
					_last_reload_successful = reload_successful_before;
					ImGui::OpenPopup("##pperror"); // Notify the user about this

					// Update preset again now, so that the removed preprocessor definition does not reappear on a reload
					// The preset is actually loaded again next frame to update the technique status (see 'update_effects'), so cannot use 'save_current_preset' here
					ini_file::load_cache(_current_preset_path).set(effect_name, "PreprocessorDefinitions", effect_definitions);
				}
			}

			// Reloading an effect file invalidates all textures, but the statistics window may already have drawn references to those, so need to reset it
			if (ImGuiWindow *const statistics_window = ImGui::FindWindowByName("###statistics"))
				statistics_window->DrawList->CmdBuffer.clear();
		}
	}

	if (ImGui::BeginPopup("##pperror"))
	{
		ImGui::TextColored(COLOR_RED, _("The effect failed to compile after this change, so reverted back to the default value."));
		ImGui::EndPopup();
	}

	if (_variable_editor_tabs)
		ImGui::EndTabBar();
	ImGui::EndChild();

	ImGui::EndDisabled();
}
struct tech_group_node {
	std::string name;
	std::vector<tech_group_node> children;
	std::vector<size_t> techniques;
	bool has_enabled = false;
	size_t total_all_count = 0;
};

static tech_group_node *tech_find_or_create_child(std::vector<tech_group_node> &nodes, const std::string &name)
{
	for (auto &node : nodes)
		if (node.name == name)
			return &node;
	nodes.push_back({ name, {}, {} });
	return &nodes.back();
}

struct tech_render_cmd {
	int type; // 0=group_open, 1=group_close, 2=technique
	std::string name;
	size_t sort_index;
	int uid;
	bool has_enabled = false;
	std::vector<size_t> group_indices;
	size_t total_all_count = 0;
};

static void collect_node_indices(const tech_group_node &node, std::vector<size_t> &indices)
{
	for (size_t idx : node.techniques)
		indices.push_back(idx);
	for (const auto &child : node.children)
		collect_node_indices(child, indices);
}

static size_t collect_node_total_all_count(const tech_group_node &node)
{
	return node.total_all_count;
}

static bool has_visible_content(const tech_group_node &node)
{
	if (!node.techniques.empty())
		return true;
	for (const auto &child : node.children)
		if (has_visible_content(child))
			return true;
	return false;
}

static void tech_build_commands(const std::vector<tech_group_node> &nodes, std::vector<tech_render_cmd> &commands, int &uid_counter)
{
	for (const auto &node : nodes)
	{
		if (!has_visible_content(node))
			continue;

		if (!node.name.empty())
		{
			std::vector<size_t> indices;
			collect_node_indices(node, indices);
			size_t total_all = collect_node_total_all_count(node);
			commands.push_back({ 0, node.name, 0, uid_counter++, node.has_enabled, std::move(indices), total_all });
		}

		if (!node.children.empty())
			tech_build_commands(node.children, commands, uid_counter);

		for (size_t idx : node.techniques)
			commands.push_back({ 2, "", idx, 0 });

		if (!node.name.empty())
			commands.push_back({ 1, "", 0, uid_counter++ });
	}
}

void reshade::runtime::draw_technique_editor()
{
	if (_reload_count != 0 && _effects.empty())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, COLOR_YELLOW);
		ImGui::TextWrapped(_("No effect files (.fx) found in the configured effect search paths%c"), _effect_search_paths.empty() ? '.' : ':');
		for (const std::filesystem::path &search_path : _effect_search_paths)
			ImGui::Text("  %s", (g_reshade_base_path / search_path).lexically_normal().u8string().c_str());
		ImGui::Spacing();
		ImGui::TextWrapped(_("Go to the settings and configure the 'Effect search paths' option to point to the directory containing effect files, then hit 'Reload'!"));
		ImGui::PopStyleColor();
		return;
	}

	ImGui::BeginDisabled(_is_in_preset_transition);

	// 卡片背景批量绘制收集
	struct card_bg_rect {
		ImVec2 min;
		ImVec2 max;
		bool hovered;
	};
	static std::vector<card_bg_rect> s_card_bg_rects;
	s_card_bg_rects.clear();

	if (!_last_reload_successful)
	{
		// Add fake items at the top for effects that failed to compile
		for (size_t effect_index = 0; effect_index < _effects.size(); ++effect_index)
		{
			const effect &effect = _effects[effect_index];

			if (effect.compiled || effect.skipped)
				continue;

			ImGui::PushID(static_cast<int>(_technique_sorting.size() + effect_index));

			ImGui::PushStyleColor(ImGuiCol_Text, COLOR_RED);
			ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);

			{
				char label[128] = "";
				ImFormatString(label, IM_ARRAYSIZE(label), _("[%s] failed to compile"), effect.source_file.filename().u8string().c_str());

				bool value = false;
				ImGui::Checkbox(label, &value);
			}

			ImGui::PopItemFlag();

			// Display tooltip
			if (!effect.errors.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
			{
				if (ImGui::BeginTooltip())
				{
					parse_errors(effect.errors,
						[](const std::string_view file, int line, const std::string_view message) {
							if (file.empty())
								ImGui::TextUnformatted(message.data(), message.data() + message.size());
							else
								ImGui::Text("%s(%d): %.*s", std::filesystem::path(file).filename().u8string().c_str(), line, message.size(), message.data());
						});
					ImGui::EndTooltip();
				}
			}

			ImGui::PopStyleColor();

			// Create context menu
			if (ImGui::IsMouseReleased(ImGuiMouseButton_Right) && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup | ImGuiHoveredFlags_AllowWhenDisabled))
				ImGui::OpenPopup("##context", ImGuiPopupFlags_MouseButtonRight);

			if (ImGui::BeginPopup("##context"))
			{
				if (ImGui::Button(ICON_FK_FOLDER " " + _("Open folder in explorer"), ImVec2(18.0f * ImGui::GetFontSize(), 0)))
					utils::open_explorer(effect.source_file);

				ImGui::Separator();

				if (imgui::popup_button(ICON_FK_PENCIL " " + _("Edit source code"), 18.0f * ImGui::GetFontSize()))
				{
					std::unordered_map<std::string_view, std::string> file_errors_lookup;
					parse_errors(effect.errors,
						[&file_errors_lookup](const std::string_view file, int line, const std::string_view message) {
							if (file.empty())
								return;
							file_errors_lookup[file] += std::string(file) + '(' + std::to_string(line) + "): " + std::string(message) + '\n';
						});

					const auto source_file_errors_it = file_errors_lookup.find(effect.source_file.u8string());
					if (source_file_errors_it != file_errors_lookup.end())
						ImGui::PushStyleColor(ImGuiCol_Text, source_file_errors_it->second.find("error") != std::string::npos ? COLOR_RED : COLOR_YELLOW);

					std::filesystem::path source_file;
					if (ImGui::MenuItem(effect.source_file.filename().u8string().c_str()))
						source_file = effect.source_file;

					if (source_file_errors_it != file_errors_lookup.end())
					{
						if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
						{
							if (ImGui::BeginTooltip())
							{
								ImGui::TextUnformatted(source_file_errors_it->second.c_str(), source_file_errors_it->second.c_str() + source_file_errors_it->second.size());
								ImGui::EndTooltip();
							}
						}

						ImGui::PopStyleColor();
					}

					if (!effect.included_files.empty())
					{
						ImGui::Separator();

						for (const std::filesystem::path &included_file : effect.included_files)
						{
							// Color file entries that contain warnings or errors
							const auto included_file_errors_it = file_errors_lookup.find(included_file.u8string());
							if (included_file_errors_it != file_errors_lookup.end())
								ImGui::PushStyleColor(ImGuiCol_Text, included_file_errors_it->second.find("error") != std::string::npos ? COLOR_RED : COLOR_YELLOW);

							std::filesystem::path display_path = included_file.lexically_relative(effect.source_file.parent_path());
							if (display_path.empty())
								display_path = included_file.filename();
							if (ImGui::MenuItem(display_path.u8string().c_str()))
								source_file = included_file;

							if (included_file_errors_it != file_errors_lookup.end())
							{
								if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
								{
									if (ImGui::BeginTooltip())
									{
										ImGui::TextUnformatted(included_file_errors_it->second.c_str(), included_file_errors_it->second.c_str() + included_file_errors_it->second.size());
										ImGui::EndTooltip();
									}
								}

								ImGui::PopStyleColor();
							}
						}
					}

					ImGui::EndPopup();

					if (!source_file.empty())
					{
						open_code_editor(effect_index, source_file);
						ImGui::CloseCurrentPopup();
					}
				}

				for (size_t permutation_index = 0; permutation_index < effect.permutations.size(); ++permutation_index)
				{
					std::string label = _("Show compiled results");
					if (effect.permutations.size() > 1)
						label += " (" + std::to_string(permutation_index) + ")";

					if (!effect.permutations[permutation_index].generated_code.empty() &&
						imgui::popup_button(label.c_str(), 18.0f * ImGui::GetFontSize()))
					{
						const bool open_generated_code = ImGui::MenuItem(_("Generated code"));

						ImGui::EndPopup();

						if (open_generated_code)
						{
							open_code_editor(effect_index, permutation_index, std::string());
							ImGui::CloseCurrentPopup();
						}
					}
				}

				ImGui::EndPopup();
			}

			ImGui::PopID();
		}
	}

	static size_t s_last_reload_for_hidden = 0;
	if (s_last_reload_for_hidden != _reload_count)
	{
		s_last_reload_for_hidden = _reload_count;
		s_user_hidden_techs.clear();
	}

	std::vector<tech_render_cmd> commands;
	int uid_counter = 0;

	auto should_show = [](const technique &tech, const effect &effect) {
		if (!effect.compiled) return false;
		// 过滤框排除的着色器：跨帧持久，不依赖被污染的 tech.hidden
		if (std::find(s_filter_excluded_techs.begin(), s_filter_excluded_techs.end(), tech.name) != s_filter_excluded_techs.end()) return false;
		bool hidden_by_ann = tech.annotation_as_int("hidden") != 0;
		bool hidden_by_user = std::find(s_user_hidden_techs.begin(), s_user_hidden_techs.end(), tech.name) != s_user_hidden_techs.end();
		if ((hidden_by_ann || hidden_by_user) && !s_show_hidden) return false;
		if (tech.hidden && !hidden_by_ann && !hidden_by_user) return false;
		if (s_show_enabled_only && !tech.enabled)
			// 取消勾选后立即隐藏，不再依赖效果重载
			return false;
		return true;
		};

	if (_effects_grouping_enabled)
	{
		std::vector<tech_group_node> _root_groups;

		for (size_t index = 0; index < _technique_sorting.size(); ++index)
		{
			const size_t technique_index = _technique_sorting[index];
			const technique &tech = _techniques[technique_index];
			const effect &effect = _effects[tech.effect_index];
			if (!effect.compiled)
				continue;

			// 统计总数（在 should_show 过滤之前，仅排除隐藏的）
			bool hidden_by_ann = tech.annotation_as_int("hidden") != 0;
			bool hidden_by_user = std::find(s_user_hidden_techs.begin(), s_user_hidden_techs.end(), tech.name) != s_user_hidden_techs.end();
			if (std::find(s_filter_excluded_techs.begin(), s_filter_excluded_techs.end(), tech.name) == s_filter_excluded_techs.end() && !((hidden_by_ann || hidden_by_user) && !s_show_hidden) && !(tech.hidden && !hidden_by_ann && !hidden_by_user))
			{
				// 该着色器应计入总数，解析组标签路径并递增每个节点的 total_all_count
				std::string group_str(get_localized_annotation(tech, "ui_group", _current_language));
				if (group_str.empty())
				{
					tech_find_or_create_child(_root_groups, "未分组")->total_all_count++;
				}
				else
				{
					size_t start = 0;
					while (start <= group_str.size())
					{
						size_t end = group_str.find(';', start);
						std::string path_str = (end == std::string::npos)
							? group_str.substr(start)
							: group_str.substr(start, end - start);

						std::vector<std::string> path;
						size_t pstart = 0;
						while (pstart <= path_str.size())
						{
							size_t pend = path_str.find('>', pstart);
							std::string part = (pend == std::string::npos)
								? path_str.substr(pstart)
								: path_str.substr(pstart, pend - pstart);
							if (!part.empty())
								path.push_back(part);
							if (pend == std::string::npos) break;
							pstart = pend + 1;
						}

						if (path.empty())
						{
							tech_find_or_create_child(_root_groups, "未分组")->total_all_count++;
						}
						else
						{
							tech_group_node *current = tech_find_or_create_child(_root_groups, path[0]);
							current->total_all_count++;
							for (size_t i = 1; i < path.size(); i++)
							{
								current = tech_find_or_create_child(current->children, path[i]);
								current->total_all_count++;
							}
						}

						if (end == std::string::npos) break;
						start = end + 1;
					}
				}
			}

			if (!should_show(tech, effect))
				continue;

			std::string group_str(get_localized_annotation(tech, "ui_group", _current_language));

			if (group_str.empty())
			{
				tech_find_or_create_child(_root_groups, "未分组")->techniques.push_back(index);
			}
			else
			{
				size_t start = 0;
				while (start <= group_str.size())
				{
					size_t end = group_str.find(';', start);
					std::string path_str = (end == std::string::npos)
						? group_str.substr(start)
						: group_str.substr(start, end - start);

					std::vector<std::string> path;
					size_t pstart = 0;
					while (pstart <= path_str.size())
					{
						size_t pend = path_str.find('>', pstart);
						std::string part = (pend == std::string::npos)
							? path_str.substr(pstart)
							: path_str.substr(pstart, pend - pstart);
						if (!part.empty())
							path.push_back(part);
						if (pend == std::string::npos) break;
						pstart = pend + 1;
					}

					if (path.empty())
						tech_find_or_create_child(_root_groups, "未分组")->techniques.push_back(index);
					else
					{
						tech_group_node *current = tech_find_or_create_child(_root_groups, path[0]);
						for (size_t i = 1; i < path.size(); i++)
							current = tech_find_or_create_child(current->children, path[i]);
						current->techniques.push_back(index);
					}

					if (end == std::string::npos) break;
					start = end + 1;
				}
			}
		}

	// 分组排序（递归）：自定义顺序优先，其余保持稳定顺序，空名组不参与排序
		std::function<void(std::vector<tech_group_node> &)> sort_groups_recursive = [&](std::vector<tech_group_node> &nodes) {
			std::stable_sort(nodes.begin(), nodes.end(), [](const tech_group_node &a, const tech_group_node &b) {
				if (a.name == "未分组") return false;
				if (b.name == "未分组") return true;
				auto ia = std::find(s_group_order.begin(), s_group_order.end(), a.name);
				auto ib = std::find(s_group_order.begin(), s_group_order.end(), b.name);
				const bool ha = ia != s_group_order.end();
				const bool hb = ib != s_group_order.end();
				if (ha && hb) return ia < ib;   // 两个都在自定义顺序中：按用户顺序
				if (ha) return true;            // 已排序的排在未排序前
				if (hb) return false;
			return false;                   // 均未自定义：保持稳定顺序（取消字母排序，避免与拖动排序冲突）
			});
			for (auto &node : nodes)
				sort_groups_recursive(node.children);
			};
		sort_groups_recursive(_root_groups);

		// 计算每个分组是否有启用的着色器
		std::function<bool(tech_group_node &)> calc_has_enabled = [&](tech_group_node &node) -> bool {
			bool has = false;
			for (size_t idx : node.techniques)
			{
				if (_techniques[_technique_sorting[idx]].enabled)
				{
					has = true;
					break;
				}
			}
			for (auto &child : node.children)
			{
				if (calc_has_enabled(child))
					has = true;
			}
			node.has_enabled = has;
			return has;
			};
		for (auto &node : _root_groups)
			calc_has_enabled(node);

		tech_build_commands(_root_groups, commands, uid_counter);
	}
	else
	{
		// 不分组：按原始顺序平铺显示
		for (size_t index = 0; index < _technique_sorting.size(); ++index)
		{
			const size_t technique_index = _technique_sorting[index];
			const technique &tech = _techniques[technique_index];
			const effect &effect = _effects[tech.effect_index];
			if (!should_show(tech, effect))
				continue;

			commands.push_back({ 2, "", index, 0 });
		}
	}

	size_t hovered_technique_index = std::numeric_limits<size_t>::max();

	if (s_group_action != 0)
	{
		for (const auto &cmd : commands)
		{
			if (cmd.type == 0) // group_open
			{
				std::string id_str = tech_group_id(cmd.name, cmd.uid);
				ImGuiID id = ImGui::GetID(id_str.c_str());
				bool should_open = (s_group_action == 1) || (s_group_action == 3 && cmd.has_enabled);
				ImGui::GetStateStorage()->SetInt(id, should_open ? 1 : 0);
				// 同步持久化的折叠集合（展开=移除，收起=加入）
				if (should_open)
					s_collapsed_groups.erase(std::remove(s_collapsed_groups.begin(), s_collapsed_groups.end(), cmd.name), s_collapsed_groups.end());
				else if (std::find(s_collapsed_groups.begin(), s_collapsed_groups.end(), cmd.name) == s_collapsed_groups.end())
					s_collapsed_groups.push_back(cmd.name);
				ImGui::PushOverrideID(id);
			}
			else if (cmd.type == 1) // group_close
				ImGui::PopID();
		}
		s_group_action = 0;
	}

	// 折叠集合本帧有变更时保存配置
	// 分组顺序本帧有变更时保存配置
	if (s_group_order_dirty)
	{
		s_group_order_dirty = false;
		save_config();
	}

	if (s_collapsed_groups_dirty)
	{
		s_collapsed_groups_dirty = false;
		save_config();
	}

	std::vector<bool> open_stack;

	// 组标签编辑后自动展开目标效果所属的分组（含所有父级）
	if (s_scroll_to_effect != std::numeric_limits<size_t>::max())
	{
		for (const auto &cmd : commands)
		{
			if (cmd.type == 0) // group_open
			{
				bool contains_target = false;
				for (size_t idx : cmd.group_indices)
				{
					const size_t ti = _technique_sorting[idx];
					if (_techniques[ti].effect_index == s_scroll_to_effect &&
						(s_scroll_to_tech_name.empty() || _techniques[ti].name == s_scroll_to_tech_name))
					{
						contains_target = true;
						break;
					}
				}
				if (contains_target)
				{
					std::string id_str = tech_group_id(cmd.name, cmd.uid);
					ImGuiID id = ImGui::GetID(id_str.c_str());
					ImGui::GetStateStorage()->SetInt(id, 1); // 强制展开该分组
				}
			}
		}
	}
	ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, 12.0f);// 设置组层级缩进间距

	for (const auto &cmd : commands)
	{
		if (cmd.type == 0) // group_open
		{
			bool parent_all_open = true;
			for (bool o : open_stack)
				if (!o) { parent_all_open = false; break; }

			if (parent_all_open && (_effects_expanded_state & 1))
				ImGui::SetNextItemOpen((_effects_expanded_state >> 1) != 0);

				// 组折叠持久化：已记录为折叠的组强制收起（按稳定组名，不依赖每帧变化的 uid）
				if (parent_all_open && std::find(s_collapsed_groups.begin(), s_collapsed_groups.end(), cmd.name) != s_collapsed_groups.end())
					ImGui::SetNextItemOpen(false, ImGuiCond_Always);

			// 取消分组头悬停高亮状态（透明色覆盖 Header 风格，基础外观不变）
			ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0, 0, 0, 0));
			ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0, 0, 0, 0));
			bool open = parent_all_open && ImGui::TreeNodeEx(
	tech_group_id(cmd.name, cmd.uid),
	ImGuiTreeNodeFlags_DefaultOpen);
			ImGui::PopStyleColor(2);
			// 记录用户的展开/收起操作并持久化（组名稳定，故跨重启有效）
			if (parent_all_open && ImGui::IsItemToggledOpen())
			{
				if (open)
					s_collapsed_groups.erase(std::remove(s_collapsed_groups.begin(), s_collapsed_groups.end(), cmd.name), s_collapsed_groups.end());
				else if (std::find(s_collapsed_groups.begin(), s_collapsed_groups.end(), cmd.name) == s_collapsed_groups.end())
					s_collapsed_groups.push_back(cmd.name);
				s_collapsed_groups_dirty = true;
			}


			// 分组拖动排序：把分组头作为拖拽源；放下时调整自定义顺序并持久化
			if (parent_all_open)
			{
				if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceNoDisableHover))
				{
					ImGui::SetDragDropPayload("TECH_GROUP", cmd.name.c_str(), cmd.name.size() + 1);
					ImGui::TextUnformatted(cmd.name.c_str());
					ImGui::EndDragDropSource();
				}
				if (ImGui::BeginDragDropTarget())
				{
					if (const ImGuiPayload *payload = ImGui::AcceptDragDropPayload("TECH_GROUP"))
					{
						const char *src = static_cast<const char *>(payload->Data);
						if (src != nullptr && cmd.name != src)
						{
														// 依据当前显示顺序重建分组顺序：确保向下/向上拖动都落到目标正确一侧
							// “未分组”始终置底，不参与拖动排序
							if (src != nullptr && cmd.name != src && cmd.name != "未分组" && std::string(src) != "未分组")
							{
														std::vector<std::string> order_now;
														for (const auto &c : commands)
														{
																					if (c.type == 0 && !c.name.empty() && c.name != "未分组")
																												order_now.push_back(c.name);
														}
														// 保留不在当前显示中的历史顺序项（如被过滤/隐藏的分组）
														for (const auto &n : s_group_order)
														{
																					if (n != "未分组" && std::find(order_now.begin(), order_now.end(), n) == order_now.end())
																												order_now.push_back(n);
														}
														const std::string src_name = src;
														const std::string tgt_name = cmd.name;
														auto sit = std::find(order_now.begin(), order_now.end(), src_name);
														auto tit = std::find(order_now.begin(), order_now.end(), tgt_name);
														if (sit != order_now.end() && tit != order_now.end())
														{
																					const bool downward = sit < tit; // 源本在目标之前 => 向下拖动
																					order_now.erase(sit);
																					auto ins = std::find(order_now.begin(), order_now.end(), tgt_name);
																					if (ins != order_now.end())
																												order_now.insert(downward ? ins + 1 : ins, src_name);
																					else
																												order_now.push_back(src_name);
														}
														s_group_order = order_now;
														s_group_order_dirty = true;
							}
						}
					}
					ImGui::EndDragDropTarget();
				}
			}
			// 分组头部增强（无论折叠与否都显示计数）
			if (parent_all_open && !cmd.group_indices.empty())
			{
				// 统计启用数量
				size_t enabled_count = 0;
				for (size_t idx : cmd.group_indices)
				{
					if (_techniques[_technique_sorting[idx]].enabled)
						enabled_count++;
				}

				// 确定总数：在"仅显示启用"模式下使用预扫描的总数，否则使用可见的组内索引数
				size_t total_count = cmd.total_all_count > 0 ? cmd.total_all_count : cmd.group_indices.size();
				bool all_enabled = (enabled_count == total_count);

				// #5 显示 启用数/总数 标签（彩色 chip + 状态圆点）
				ImGui::SameLine();
				ImU32 tag_color = all_enabled ? IM_COL32(64, 190, 72, 230) : (enabled_count > 0 ? IM_COL32(235, 150, 40, 230) : IM_COL32(150, 150, 160, 160));
				{
					char jt_chip[64];
					ImFormatString(jt_chip, sizeof(jt_chip), "%zu/%zu", enabled_count, total_count);
					const ImVec2 jt_tsz = ImGui::CalcTextSize(jt_chip);
					const ImVec2 jt_p = ImGui::GetCursorScreenPos();
					const float jt_fh = ImGui::GetFontSize();
					const float jt_pad = 6.0f;
					const ImVec2 chip_min(jt_p.x, jt_p.y + (jt_fh - jt_tsz.y) * 0.5f - 2.0f);
					const ImVec2 chip_max(chip_min.x + jt_tsz.x + jt_pad * 2.0f + 13.0f, chip_min.y + jt_fh + 2.0f);
					ImDrawList *dl5 = ImGui::GetWindowDrawList();
					dl5->AddRectFilled(chip_min, chip_max, (tag_color & 0x00FFFFFF) | (static_cast<ImU32>(45) << 24), 6.0f);
					dl5->AddCircleFilled(ImVec2(chip_min.x + jt_pad + 3.0f, (chip_min.y + chip_max.y) * 0.5f), 3.0f, tag_color);
					// 用 Dummy 预留「圆点 + 内边距」空间，再在同一行绘制文本；
					// 文本是本行最后一个控件，ImGui 会自动换行，避免子组挤在同一行。
					ImGui::Dummy(ImVec2(jt_pad + 12.0f, jt_fh));
					ImGui::SameLine(0.0f, 0.0f);
					ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(tag_color));
					ImGui::TextUnformatted(jt_chip);
					ImGui::PopStyleColor();
				}
			}

			open_stack.push_back(open);
		}
		else if (cmd.type == 1) // group_close
		{
			if (!open_stack.empty() && open_stack.back())
				ImGui::TreePop();
			open_stack.pop_back();
		}
		else // technique
		{
			bool all_open = true;
			for (bool o : open_stack)
				if (!o) { all_open = false; break; }
			if (!all_open) continue;

			// 列表虚拟化：技术行高度一致，跳过完全在可见区之外的行（仅推进光标，保留滚动高度）
			if (s_list_virtual_scroll)
			{
				const float _est_h = ImGui::GetFrameHeight() + _imgui_context->Style.FramePadding.y * 2 + _imgui_context->Style.ItemSpacing.y;
				const float _row_y = ImGui::GetCursorPosY();
				const float _top = ImGui::GetScrollY();
				const float _bot = _top + ImGui::GetWindowHeight();
				const float _buf = _est_h * 4.0f;
				if (_row_y + _est_h < _top - _buf || _row_y > _bot + _buf)
				{
					// 跳过绘制但保留内容高度：改用 ItemSize 提交占位（而非 SetCursorPosY），
				// 既推进光标又扩展内容边界，避免触发 ImGui 的
				// "SetCursorPos()/SetCursorScreenPos() used to extend parent boundaries" 断言。
				// 减掉 ItemSpacing.y 以保持每行前进量与原先一致。
				ImGui::ItemSize(ImVec2(0.0f, _est_h - _imgui_context->Style.ItemSpacing.y));
					continue;
				}
			}

			// 组标签编辑后自动滚动到该效果位置
			if (s_scroll_to_effect != std::numeric_limits<size_t>::max())
			{
				const size_t ti = _technique_sorting[cmd.sort_index];
				if (_techniques[ti].effect_index == s_scroll_to_effect &&
					(s_scroll_to_tech_name.empty() || _techniques[ti].name == s_scroll_to_tech_name))
				{
					ImGui::SetScrollHereY();
					s_scroll_to_effect = std::numeric_limits<size_t>::max();
					s_scroll_to_tech_name.clear();
				}
			}

			const size_t index = cmd.sort_index;
			const size_t technique_index = _technique_sorting[index];
			technique &tech = _techniques[technique_index];
			const effect &effect = _effects[tech.effect_index];

			bool modified = false;

			ImGui::PushID(static_cast<int>(index * 10000 + cmd.uid));

			const bool draw_border = _selected_technique == index;
			if (draw_border)
				ImGui::Separator();

			const bool force_enabled = tech.annotation_as_int("enabled");
			bool hidden_by_ann = tech.annotation_as_int("hidden") != 0;
			bool hidden_by_user = std::find(s_user_hidden_techs.begin(), s_user_hidden_techs.end(), tech.name) != s_user_hidden_techs.end();

      		// 卡片背景
			ImVec2 card_pos = ImGui::GetCursorScreenPos();
			float card_h = ImGui::GetFrameHeight() + _imgui_context->Style.FramePadding.y * 2;

#if RESHADE_ADDON
			if (bool was_enabled = tech.enabled;
				invoke_addon_event<addon_event::reshade_overlay_technique>(this, api::effect_technique { reinterpret_cast<uintptr_t>(&tech) }))
			{
				modified = tech.enabled != was_enabled;
			}
			else
#endif
			{
				ImGui::BeginDisabled(tech.annotation_as_uint("noedit") != 0);

				const ImVec4 _original_text_color = ImGui::GetStyleColorVec4(ImGuiCol_Text);
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(tech.enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled));

				// 计算最终长度，预分配缓冲区避免多次重分配
				std::string label(get_localized_annotation(tech, "ui_label", _current_language));
				if (label.empty())
					label = tech.name;

				if (s_show_filename_in_list)
				{
					const std::string filename_str = effect.source_file.filename().u8string();
					const size_t extra = (hidden_by_ann || hidden_by_user) ? 4 + filename_str.size() + 5 : 2 + filename_str.size() + 1;
					label.reserve(label.size() + extra);
					label += " [";
					label += filename_str;
					label += ']';
				}
				if (hidden_by_ann || hidden_by_user)
					label += " [隐藏]";


				// 复选框
				if (bool status = tech.enabled;
					ImGui::Checkbox(label.c_str(), &status) && !force_enabled) {
					modified = true;
					if (status)
					{
						enable_technique(tech);
					}
					else
					{
						disable_technique(tech);
						// 取消勾选后立即隐藏，不再依赖效果重载
					}
				}

				if (ImGui::BeginPopupContextItem("##context"))
				{
					// 恢复未启用着色器右键菜单的正常外观：
					// 1) 覆盖外层按启用状态设置的 TextDisabled 文本色
					// 2) 抵消 BeginDisabled 对该作用域整体降低的 Alpha 透明度
					ImGui::PushStyleColor(ImGuiCol_Text, _original_text_color);
					ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
					ImGui::TextUnformatted(tech.name.c_str(), tech.name.c_str() + tech.name.size());
					// 在右键菜单中显示文件名
					ImGui::TextDisabled("[%s]", effect.source_file.filename().u8string().c_str());

					ImGui::Separator();

					ImGui::SetNextItemWidth(18.0f * ImGui::GetFontSize());
					if (_input != nullptr && !force_enabled &&
						imgui::key_input_box("##toggle_key", tech.toggle_key_data, *_input))
					{
						if (_auto_save_preset)
							save_current_preset();
						else
							_preset_is_modified = true;
					}

					const bool is_not_top = index > 0;
					const bool is_not_bottom = index < _technique_sorting.size() - 1;

					if (is_not_top && ImGui::Button(_("Move to top"), ImVec2(18.0f * ImGui::GetFontSize(), 0)))
					{
						std::vector<size_t> technique_indices = _technique_sorting;
						technique_indices.insert(technique_indices.begin(), technique_indices[index]);
						technique_indices.erase(technique_indices.begin() + 1 + index);
						reorder_techniques(std::move(technique_indices));

						if (_auto_save_preset)
							save_current_preset();
						else
							_preset_is_modified = true;

						ImGui::CloseCurrentPopup();
					}
					if (is_not_bottom && ImGui::Button(_("Move to bottom"), ImVec2(18.0f * ImGui::GetFontSize(), 0)))
					{
						std::vector<size_t> technique_indices = _technique_sorting;
						technique_indices.push_back(technique_indices[index]);
						technique_indices.erase(technique_indices.begin() + index);
						reorder_techniques(std::move(technique_indices));

						if (_auto_save_preset)
							save_current_preset();
						else
							_preset_is_modified = true;

						ImGui::CloseCurrentPopup();
					}

					if (is_not_top || is_not_bottom || (_input != nullptr && !force_enabled))
						ImGui::Separator();

					if (ImGui::Button(ICON_FK_FOLDER " " + _("Open folder in explorer"), ImVec2(18.0f * ImGui::GetFontSize(), 0)))
						utils::open_explorer(effect.source_file);

					ImGui::Separator();

					if (imgui::popup_button(ICON_FK_PENCIL " " + _("Edit source code"), 18.0f * ImGui::GetFontSize()))
					{
						std::filesystem::path source_file;
						if (ImGui::MenuItem(effect.source_file.filename().u8string().c_str()))
							source_file = effect.source_file;

						if (!effect.preprocessed)
						{
							load_effect(effect.source_file, ini_file::load_cache(_current_preset_path), tech.effect_index, 0, true, true);
						}

						if (!effect.included_files.empty())
						{
							ImGui::Separator();

							for (const std::filesystem::path &included_file : effect.included_files)
							{
								std::filesystem::path display_path = included_file.lexically_relative(effect.source_file.parent_path());
								if (display_path.empty())
									display_path = included_file.filename();
								if (ImGui::MenuItem(display_path.u8string().c_str()))
									source_file = included_file;
							}
						}

						ImGui::EndPopup();

						if (!source_file.empty())
						{
							open_code_editor(tech.effect_index, source_file);
							ImGui::CloseCurrentPopup();
						}
					}

					for (size_t permutation_index = 0; permutation_index < effect.permutations.size(); ++permutation_index)
					{
						std::string show_compiled_label = _("Show compiled results");
						if (effect.permutations.size() > 1)
						{
							constexpr size_t max_digits = 3;
							show_compiled_label.reserve(show_compiled_label.size() + max_digits + 3);
							show_compiled_label += " (";
							show_compiled_label += std::to_string(permutation_index);
							show_compiled_label += ')';
						}

						if (!effect.permutations[permutation_index].generated_code.empty() &&
							imgui::popup_button(show_compiled_label.c_str(), 18.0f * ImGui::GetFontSize()))
						{
							const bool open_generated_code = ImGui::MenuItem(_("Generated code"));

							ImGui::Separator();

							std::string entry_point_name;
							for (const std::pair<std::string, reshadefx::shader_type> &entry_point : effect.permutations[permutation_index].module.entry_points)
								if (const auto assembly_it = effect.permutations[permutation_index].assembly.find(entry_point.first);
									assembly_it != effect.permutations[permutation_index].assembly.end() && ImGui::MenuItem(entry_point.first.c_str()))
									entry_point_name = entry_point.first;

							ImGui::EndPopup();

							if (open_generated_code || !entry_point_name.empty())
							{
								open_code_editor(tech.effect_index, permutation_index, entry_point_name);
								ImGui::CloseCurrentPopup();
							}
						}
					}

					ImGui::Separator();

					// 隐藏/取消隐藏该着色器
					{
						bool is_hidden = hidden_by_ann || hidden_by_user;
						if (ImGui::Button(
							is_hidden ? "取消隐藏此着色器" : "隐藏此着色器",
							ImVec2(18.0f * ImGui::GetFontSize(), 0)))
						{
							if (is_hidden)
							{
								// 取消隐藏
								if (hidden_by_ann)
								{
									// 由注释隐藏：修改 .fx 文件中的注释并重载效果
									if (toggle_technique_hidden_annotation(effect.source_file, tech.name))
									{
										reload_effect_next_frame(effect.source_file.filename().u8string().c_str());
									}
								}
								if (hidden_by_user)
								{
									// 由用户隐藏：仅从列表中移除，不修改 .fx 文件
									s_user_hidden_techs.erase(
										std::remove(s_user_hidden_techs.begin(), s_user_hidden_techs.end(), tech.name),
										s_user_hidden_techs.end());
								}
							}
							else
							{
								// 隐藏：仅添加到用户隐藏列表，不修改 .fx 文件注释
								s_user_hidden_techs.push_back(tech.name);
							}
							ImGui::CloseCurrentPopup();
						}
					}

					// 组标签编辑（IME 对话框，菜单保持打开）
					{
						// 处理 IME 编辑完成结果（位于 popup 内，可合法调用 CloseCurrentPopup）
						if (s_group_ime_done &&
							s_group_ime_tech == tech.name &&
							s_group_ime_source == effect.source_file)
						{
							s_group_ime_done = false;
							s_group_ime_edit_active = false;

							std::string group_result;
							{
								std::lock_guard<std::mutex> lock(s_group_ime_mutex);
								group_result = s_group_ime_result;
							}

							if (is_valid_ui_group(group_result))
							{
								if (set_technique_ui_group_annotation(
									s_group_ime_source,
									s_group_ime_tech,
									group_result))
								{
									if (!is_loading())
									{
										// 查找效果文件
										for (size_t ei = 0; ei < _effects.size(); ++ei)
										{
											if (_effects[ei].source_file == s_group_ime_source)
											{
												// 设置展开与滚动目标，使新分组自动展开并定位到该着色器
												_focused_effect = ei;
												_effects_expanded_state = 3;  // 强制展开所有分组
												s_scroll_to_effect = ei;
												s_scroll_to_tech_name = s_group_ime_tech;  // 记录具体着色器名称

												// 延迟重载效果
												reload_effect_next_frame(_effects[ei].source_file.filename().u8string().c_str());
												break;
											}
										}
									}
								}
							}
							else if (!group_result.empty())
							{
								log::message(log::level::warning,
									"Invalid ui_group format: '%s' "
									"(valid examples: '基础>景深', "
									"'基础>景深;特效>模糊', "
									"'图形增强>反射;额外')",
									group_result.c_str());
							}

							// 编辑完成后关闭右键菜单
							ImGui::CloseCurrentPopup();
						}

						std::string group_str(get_localized_annotation(tech, "ui_group", _current_language));

						const float btn_w = 18.0f * ImGui::GetFontSize();

						if (group_str.empty())
						{
							if (ImGui::Button("组标签:(无)", ImVec2(btn_w, 0)))
							{
								if (!s_ime_active)
								{
									s_group_ime_edit_active = true;
									s_group_ime_tech = tech.name;
									s_group_ime_source = effect.source_file;

									// 用按钮矩形位置定位 IME 窗口，使其覆盖在按钮上
									const ImVec2 btn_min = ImGui::GetItemRectMin();
									HWND game_hwnd = static_cast<HWND>(get_hwnd());
									POINT pt = { (LONG)btn_min.x, (LONG)btn_min.y };
									ClientToScreen(game_hwnd, &pt);

									std::wstring font_path = !_font_path.empty()
										? _font_path.wstring()
										: (!_default_font_path.empty()
											? _default_font_path.wstring()
											: L"");

									open_ime_input_dialog(
										group_str.c_str(),
										pt.x, pt.y,
										(int)btn_w,
										(int)ImGui::GetFrameHeight(),
										font_path.empty() ? nullptr : font_path.c_str(),
										(int)(_font_size * _imgui_context->Style.FontScaleMain),
										ime_opaque_bg_from_u32(ImGui::GetColorU32(ImGuiCol_Button)),
										ime_text_color_from_style());

									// 不关闭右键菜单：IME 窗口为独立顶层窗口，覆盖在按钮之上
								}
							}
						}
						else
						{
							const std::string btn_label = "组标签:" + group_str;
							if (ImGui::Button(btn_label.c_str(), ImVec2(btn_w, 0)))
							{
								if (!s_ime_active)
								{
									s_group_ime_edit_active = true;
									s_group_ime_tech = tech.name;
									s_group_ime_source = effect.source_file;

									// 用按钮矩形位置定位 IME 窗口，使其覆盖在按钮上
									const ImVec2 btn_min = ImGui::GetItemRectMin();
									HWND game_hwnd = static_cast<HWND>(get_hwnd());
									POINT pt = { (LONG)btn_min.x, (LONG)btn_min.y };
									ClientToScreen(game_hwnd, &pt);

									std::wstring font_path = !_font_path.empty()
										? _font_path.wstring()
										: (!_default_font_path.empty()
											? _default_font_path.wstring()
											: L"");

									open_ime_input_dialog(
										group_str.c_str(),
										pt.x, pt.y,
										(int)btn_w,
										(int)ImGui::GetFrameHeight(),
										font_path.empty() ? nullptr : font_path.c_str(),
										(int)(_font_size * _imgui_context->Style.FontScaleMain),
										ime_opaque_bg_from_u32(ImGui::GetColorU32(ImGuiCol_Button)),
										ime_text_color_from_style());

									// 不关闭右键菜单：IME 窗口为独立顶层窗口，覆盖在按钮之上
								}
							}
						}

						ImGui::SetItemTooltip(
							"点击编辑组标签\n"
							"规范示例:\n"
							"  单组嵌套:       基础>景深\n"
							"  多组+嵌套混合:  基础>景深;特效>模糊\n"
							"  多个顶层组:     图形增强>反射;额外\n"
							"  留空可清除组标签");
					}
					ImGui::PopStyleVar();
					ImGui::PopStyleColor();
					ImGui::EndPopup();
				}

				// 拖拽判断：必须放在任何非交互式控件之前，确保引用的是 Checkbox 而非 TextColored
				if (ImGui::IsItemActive())
					_selected_technique = index;
				if (ImGui::IsItemClicked())
					_focused_effect = tech.effect_index;
				if (ImGui::IsItemHovered(ImGuiHoveredFlags_RectOnly | ImGuiHoveredFlags_AllowWhenDisabled))
					hovered_technique_index = index;

				// 搜索关键词高亮：保存复选框位置（编译耗时 TextColored 会改变 LastItem）
				const ImVec2 checkbox_item_min = ImGui::GetItemRectMin();
		// 仅在实际悬浮时才构造本地化提示文本，避免每帧为每行都做一次注解查找/字符串拼接
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
		if (const std::string_view tooltip = get_localized_annotation(tech, "ui_tooltip", _current_language);
			!tooltip.empty())
				{
					if (ImGui::BeginTooltip())
					{
						ImGui::TextUnformatted(tooltip.data(), tooltip.data() + tooltip.size());
						ImGui::EndTooltip();
					}
				}

				// 显示编译耗时
		// 编译耗时表为空时直接跳过，避免每行为查找而构造一次文件名字符串
		// 显示编译耗时（按效果索引读取缓存数组，免每帧构造文件名）
		if (s_show_time_stats && tech.effect_index < s_effect_compile_times_by_index.size())
		if (const float compile_time = s_effect_compile_times_by_index[tech.effect_index];
			compile_time > 0.0f)
			{
					const ImVec4 &win_bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
					const float luminance = win_bg.x * 0.299f + win_bg.y * 0.587f + win_bg.z * 0.114f;

					// 编译耗时着色阈值（秒）：低于 fast 显示绿色，低于 medium 显示黄色，否则红色
					constexpr float kCompileTimeFastThreshold = 0.1f;
					constexpr float kCompileTimeMediumThreshold = 0.5f;
					ImVec4 time_color;
					if (compile_time < kCompileTimeFastThreshold)
					{
						time_color = (luminance <= 0.5f)
							? ImVec4(0.4f, 0.9f, 0.4f, 1.0f)      // 深色：绿色
							: ImVec4(0.22f, 0.55f, 0.24f, 1.0f);   // 浅色：森林绿
					}
					else if (compile_time < kCompileTimeMediumThreshold)
					{
						time_color = (luminance <= 0.5f)
							? ImVec4(0.9f, 0.9f, 0.2f, 1.0f)       // 深色：黄色
							: ImVec4(0.92f, 0.50f, 0.06f, 1.0f);   // 浅色：暧橙
					}
					else
					{
						time_color = (luminance <= 0.5f)
							? ImVec4(1.0f, 0.3f, 0.3f, 1.0f)       // 深色：红色
							: ImVec4(0.83f, 0.18f, 0.13f, 1.0f);   // 浅色：深红
					}
					
					// 向上取整到2位小数 const float rounded_time = std::ceil(compile_time * 100.0f) / 100.0f;
					ImGui::SameLine();
					ImGui::TextColored(time_color, "耗时:%.3fs", compile_time);
				}

				ImGui::PopStyleColor();

		// 搜索关键词高亮：将每个正向关键词的全部匹配用高亮色重绘（遍历所有匹配，不再绘制背景色块）
		if (_effect_filter[0] != '\0')
		{
			const std::string_view label_view(label);
			const ImVec2 hl_base(
				checkbox_item_min.x + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x,
				checkbox_item_min.y + ImGui::GetStyle().FramePadding.y);
			ImDrawList *dl = ImGui::GetWindowDrawList();

			// 按空白拆分出所有正向关键词，逐个高亮其全部匹配
			std::string_view rest_h(_effect_filter);
			while (!rest_h.empty())
			{
				const size_t sp_h = rest_h.find_first_of(" \t");
				std::string_view term = rest_h.substr(0, sp_h);
				if (!term.empty() && term.front() != '!' && term.size() <= label_view.size())
				{
					size_t search_from = 0;
					while (search_from + term.size() <= label_view.size())
					{
						auto it = std::search(
							label_view.begin() + search_from, label_view.end(),
							term.begin(), term.end(),
							[](char c1, char c2) {
								return std::tolower(static_cast<unsigned char>(c1)) ==
									std::tolower(static_cast<unsigned char>(c2));
							});
						if (it == label_view.end())
							break;

						const size_t match_pos = static_cast<size_t>(std::distance(label_view.begin(), it));
						const float before_width = ImGui::CalcTextSize(label_view.data(), label_view.data() + match_pos).x;

						dl->AddText(
							ImVec2(hl_base.x + before_width, hl_base.y),
							IM_COL32(255, 200, 0, 255),
							label_view.data() + match_pos,
							label_view.data() + match_pos + term.size());

						search_from = match_pos + term.size();
					}
				}
				if (sp_h == std::string_view::npos)
					break;
				rest_h.remove_prefix(sp_h + 1);
			}
		}
		ImGui::EndDisabled();

    			}

			if (tech.toggle_key_data[0] != 0)
			{
				ImGui::SameLine(0, _imgui_context->Style.ItemInnerSpacing.x);
				ImGui::TextDisabled("%s", input::key_name(tech.toggle_key_data).c_str());
			}

			if (draw_border)
				ImGui::Separator();

			// 收集卡片背景信息（批量绘制）
			{
				float w = ImGui::GetContentRegionAvail().x;
				const ImVec2 bg_min(card_pos.x - 2, card_pos.y - 2);
				const ImVec2 bg_max(card_pos.x + w, card_pos.y + card_h);
				const bool hovered = ImGui::IsMouseHoveringRect(bg_min, bg_max);
				s_card_bg_rects.push_back({ bg_min, bg_max, hovered });
			}

			ImGui::PopID();

			if (modified)
			{
				if (_auto_save_preset)
					save_current_preset();
				else
					_preset_is_modified = true;
			}
		}
	}
	// Move the selected technique to the position of the mouse in the list
	if (_selected_technique < _technique_sorting.size() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
	{
		if (hovered_technique_index < _technique_sorting.size() && hovered_technique_index != _selected_technique)
		{
			std::vector<size_t> technique_indices = _technique_sorting;

			const auto move_technique = [this, &technique_indices](size_t from_index, size_t to_index) {
				if (to_index < from_index) // Up
					for (size_t i = from_index; to_index < i; --i)
						std::swap(technique_indices[i - 1], technique_indices[i]);
				else // Down
					for (size_t i = from_index; i < to_index; ++i)
						std::swap(technique_indices[i], technique_indices[i + 1]);
				};

			move_technique(_selected_technique, hovered_technique_index);

			// Pressing shift moves all techniques from the same effect file to the new location as well
			if (_imgui_context->IO.KeyShift)
			{
				for (size_t i = hovered_technique_index + 1, offset = 1; i < technique_indices.size(); ++i)
				{
					if (_techniques[technique_indices[i]].effect_index == _focused_effect)
					{
						if ((i - hovered_technique_index) > offset)
							move_technique(i, hovered_technique_index + offset);
						offset++;
					}
				}
				for (size_t i = hovered_technique_index - 1, offset = 0; i >= 0 && i != std::numeric_limits<size_t>::max(); --i)
				{
					if (_techniques[technique_indices[i]].effect_index == _focused_effect)
					{
						offset++;
						if ((hovered_technique_index - i) > offset)
							move_technique(i, hovered_technique_index - offset);
					}
				}
			}

			reorder_techniques(std::move(technique_indices));
			_selected_technique = hovered_technique_index;

			if (_auto_save_preset)
				save_current_preset();
			else
				_preset_is_modified = true;
		}
	}
	else
	{
		_selected_technique = std::numeric_limits<size_t>::max();
	}

	// 批量绘制卡片背景
	if (!s_card_bg_rects.empty())
	{
		ImDrawList *dl = ImGui::GetWindowDrawList();
		const ImVec4 win_bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
		const float luminance = win_bg.x * 0.299f + win_bg.y * 0.587f + win_bg.z * 0.114f;
		const bool is_light = luminance > 0.5f;

		// 预计算两种颜色（避免逐项计算 luminance 和颜色）
		const ImU32 col_normal = is_light
			? IM_COL32(0, 0, 0, 6)
			: IM_COL32(255, 255, 255, 6);
		const ImU32 col_hovered = is_light
			? IM_COL32(0, 0, 0, 12)
			: IM_COL32(255, 255, 255, 12);

		// #8 悬浮高亮缓动：逐帧向目标值逼近（每个卡片独立动画）
		static std::vector<float> s_card_anim;
		s_card_anim.resize(s_card_bg_rects.size());
		const float jt_speed = std::min(1.0f, ImGui::GetIO().DeltaTime * 12.0f);

		for (size_t jt_i = 0; jt_i < s_card_bg_rects.size(); ++jt_i)
		{
			const card_bg_rect &bg = s_card_bg_rects[jt_i];
			const float target = bg.hovered ? 1.0f : 0.0f;
			s_card_anim[jt_i] += (target - s_card_anim[jt_i]) * jt_speed;
			const float a = s_card_anim[jt_i];

			// 背景色在 普通/悬停 之间插值
			const ImU32 mixed = ImGui::ColorConvertFloat4ToU32(ImVec4(
				ImLerp((col_normal & 0xFF) / 255.0f, (col_hovered & 0xFF) / 255.0f, a),
				ImLerp((col_normal >> 8 & 0xFF) / 255.0f, (col_hovered >> 8 & 0xFF) / 255.0f, a),
				ImLerp((col_normal >> 16 & 0xFF) / 255.0f, (col_hovered >> 16 & 0xFF) / 255.0f, a),
				ImLerp((col_normal >> 24 & 0xFF) / 255.0f, (col_hovered >> 24 & 0xFF) / 255.0f, a)));
			dl->AddRectFilled(bg.min, bg.max, mixed, 4.0f);

		}

		s_card_bg_rects.clear();
	}

	// 在 draw_technique_editor 的末尾添加
	// 兜底清理：组标签 IME 被取消时，清除残留标志
	if (s_ime_is_group_edit && !s_ime_active)
	{
		s_ime_is_group_edit = false;
		s_group_ime_edit_active = false;
		{
			std::lock_guard<std::mutex> lock(s_ime_mutex);
			s_ime_result.clear();
		}
	}
	ImGui::PopStyleVar();  // 恢复 IndentSpacing

	ImGui::EndDisabled();
}

void reshade::runtime::open_code_editor(size_t effect_index, size_t permutation_index, const std::string &entry_point)
{
	assert(effect_index < _effects.size());

	const std::filesystem::path &path = _effects[effect_index].source_file;

	if (const auto it = std::find_if(_editors.begin(), _editors.end(),
		[effect_index, permutation_index, &path, &entry_point](const editor_instance &instance) {
			return instance.effect_index == effect_index && instance.permutation_index == permutation_index && instance.file_path == path && instance.generated && instance.entry_point_name == entry_point;
		});
		it != _editors.end())
	{
		it->selected = true;
		open_code_editor(*it);
	}
	else
	{
		editor_instance instance { effect_index, permutation_index, path, entry_point, true, true };
		open_code_editor(instance);
		_editors.push_back(std::move(instance));
	}
}
void reshade::runtime::open_code_editor(size_t effect_index, const std::filesystem::path &path)
{
	assert(effect_index < _effects.size());

	if (const auto it = std::find_if(_editors.begin(), _editors.end(),
		[effect_index, &path](const editor_instance &instance) {
			return instance.effect_index == effect_index && instance.file_path == path && !instance.generated;
		});
		it != _editors.end())
	{
		it->selected = true;
		open_code_editor(*it);
	}
	else
	{
		editor_instance instance { effect_index, std::numeric_limits<size_t>::max(), path, std::string(), true, false };
		open_code_editor(instance);
		_editors.push_back(std::move(instance));
	}
}
void reshade::runtime::open_code_editor(editor_instance &instance) const
{
	const effect &effect = _effects[instance.effect_index];

	if (instance.generated)
	{
		const effect::permutation &permutation = effect.permutations[instance.permutation_index];

		if (instance.entry_point_name.empty())
			instance.editor.set_text(permutation.generated_code);
		else
			instance.editor.set_text(permutation.assembly.at(instance.entry_point_name));
		instance.editor.set_readonly(true);
		return; // Errors only apply to the effect source, not generated code
	}

	// Only update text if there is no undo history (in which case it can be assumed that the text is already up-to-date)
	if (!instance.editor.is_modified() && !instance.editor.can_undo())
	{
		if (FILE *const file = _wfsopen(instance.file_path.c_str(), L"rb", SH_DENYWR))
		{
			fseek(file, 0, SEEK_END);
			const size_t file_size = ftell(file);
			fseek(file, 0, SEEK_SET);

			std::string text(file_size, '\0');
			fread(text.data(), 1, file_size, file);

			fclose(file);

			instance.editor.set_text(text);
			instance.editor.set_readonly(false);
		}
	}

	instance.editor.clear_errors();

	parse_errors(effect.errors,
		[&instance](const std::string_view file, int line, const std::string_view message) {
			// Ignore errors that aren't in the current source file
			if (file.empty() || file != instance.file_path.u8string())
				return;

			instance.editor.add_error(line, message, message.find("error") == std::string::npos);
		});
}
void reshade::runtime::draw_code_editor(editor_instance &instance)
{
	if (!instance.generated &&
		(ImGui::Button(ICON_FK_FLOPPY " " + _("Save"), ImVec2(ImGui::GetContentRegionAvail().x, 0)) ||
		(_input != nullptr && _input->is_key_pressed('S', true, false, false))))
	{
		// Write current editor text to file
		if (FILE *const file = _wfsopen(instance.file_path.c_str(), L"wb", SH_DENYWR))
		{
			const std::string text = instance.editor.get_text();
			fwrite(text.data(), 1, text.size(), file);
			fclose(file);
		}

		if (!is_loading() && instance.effect_index < _effects.size())
		{
			// Clear modified flag, so that errors are updated next frame (see 'update_effects')
			instance.editor.clear_modified();

			reload_effect(instance.effect_index);

			// Reloading an effect file invalidates all textures, but the statistics window may already have drawn references to those, so need to reset it
			if (ImGuiWindow *const statistics_window = ImGui::FindWindowByName("###statistics"))
				statistics_window->DrawList->CmdBuffer.clear();
		}
	}

	instance.editor.render("##editor", _editor_palette, false, _imgui_context->IO.Fonts->Fonts[_imgui_context->IO.Fonts->Fonts.Size - 1], _editor_font_size);

	// Disable keyboard shortcuts when the window is focused so they don't get triggered while editing text
	const bool is_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
	_ignore_shortcuts |= is_focused;

	// Disable keyboard navigation starting with next frame when editor is focused so that the Alt key can be used without it switching focus to the menu bar
	if (is_focused)
		_imgui_context->IO.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
	else // Enable navigation again if focus is lost
		_imgui_context->IO.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
}

bool reshade::runtime::init_imgui_resources()
{
	// Adjust default font size based on the vertical resolution
	if (float &font_scale = _imgui_context->Style.FontScaleMain; font_scale == 0.0f)
		font_scale = _height >= 2160 ? 2.0f : _height >= 1440 ? 1.5f : 1.0f;

	const bool has_combined_sampler_and_view = _device->check_capability(api::device_caps::sampler_with_resource_view);

	if (_imgui_sampler_state == 0)
	{
		api::sampler_desc sampler_desc = {};
		sampler_desc.filter = api::filter_mode::min_mag_mip_linear;
		sampler_desc.address_u = api::texture_address_mode::clamp;
		sampler_desc.address_v = api::texture_address_mode::clamp;
		sampler_desc.address_w = api::texture_address_mode::clamp;

		if (!_device->create_sampler(sampler_desc, &_imgui_sampler_state))
		{
			log::message(log::level::error, "Failed to create ImGui sampler object!");
			return false;
		}
	}

	if (_imgui_pipeline_layout == 0)
	{
		uint32_t num_layout_params = 0;
		api::pipeline_layout_param layout_params[3];

		if (has_combined_sampler_and_view)
		{
			layout_params[num_layout_params++] = api::descriptor_range { 0, 0, 0, 1, api::shader_stage::pixel, 1, api::descriptor_type::sampler_with_resource_view }; // s0
		}
		else
		{
			layout_params[num_layout_params++] = api::descriptor_range { 0, 0, 0, 1, api::shader_stage::pixel, 1, api::descriptor_type::sampler }; // s0
			layout_params[num_layout_params++] = api::descriptor_range { 0, 0, 0, 1, api::shader_stage::pixel, 1, api::descriptor_type::shader_resource_view }; // t0
		}

		layout_params[num_layout_params++] = api::constant_range { 0, 0, 0, 18, api::shader_stage::vertex | api::shader_stage::pixel }; // b0

		if (!_device->create_pipeline_layout(num_layout_params, layout_params, &_imgui_pipeline_layout))
		{
			log::message(log::level::error, "Failed to create ImGui pipeline layout!");
			return false;
		}
	}

	if (_imgui_pipeline != 0)
		return true;

	const resources::data_resource vs_res = resources::load_data_resource(
		_renderer_id >= 0x20000 ? IDR_IMGUI_VS_SPIRV :
		_renderer_id >= 0x10000 ? IDR_IMGUI_VS_GLSL :
		_renderer_id >= 0x0a000 ? IDR_IMGUI_VS_4_0 : IDR_IMGUI_VS_3_0);
	api::shader_desc vs_desc;
	vs_desc.code = vs_res.data;
	vs_desc.code_size = vs_res.data_size;

	const resources::data_resource ps_res = resources::load_data_resource(
		_renderer_id >= 0x20000 ? IDR_IMGUI_PS_SPIRV :
		_renderer_id >= 0x10000 ? IDR_IMGUI_PS_GLSL :
		_renderer_id >= 0x0a000 ? IDR_IMGUI_PS_4_0 : IDR_IMGUI_PS_3_0);
	api::shader_desc ps_desc;
	ps_desc.code = ps_res.data;
	ps_desc.code_size = ps_res.data_size;

	std::vector<api::pipeline_subobject> subobjects;
	subobjects.push_back({ api::pipeline_subobject_type::vertex_shader, 1, &vs_desc });
	subobjects.push_back({ api::pipeline_subobject_type::pixel_shader, 1, &ps_desc });

	const api::input_element input_layout[3] = {
		{ 0, "POSITION", 0, api::format::r32g32_float,   0, offsetof(ImDrawVert, pos), sizeof(ImDrawVert), 0 },
		{ 1, "TEXCOORD", 0, api::format::r32g32_float,   0, offsetof(ImDrawVert, uv), sizeof(ImDrawVert), 0 },
		{ 2, "COLOR",    0, api::format::r8g8b8a8_unorm, 0, offsetof(ImDrawVert, col), sizeof(ImDrawVert), 0 }
	};
	subobjects.push_back({ api::pipeline_subobject_type::input_layout, 3, (void *)input_layout });

	api::primitive_topology topology = api::primitive_topology::triangle_list;
	subobjects.push_back({ api::pipeline_subobject_type::primitive_topology, 1, &topology });

	api::blend_desc blend_state;
	blend_state.blend_enable[0] = true;
	blend_state.source_color_blend_factor[0] = api::blend_factor::source_alpha;
	blend_state.dest_color_blend_factor[0] = api::blend_factor::one_minus_source_alpha;
	blend_state.color_blend_op[0] = api::blend_op::add;
	blend_state.source_alpha_blend_factor[0] = api::blend_factor::one;
	blend_state.dest_alpha_blend_factor[0] = api::blend_factor::one_minus_source_alpha;
	blend_state.alpha_blend_op[0] = api::blend_op::add;
	blend_state.render_target_write_mask[0] = 0xF;
	subobjects.push_back({ api::pipeline_subobject_type::blend_state, 1, &blend_state });

	api::rasterizer_desc rasterizer_state;
	rasterizer_state.cull_mode = api::cull_mode::none;
	rasterizer_state.scissor_enable = true;
	subobjects.push_back({ api::pipeline_subobject_type::rasterizer_state, 1, &rasterizer_state });

	api::depth_stencil_desc depth_stencil_state;
	depth_stencil_state.depth_enable = false;
	depth_stencil_state.stencil_enable = false;
	subobjects.push_back({ api::pipeline_subobject_type::depth_stencil_state, 1, &depth_stencil_state });

	// Always choose non-sRGB format variant, since 'render_imgui_draw_data' is called with the non-sRGB render target (see 'draw_gui')
	api::format render_target_format = api::format_to_default_typed(_back_buffer_format, 0);
	subobjects.push_back({ api::pipeline_subobject_type::render_target_formats, 1, &render_target_format });

	if (!_device->create_pipeline(_imgui_pipeline_layout, static_cast<uint32_t>(subobjects.size()), subobjects.data(), &_imgui_pipeline))
	{
		log::message(log::level::error, "Failed to create ImGui pipeline!");
		return false;
	}

	return true;
}
void reshade::runtime::render_imgui_draw_data(api::command_list *cmd_list, ImDrawData *draw_data, api::resource_view rtv)
{
	assert(draw_data->Textures != nullptr);
	for (ImTextureData *const texture_data : *draw_data->Textures)
	{
		if (texture_data->Status == ImTextureStatus_OK)
			continue;

		if (texture_data->Status == ImTextureStatus_WantCreate)
		{
			assert(texture_data->GetTexID() == ImTextureID_Invalid);

			api::format format = api::format::unknown;
			switch (texture_data->Format)
			{
			case ImTextureFormat_RGBA32:
				format = api::format::r8g8b8a8_unorm;
				break;
			case ImTextureFormat_Alpha8:
				format = api::format::r8_unorm;
				break;
			}

			const api::subresource_data initial_data = { texture_data->GetPixels(), static_cast<uint32_t>(texture_data->GetPitch()), static_cast<uint32_t>(texture_data->GetSizeInBytes()) };

			api::resource imgui_tex;
			if (!_device->create_resource(
				api::resource_desc(texture_data->Width, texture_data->Height, 1, 1, format, 1, api::memory_heap::default_, api::resource_usage::shader_resource | api::resource_usage::copy_dest),
				&initial_data, api::resource_usage::shader_resource, &imgui_tex))
			{
				log::message(log::level::error, "Failed to create imgui texture resource!");

				texture_data->SetStatus(ImTextureStatus_Destroyed);
				continue;
			}

			api::resource_view imgui_srv;
			if (!_device->create_resource_view(imgui_tex, api::resource_usage::shader_resource, api::resource_view_desc(format), &imgui_srv))
			{
				log::message(log::level::error, "Failed to create imgui texture resource view!");

				_device->destroy_resource(imgui_tex);

				texture_data->SetStatus(ImTextureStatus_Destroyed);
				continue;
			}

			texture_data->SetTexID(imgui_srv.handle);
			texture_data->SetStatus(ImTextureStatus_OK);
			continue;
		}

		if (texture_data->Status == ImTextureStatus_WantUpdates)
		{
			const auto imgui_srv = api::resource_view { texture_data->GetTexID() };
			const auto imgui_tex = _device->get_resource_from_view(imgui_srv);

			cmd_list->barrier(imgui_tex, api::resource_usage::shader_resource, api::resource_usage::copy_dest);
			for (const ImTextureRect &update_rect : texture_data->Updates)
			{
				api::subresource_box box;
				box.left = update_rect.x;
				box.top = update_rect.y;
				box.front = 0;
				box.right = update_rect.x + update_rect.w;
				box.bottom = update_rect.y + update_rect.h;
				box.back = 1;

				cmd_list->update_texture_region(
					api::subresource_data { texture_data->GetPixelsAt(update_rect.x, update_rect.y), static_cast<uint32_t>(texture_data->GetPitch()), static_cast<uint32_t>(texture_data->GetSizeInBytes()) },
					imgui_tex,
					0,
					&box);
			}
			cmd_list->barrier(imgui_tex, api::resource_usage::copy_dest, api::resource_usage::shader_resource);

			texture_data->SetStatus(ImTextureStatus_OK);
			continue;
		}

		if (texture_data->Status == ImTextureStatus_WantDestroy && texture_data->UnusedFrames > 8)
		{
			const auto imgui_srv = api::resource_view { texture_data->GetTexID() };
			const auto imgui_tex = _device->get_resource_from_view(imgui_srv);

			_device->destroy_resource_view(imgui_srv);
			_device->destroy_resource(imgui_tex);

			texture_data->SetTexID(ImTextureID_Invalid);
			texture_data->SetStatus(ImTextureStatus_Destroyed);
			continue;
		}
	}

	// Need to multi-buffer vertex data so not to modify data below when the previous frame is still in flight
	const size_t buffer_index = _frame_count % (_renderer_id & 0x20000 ? 8 : 4);
	assert(buffer_index < std::size(_imgui_vertices));

	// Create and grow vertex/index buffers if needed
	if (_imgui_num_indices[buffer_index] < draw_data->TotalIdxCount)
	{
		if (_imgui_indices[buffer_index] != 0)
		{
			_graphics_queue->wait_idle(); // Be safe and ensure nothing still uses this buffer

			_device->destroy_resource(_imgui_indices[buffer_index]);
		}

		const int new_size = draw_data->TotalIdxCount + 10000;
		if (!_device->create_resource(api::resource_desc(new_size * sizeof(ImDrawIdx), api::memory_heap::upload, api::resource_usage::index_buffer), nullptr, api::resource_usage::cpu_access, &_imgui_indices[buffer_index]))
		{
			log::message(log::level::error, "Failed to create ImGui index buffer!");
			return;
		}

		_device->set_resource_name(_imgui_indices[buffer_index], "ImGui index buffer");

		_imgui_num_indices[buffer_index] = new_size;
	}
	if (_imgui_num_vertices[buffer_index] < draw_data->TotalVtxCount)
	{
		if (_imgui_vertices[buffer_index] != 0)
		{
			_graphics_queue->wait_idle();

			_device->destroy_resource(_imgui_vertices[buffer_index]);
		}

		const int new_size = draw_data->TotalVtxCount + 5000;
		if (!_device->create_resource(api::resource_desc(new_size * sizeof(ImDrawVert), api::memory_heap::upload, api::resource_usage::vertex_buffer), nullptr, api::resource_usage::cpu_access, &_imgui_vertices[buffer_index]))
		{
			log::message(log::level::error, "Failed to create ImGui vertex buffer!");
			return;
		}

		_device->set_resource_name(_imgui_vertices[buffer_index], "ImGui vertex buffer");

		_imgui_num_vertices[buffer_index] = new_size;
	}

#ifndef NDEBUG
	cmd_list->begin_debug_event("ReShade overlay");
#endif

	if (ImDrawIdx *idx_dst;
		_device->map_buffer_region(_imgui_indices[buffer_index], 0, UINT64_MAX, api::map_access::write_only, reinterpret_cast<void **>(&idx_dst)))
	{
		for (int n = 0; n < draw_data->CmdListsCount; ++n)
		{
			const ImDrawList *const draw_list = draw_data->CmdLists[n];
			std::memcpy(idx_dst, draw_list->IdxBuffer.Data, draw_list->IdxBuffer.Size * sizeof(ImDrawIdx));
			idx_dst += draw_list->IdxBuffer.Size;
		}

		_device->unmap_buffer_region(_imgui_indices[buffer_index]);
	}
	if (ImDrawVert *vtx_dst;
		_device->map_buffer_region(_imgui_vertices[buffer_index], 0, UINT64_MAX, api::map_access::write_only, reinterpret_cast<void **>(&vtx_dst)))
	{
		for (int n = 0; n < draw_data->CmdListsCount; ++n)
		{
			const ImDrawList *const draw_list = draw_data->CmdLists[n];
			std::memcpy(vtx_dst, draw_list->VtxBuffer.Data, draw_list->VtxBuffer.Size * sizeof(ImDrawVert));
			vtx_dst += draw_list->VtxBuffer.Size;
		}

		_device->unmap_buffer_region(_imgui_vertices[buffer_index]);
	}

	api::render_pass_render_target_desc render_target = {};
	render_target.view = rtv;

	cmd_list->begin_render_pass(1, &render_target, nullptr);

	// Setup render state
	cmd_list->bind_pipeline(api::pipeline_stage::all_graphics, _imgui_pipeline);

	cmd_list->bind_index_buffer(_imgui_indices[buffer_index], 0, sizeof(ImDrawIdx));
	cmd_list->bind_vertex_buffer(0, _imgui_vertices[buffer_index], 0, sizeof(ImDrawVert));

	const api::viewport viewport = { 0, 0, draw_data->DisplaySize.x, draw_data->DisplaySize.y, 0.0f, 1.0f };
	cmd_list->bind_viewports(0, 1, &viewport);

	// Setup orthographic projection matrix
	const bool flip_y = (_renderer_id & 0x10000) != 0 && !_is_vr;
	const bool adjust_half_pixel = _renderer_id < 0xa000; // Bake half-pixel offset into matrix in D3D9
	const bool depth_clip_zero_to_one = (_renderer_id & 0x10000) == 0;

	const struct {
		float ortho_projection[16];
		api::color_space color_space;
		float hdr_overlay_brightness;
	} push_constants = {
		{
			2.0f / draw_data->DisplaySize.x, 0.0f, 0.0f, 0.0f,
			0.0f, (flip_y ? 2.0f : -2.0f) / draw_data->DisplaySize.y, 0.0f, 0.0f,
			0.0f,                            0.0f, depth_clip_zero_to_one ? 0.5f : -1.0f, 0.0f,
							   -(2 * draw_data->DisplayPos.x + draw_data->DisplaySize.x + (adjust_half_pixel ? 1.0f : 0.0f)) / draw_data->DisplaySize.x,
			(flip_y ? -1 : 1) * (2 * draw_data->DisplayPos.y + draw_data->DisplaySize.y + (adjust_half_pixel ? 1.0f : 0.0f)) / draw_data->DisplaySize.y, depth_clip_zero_to_one ? 0.5f : 0.0f, 1.0f,
		},
		_hdr_overlay_overwrite_color_space != api::color_space::unknown ? _hdr_overlay_overwrite_color_space : _back_buffer_color_space,
		_hdr_overlay_brightness
	};

	const bool has_combined_sampler_and_view = _device->check_capability(api::device_caps::sampler_with_resource_view);

	cmd_list->push_constants(api::shader_stage::vertex | api::shader_stage::pixel, _imgui_pipeline_layout, has_combined_sampler_and_view ? 1 : 2, 0, (_renderer_id != 0x9000 ? sizeof(push_constants) : sizeof(push_constants.ortho_projection)) / 4, &push_constants);
	if (!has_combined_sampler_and_view)
		cmd_list->push_descriptors(api::shader_stage::pixel, _imgui_pipeline_layout, 0, api::descriptor_table_update { {}, 0, 0, 1, api::descriptor_type::sampler, &_imgui_sampler_state });

	int vtx_offset = 0, idx_offset = 0;
	for (int n = 0; n < draw_data->CmdListsCount; ++n)
	{
		const ImDrawList *const draw_list = draw_data->CmdLists[n];

		for (const ImDrawCmd &cmd : draw_list->CmdBuffer)
		{
			if (cmd.UserCallback != nullptr)
			{
				cmd.UserCallback(draw_list, &cmd);
				continue;
			}

			const api::rect scissor_rect = {
				static_cast<int32_t>(cmd.ClipRect.x - draw_data->DisplayPos.x),
				flip_y ? static_cast<int32_t>(_height - cmd.ClipRect.w + draw_data->DisplayPos.y) : static_cast<int32_t>(cmd.ClipRect.y - draw_data->DisplayPos.y),
				static_cast<int32_t>(cmd.ClipRect.z - draw_data->DisplayPos.x),
				flip_y ? static_cast<int32_t>(_height - cmd.ClipRect.y + draw_data->DisplayPos.y) : static_cast<int32_t>(cmd.ClipRect.w - draw_data->DisplayPos.y)
			};

			cmd_list->bind_scissor_rects(0, 1, &scissor_rect);

			const api::resource_view srv = { cmd.GetTexID() };
			if (has_combined_sampler_and_view)
			{
				api::sampler_with_resource_view sampler_and_view = { _imgui_sampler_state, srv };
				cmd_list->push_descriptors(api::shader_stage::pixel, _imgui_pipeline_layout, 0, api::descriptor_table_update { {}, 0, 0, 1, api::descriptor_type::sampler_with_resource_view, &sampler_and_view });
			}
			else
			{
				cmd_list->push_descriptors(api::shader_stage::pixel, _imgui_pipeline_layout, 1, api::descriptor_table_update { {}, 0, 0, 1, api::descriptor_type::shader_resource_view, &srv });
			}

			cmd_list->draw_indexed(cmd.ElemCount, 1, cmd.IdxOffset + idx_offset, cmd.VtxOffset + vtx_offset, 0);
		}

		idx_offset += draw_list->IdxBuffer.Size;
		vtx_offset += draw_list->VtxBuffer.Size;
	}

	cmd_list->end_render_pass();

#ifndef NDEBUG
	cmd_list->end_debug_event();
#endif
}
void reshade::runtime::destroy_imgui_resources()
{
	ImFontAtlas *const atlas = _imgui_context->IO.Fonts;
	atlas->Clear();

	// Have to rebuild font atlas next time it is used again, since it is being destroyed here
	_rebuild_font_atlas = true;

	for (ImTextureData *const texture_data : _imgui_context->PlatformIO.Textures)
	{
		if (texture_data->Status == ImTextureStatus_Destroyed || (texture_data->Status == ImTextureStatus_WantCreate && !texture_data->WantDestroyNextFrame))
			continue;

		assert(texture_data->RefCount == 1);

		const auto imgui_srv = api::resource_view { texture_data->GetTexID() };
		const auto imgui_tex = _device->get_resource_from_view(imgui_srv);

		_device->destroy_resource_view(imgui_srv);
		_device->destroy_resource(imgui_tex);

		texture_data->SetTexID(ImTextureID_Invalid);
		texture_data->SetStatus(ImTextureStatus_Destroyed);
	}

	// Remove texture from font atlas, since it was destroyed among all texture above
	atlas->TexList.clear_delete();
	atlas->TexData = nullptr;
	// Also remove from the platform texture list, so that the now deleted font atlas texture data is not accessed again
	_imgui_context->PlatformIO.Textures.clear();

	for (size_t i = 0; i < std::size(_imgui_vertices); ++i)
	{
		_device->destroy_resource(_imgui_indices[i]);
		_imgui_indices[i] = {};
		_imgui_num_indices[i] = 0;
		_device->destroy_resource(_imgui_vertices[i]);
		_imgui_vertices[i] = {};
		_imgui_num_vertices[i] = 0;
	}

	_device->destroy_sampler(_imgui_sampler_state);
	_imgui_sampler_state = {};
	_device->destroy_pipeline(_imgui_pipeline);
	_imgui_pipeline = {};
	_device->destroy_pipeline_layout(_imgui_pipeline_layout);
	_imgui_pipeline_layout = {};
	for (int i = 0; i < ImGuiMouseCursor_COUNT; ++i)
	{
		if (s_cursor_skins[i].loaded && s_cursor_skins[i].srv != 0)
		{
			_device->destroy_resource_view(s_cursor_skins[i].srv);
			_device->destroy_resource(s_cursor_skins[i].tex);
			s_cursor_skins[i] = {};
		}
	}

	s_skins_loaded_global = false;
	// 分别判断视图与纹理，避免视图创建失败时漏释放已创建的纹理
	if (s_logo_srv != 0)
	{
		_device->destroy_resource_view(s_logo_srv);
		s_logo_srv = {};
	}
	if (s_logo_tex != 0)
	{
		_device->destroy_resource(s_logo_tex);
		s_logo_tex = {};
	}
	if (s_logo_overlay_srv != 0)
	{
		_device->destroy_resource_view(s_logo_overlay_srv);
		s_logo_overlay_srv = {};
	}
	if (s_logo_overlay_tex != 0)
	{
		_device->destroy_resource(s_logo_overlay_tex);
		s_logo_overlay_tex = {};
	}
	if (s_bg_srv != 0)
	{
		_device->destroy_resource_view(s_bg_srv);
		s_bg_srv = {};
	}
	if (s_bg_tex != 0)
	{
		_device->destroy_resource(s_bg_tex);
		s_bg_tex = {};
	}
	s_logo_width = 0;
	s_logo_height = 0;
	s_logo_reveal_ready = false;

}

bool reshade::runtime::open_overlay(bool open, api::input_source source)
{
#if RESHADE_ADDON
	if (invoke_addon_event<addon_event::reshade_open_overlay>(this, open, source))
		return false;
#endif

	_show_overlay = open;

	if (open)
		_imgui_context->NavInputSource = static_cast<ImGuiInputSource>(source);

	return true;
}

#endif
