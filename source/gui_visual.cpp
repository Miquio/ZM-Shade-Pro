/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#if RESHADE_GUI

#include "gui_state.hpp"
#include "gui_helpers.hpp"
#include "dll_resources.hpp" // reshade::resources::load_data_resource + res/resource.h (IDR_LOGO 等)
#include "imgui.h"
#include "imgui_internal.h" // ImFormatString
#include "runtime.hpp"
#include <stb_image.h>
#include <windows.h>
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>
#include <algorithm>

// === 加载进度细分状态 ===
// （原 s_load_prev_completed / s_load_last_completed_file 为"最近完成文件"推断的死状态：
//   只被清空、从不被赋真实值，已删除；进度细分现仅依赖 total/remaining/elapsed）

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

// 汇总当前加载进度细分信息；供多处加载界面复用。
// total/remaining 来自 runtime，elapsed 为本次加载已用秒数。
std::string zm_build_load_detail(size_t total, size_t remaining, float elapsed)
{
	const size_t completed = total > remaining ? total - remaining : 0;
	const float eta = (completed > 0 && total > 0)
		? elapsed / static_cast<float>(completed) * static_cast<float>(total - completed)
		: 0.0f;
	char buf[256];
	ImFormatString(buf, sizeof(buf), "已完成 %zu/%zu (%.0f%%)  已用 %s  预计剩余 %s",
		completed, total, total > 0 ? 100.0f * static_cast<float>(completed) / static_cast<float>(total) : 0.0f,
		zm_format_duration(elapsed).c_str(), zm_format_duration(eta).c_str());
	return std::string(buf);
}


LRESULT CALLBACK cursor_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	// #11 拖放导入：先看是不是文件拖放消息（与光标无关，独立分支）
	if (zm_dropfiles_handle_message(hwnd, msg, wp, lp))
		return 0; // 已通过 DragFinish 释放 HDROP，无需再交给原窗口过程

	if (msg == WM_SETCURSOR && s_hide_system_cursor.load())
	{
		if (LOWORD(lp) == HTCLIENT)
		{
			SetCursor(nullptr);
			return TRUE;
		}
	}
	// 游戏消息线程会并发调用；替换窗口过程的瞬间原过程可能尚未写回，
	// 此时退回默认过程而不是把空指针交给 CallWindowProcW。
	const WNDPROC orig_proc = s_orig_wnd_proc.load();
	if (orig_proc == nullptr || orig_proc == cursor_wnd_proc)
		return DefWindowProcW(hwnd, msg, wp, lp);
	return CallWindowProcW(orig_proc, hwnd, msg, wp, lp);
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

void load_all_cursor_skins(reshade::api::device *device, reshade::api::command_queue *queue)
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
bool load_background_texture(reshade::api::device *device, reshade::api::command_queue *queue)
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
void draw_background_image_in_window()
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
bool load_logo_texture(reshade::api::device *device, reshade::api::command_queue *queue)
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


void draw_loading_logo(float progress, bool centered, const char *detail)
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

#endif // RESHADE_GUI
