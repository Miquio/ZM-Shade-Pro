/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

// ZM: 拖放导入（功能建议 #11）。
//
// 把文件直接拖到游戏窗口上：.fx/.fxh/.inc 进 Shaders 目录，图片进 Textures 目录，
// 然后由调用方触发一次效果重载。省掉「打开资源管理器 → 找到目录 → 复制 → 回游戏重载」。
//
// 消息来自窗口过程（游戏的消息线程），而消费发生在渲染线程（present 线程），
// 两者不保证是同一个线程，所以待处理队列用互斥量保护。

#include "gui_helpers.hpp"

// 拖放 API 都在 shellapi.h 里。本工程全局定义了 WIN32_LEAN_AND_MEAN
// （deps/Windows.props:7），windows.h 因此不会代为引入 shellapi.h，必须显式包含。
#include <windows.h>
#include <shellapi.h> // DragAcceptFiles, DragQueryFileW, DragFinish, HDROP

#include <atomic>
#include <fstream>
#include <mutex>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
	std::mutex s_drop_mutex;
	std::vector<std::filesystem::path> s_pending_drops;
	// 叠加层没打开时没人消费队列，加个上限避免长时间堆积
	constexpr size_t kMaxPendingDrops = 64;

	// DragAcceptFiles 会修改窗口扩展样式（WS_EX_ACCEPTFILES），内部同步发送
	// WM_STYLECHANGING/WM_STYLECHANGED 到窗口所属线程。渲染线程在 present 期间
	// 持有输入锁，而游戏消息线程在 PeekMessage/GetMessage 钩子里会等待该锁，
	// 直接在渲染线程调用会形成互相等待（首次打开面板时卡死）。
	// 因此改为投递私有窗口消息，让窗口过程在消息线程里调用 DragAcceptFiles。
	std::atomic<bool> s_drop_want_enabled { false };

	UINT drop_accept_message()
	{
		static const UINT message = RegisterWindowMessageW(L"ZMShadePro.DragAcceptFiles");
		return message;
	}

	// 扩展名小写化后再比较：Windows 上 .PNG / .Fx 都是合法写法
	std::string lowercase_extension(const std::filesystem::path &path)
	{
		std::string ext = path.extension().u8string();
		for (char &c : ext)
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
		return ext;
	}

	bool is_effect_file(const std::filesystem::path &path)
	{
		const std::string ext = lowercase_extension(path);
		return ext == ".fx" || ext == ".fxh" || ext == ".inc" ||
			ext == ".hlsl" || ext == ".hlsli" || ext == ".glsl";
	}

	bool is_texture_file(const std::filesystem::path &path)
	{
		const std::string ext = lowercase_extension(path);
		return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" ||
			ext == ".dds" || ext == ".tga" || ext == ".gif" || ext == ".webp";
	}

	// 在候选目录里挑第一个「存在且可写」的。
	// 全部不可写时返回空路径——调用方据此报错，而不是把文件塞到一个引擎根本不会扫描的目录里。
	std::filesystem::path pick_writable_directory(const std::vector<std::filesystem::path> &candidates, const std::filesystem::path &base_path)
	{
		for (const std::filesystem::path &candidate : candidates)
		{
			// 搜索路径通常以通配符 "**" 结尾（如 "...\Shaders\**"，表示递归扫描该目录），
			// 直接拿它当目录路径去 exists/create_directories 会去操作一个名字叫 "**" 的非法目录，
			// 在 Windows 上必然失败，导致「没有可写的效果目录」。这里去掉末尾通配符组件。
			std::filesystem::path stripped = candidate;
			if (stripped.filename() == L"**")
				stripped = stripped.parent_path();
			if (stripped.empty())
				continue;

			std::filesystem::path dir = stripped.is_absolute() ? stripped : (base_path / stripped);
			dir = dir.lexically_normal();

			std::error_code ec;
			if (!std::filesystem::exists(dir, ec))
				std::filesystem::create_directories(dir, ec);
			if (!std::filesystem::is_directory(dir, ec))
				continue;

			// 用一次真实写入确认可写（只读目录、被占用的目录都会在这里挡掉）
			const std::filesystem::path probe = dir / L".zm_drop_probe";
			if (std::ofstream probe_stream(probe, std::ios::binary); probe_stream)
			{
				probe_stream.close();
				std::filesystem::remove(probe, ec);
				return dir;
			}
		}

		return std::filesystem::path();
	}
}

void zm_dropfiles_enable(HWND hwnd)
{
	s_drop_want_enabled.store(true);
	if (hwnd != nullptr)
		PostMessageW(hwnd, drop_accept_message(), 1, 0);
}

