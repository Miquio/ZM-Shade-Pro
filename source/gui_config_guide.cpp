/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#if RESHADE_GUI

#include "gui_state.hpp"
#include "gui_helpers.hpp"
#include "dll_log.hpp"
#include "ini_file.hpp" // get_config_guide_path / g_reshade_base_path / g_target_executable_path
// g_reshade_dll_path 定义在 dll_main.cpp（上游同步后 runtime_internal.hpp 已更名为 runtime_effect.hpp）
extern std::filesystem::path g_reshade_dll_path;
#include <windows.h>
#include <filesystem>
#include <string>

// 定义在 dll_main.cpp：非简单拼接的路径解析（支持引号/相对路径解析）。
extern bool resolve_path(std::filesystem::path &path, std::error_code &ec, const std::filesystem::path &base);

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


/// 将配置模式与自定义路径写回引导文件，并在写完后回读确认。
/// 文件只保留 'ConfigMode' 与 'BasePath' 两个键，不写任何注释行：'ini_file::save' 会整体重写文件并丢弃注释，
/// 因此模式语义的说明由设置页控件文案、tooltip 与启动日志承担，不再依赖文件内文字。
/// 写入后立刻用独立实例回读：一旦写入失败，就在当次会话以 error 日志暴露，而不是留到下次启动变成无声的不加载。
bool save_config_guide_file(int mode, const std::filesystem::path &base_path)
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

/// 首次进入设置页时从引导文件读取状态（仅在 s_config_mode < 0 时调用）。
void load_config_guide_state()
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
std::filesystem::path resolve_config_mode_base_path(int mode, const std::filesystem::path &base_path)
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
void seed_config_ini_for_mode(int mode, const std::filesystem::path &base_path)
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

#endif // RESHADE_GUI