void zm_dropfiles_disable(HWND hwnd)
{
	s_drop_want_enabled.store(false);
	if (hwnd != nullptr)
		PostMessageW(hwnd, drop_accept_message(), 0, 0);

	std::lock_guard<std::mutex> lock(s_drop_mutex);
	s_pending_drops.clear();
}

void zm_dropfiles_disable_sync(HWND hwnd)
{
	s_drop_want_enabled.store(false);
	if (hwnd != nullptr)
		DragAcceptFiles(hwnd, FALSE);

	std::lock_guard<std::mutex> lock(s_drop_mutex);
	s_pending_drops.clear();
}

bool zm_dropfiles_handle_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM)
{
	if (msg == drop_accept_message())
	{
		// 已在窗口所属的消息线程，此时调用 DragAcceptFiles 不会与输入锁互等
		DragAcceptFiles(hwnd, wp != 0 ? TRUE : FALSE);
		return true;
	}

	if (msg != WM_DROPFILES)
		return false;

	HDROP drop = reinterpret_cast<HDROP>(wp);

	std::vector<std::filesystem::path> files;
	const UINT file_count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
	for (UINT i = 0; i < file_count; ++i)
	{
		const UINT length = DragQueryFileW(drop, i, nullptr, 0);
		if (length == 0)
			continue;

		std::wstring buffer(static_cast<size_t>(length) + 1, L'\0');
		if (DragQueryFileW(drop, i, buffer.data(), length + 1) == 0)
			continue;
		buffer.resize(length);

		files.emplace_back(std::move(buffer));
	}

	DragFinish(drop);

	std::lock_guard<std::mutex> lock(s_drop_mutex);
	for (std::filesystem::path &file : files)
		s_pending_drops.push_back(std::move(file));
	if (s_pending_drops.size() > kMaxPendingDrops)
		s_pending_drops.erase(s_pending_drops.begin(), s_pending_drops.begin() + (s_pending_drops.size() - kMaxPendingDrops));

	return true;
}

std::vector<std::filesystem::path> zm_dropfiles_take()
{
	std::lock_guard<std::mutex> lock(s_drop_mutex);
	std::vector<std::filesystem::path> result;
	result.swap(s_pending_drops);
	return result;
}

bool zm_process_dropped_files(const std::vector<std::filesystem::path> &effect_search_paths, const std::vector<std::filesystem::path> &texture_search_paths, const std::filesystem::path &base_path, zm_drop_result &out)
{
	const std::vector<std::filesystem::path> dropped = zm_dropfiles_take();
	if (dropped.empty())
		return false;

	std::filesystem::path effect_dir;
	std::filesystem::path texture_dir;
	bool effect_dir_resolved = false;
	bool texture_dir_resolved = false;

	for (const std::filesystem::path &source : dropped)
	{
		std::error_code ec;
		if (!std::filesystem::is_regular_file(source, ec))
		{
			out.skipped++;
			continue;
		}

		const bool is_effect = is_effect_file(source);
		if (!is_effect && !is_texture_file(source))
		{
			out.skipped++;
			continue;
		}

		std::filesystem::path target_dir;
		if (is_effect)
		{
			if (!effect_dir_resolved)
			{
				effect_dir = pick_writable_directory(effect_search_paths, base_path);
				effect_dir_resolved = true;
				if (effect_dir.empty())
					out.last_error = "没有可写的效果目录（检查设置里的 Effect search paths）";
			}
			target_dir = effect_dir;
		}
		else
		{
			if (!texture_dir_resolved)
			{
				texture_dir = pick_writable_directory(texture_search_paths, base_path);
				texture_dir_resolved = true;
				if (texture_dir.empty())
					out.last_error = "没有可写的纹理目录（检查设置里的 Texture search paths）";
			}
			target_dir = texture_dir;
		}

		if (target_dir.empty())
		{
			out.skipped++;
			continue;
		}

		const std::filesystem::path target = target_dir / source.filename();

		// 拖的正好是目标目录里的同一个文件时不复制（否则会因为自拷贝失败而报错）
		if (source.lexically_normal() == target.lexically_normal())
		{
			out.skipped++;
			continue;
		}

		std::filesystem::copy_file(source, target, std::filesystem::copy_options::overwrite_existing, ec);
		if (ec)
		{
			out.last_error = ec.message();
			out.skipped++;
			continue;
		}

		out.target_directory = target_dir.u8string();
		if (is_effect)
			out.effects_copied++;
		else
			out.textures_copied++;
	}

	return out.effects_copied != 0 || out.textures_copied != 0;
}
