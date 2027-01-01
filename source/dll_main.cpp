/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "version.h"
#include "dll_log.hpp"
#include "ini_file.hpp"
#include "hook_manager.hpp"
#include "addon_manager.hpp"
#include <Windows.h>
#include <Psapi.h>
#include <delayimp.h> // Delay-load helpers

// Export special symbol to identify modules as ReShade instances
extern "C" __declspec(dllexport) const char *ReShadeVersion = VERSION_STRING_PRODUCT;

HANDLE g_exit_event = nullptr;
HMODULE g_module_handle = nullptr;
std::filesystem::path g_reshade_dll_path;
std::filesystem::path g_reshade_base_path;
std::filesystem::path g_target_executable_path;

extern bool resolve_path(std::filesystem::path &path, std::error_code &ec, const std::filesystem::path &base);

/// <summary>
/// Checks whether the current application is an UWP app.
/// </summary>
bool is_uwp_app()
{
	const auto GetCurrentPackageFullName = reinterpret_cast<LONG(WINAPI *)(UINT32 *, PWSTR)>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentPackageFullName"));
	if (GetCurrentPackageFullName == nullptr)
		return false;
	// This will return APPMODEL_ERROR_NO_PACKAGE if not a packaged UWP app
	UINT32 length = 0;
	return GetCurrentPackageFullName(&length, nullptr) == ERROR_INSUFFICIENT_BUFFER;
}

/// <summary>
/// Checks whether the current operating system is Windows 7 or earlier.
/// </summary>
bool is_windows7()
{
	ULONGLONG condition = 0;
	VER_SET_CONDITION(condition, VER_MAJORVERSION, VER_LESS_EQUAL);
	VER_SET_CONDITION(condition, VER_MINORVERSION, VER_LESS_EQUAL);

	OSVERSIONINFOEX verinfo_windows7 = { sizeof(verinfo_windows7), 6, 1 };
	return VerifyVersionInfo(&verinfo_windows7, VER_MAJORVERSION | VER_MINORVERSION, condition) != FALSE;
}

/// <summary>
/// Configuration location mode read while resolving the base path (-1 when the guide file is absent).
/// Read once while resolving the base path, so that 'DllMain' can inspect it without another file read under the loader lock
/// and the effect runtime can seed a configuration file for a freshly selected directory.
/// Mode 0 follows the game directory (official default), 1 follows the DLL directory and 2 uses the explicit 'BasePath' entry.
/// </summary>
int g_configured_base_path_mode = -1;


// Guide file state observed by the last 'get_base_path' call, consumed by 'DllMain' without another file read
config_guide_state g_config_guide_state = config_guide_state::absent;

/// <summary>
/// Path to the configuration guide file ('ReShadePath.ini').
/// Always located next to the target executable, independent of 'ConfigMode', so it stays findable no matter which configuration
/// location the user selects. Both the lookup in 'get_base_path' and the write in the overlay settings go through this function,
/// so the location that is read can never diverge from the location that is written.
/// </summary>
std::filesystem::path get_config_guide_path()
{
	return g_target_executable_path.parent_path() / L"ReShadePath.ini";
}

/// <summary>
/// Minimal read-only parser used as a fallback when 'ini_file' cannot read the guide file.
/// Handles UTF-8 with BOM, UTF-16LE/BE with BOM and BOM-less UTF-16LE, which all look perfectly normal in a text editor
/// but make every byte-wise ini parser miss the section and key names.
/// Only ever reads, never writes, because this runs inside 'DllMain' (no file writes allowed under the loader lock).
/// </summary>
static bool read_guide_values(const std::filesystem::path &path, int &mode, std::string &base_path)
{
	const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;

	std::string raw;
	LARGE_INTEGER file_size = {};
	if (GetFileSizeEx(file, &file_size) && file_size.QuadPart > 0 && file_size.QuadPart <= 1024 * 1024)
	{
		raw.resize(static_cast<size_t>(file_size.QuadPart));
		DWORD read = 0;
		if (!ReadFile(file, raw.data(), static_cast<DWORD>(raw.size()), &read, nullptr))
			raw.clear();
		else
			raw.resize(read);
	}
	CloseHandle(file);

	if (raw.empty())
		return false;

	const auto utf16_to_utf8 = [](const char *data, size_t bytes) -> std::string {
		const std::wstring wide(reinterpret_cast<const wchar_t *>(data), bytes / sizeof(wchar_t));
		if (wide.empty())
			return {};
		const int length = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
		if (length <= 0)
			return {};
		std::string utf8(static_cast<size_t>(length), '\0');
		WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), length, nullptr, nullptr);
		return utf8;
	};

	const auto byte_at = [&raw](size_t index) { return static_cast<unsigned char>(raw[index]); };

	// Normalize to UTF-8 text first, so that the line parsing below is encoding independent
	std::string text;
	if (raw.size() >= 2 && byte_at(0) == 0xFF && byte_at(1) == 0xFE)
	{
		text = utf16_to_utf8(raw.data() + 2, raw.size() - 2);
	}
	else if (raw.size() >= 2 && byte_at(0) == 0xFE && byte_at(1) == 0xFF)
	{
		std::string swapped(raw, 2, std::string::npos);
		for (size_t i = 0; i + 1 < swapped.size(); i += 2)
			std::swap(swapped[i], swapped[i + 1]);
		text = utf16_to_utf8(swapped.data(), swapped.size());
	}
	else if (raw.size() >= 3 && byte_at(0) == 0xEF && byte_at(1) == 0xBB && byte_at(2) == 0xBF)
	{
		text.assign(raw, 3, std::string::npos);
	}
	else if (raw.size() >= 4 && byte_at(1) == 0x00 && byte_at(3) == 0x00)
	{
		text = utf16_to_utf8(raw.data(), raw.size()); // BOM-less UTF-16LE
	}
	else
	{
		text = raw;
	}

	const auto parse_int = [](std::string_view value) {
		int result = 0;
		bool negative = false;
		size_t index = 0;
		if (index < value.size() && (value[index] == '+' || value[index] == '-'))
			negative = value[index++] == '-';
		for (; index < value.size() && value[index] >= '0' && value[index] <= '9'; ++index)
			result = result * 10 + (value[index] - '0');
		return negative ? -result : result;
	};

	std::string section;
	bool found_mode = false;
	size_t offset = 0;
	while (offset < text.size())
	{
		size_t line_end = text.find('\n', offset);
		if (line_end == std::string::npos)
			line_end = text.size();

		std::string line = text.substr(offset, line_end - offset);
		offset = line_end + 1;
		if (!line.empty() && line.back() == '\r')
			line.pop_back();

		const std::string_view trimmed = trim(std::string_view(line));
		if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#' || trimmed[0] == '/')
			continue;

		if (trimmed[0] == '[')
		{
			section = std::string(trim(trimmed.substr(0, trimmed.find(']'))));
			continue;
		}

		const size_t assign_index = trimmed.find('=');
		if (assign_index == std::string_view::npos)
			continue;

		const std::string_view key = trim(trimmed.substr(0, assign_index));
		const std::string_view value = trim(trimmed.substr(assign_index + 1));

		if (section != "General")
			continue;

		if (key == "ConfigMode")
		{
			mode = parse_int(value);
			found_mode = true;
		}
		else if (key == "BasePath")
		{
			base_path = std::string(value);
		}
	}

	return found_mode;
}

/// <summary>
/// Returns the path that should be used as base for relative paths, together with the mode and guide file state
/// that produced it.
/// </summary>
base_path_resolution get_base_path(bool default_to_target_executable_path = false)
{
	const std::filesystem::path reshade_dll_parent_path = g_reshade_dll_path.parent_path();
	const std::filesystem::path target_executable_parent_path = g_target_executable_path.parent_path();

	std::error_code ec;
	base_path_resolution resolution;

	// The guide file next to the target executable carries the configuration location the user explicitly selected in the overlay
	// settings and has highest priority. It is constructed directly here (same level as the 'INSTALL.BasePath' lookup below) instead
	// of going through the global config, which itself depends on the base path.
	// A guide file left next to the DLL by an older build is only read as a fallback, so existing setups keep working; it is never deleted.
	for (const std::filesystem::path &guide_path : { get_config_guide_path(), reshade_dll_parent_path / L"ReShadePath.ini" })
	{
		if (!std::filesystem::exists(guide_path, ec))
			continue;

		int config_mode = 0;
		std::string guide_base_path;
		bool mode_read = false;

		{
			const reshade::ini_file guide(guide_path);
			mode_read = guide.get("General", "ConfigMode", config_mode);
			if (mode_read)
				guide.get("General", "BasePath", guide_base_path);
		}

		// Second chance for files a text editor saved as UTF-16 or with a BOM: same read, encoding normalized in memory
		if (!mode_read)
			mode_read = read_guide_values(guide_path, config_mode, guide_base_path);

		if (!mode_read)
		{
			// File is there, but unusable. Kept distinct from 'absent' so that loading is not refused over it.
			resolution.guide = config_guide_state::unreadable;
			break;
		}

		resolution.guide = config_guide_state::valid;
		resolution.mode = config_mode;

		// Portable mode: configuration files live next to the DLL instead of in the game directory
		if (config_mode == 1)
		{
			resolution.base = reshade_dll_parent_path;
			return resolution;
		}

		// Custom mode: resolve the configured directory relative to the DLL directory, like all other relative paths in ReShade
		// An invalid or missing directory falls through to the default logic below, so loading is never aborted.
		// The mode value is deliberately kept in the result, so the log can tell "nothing configured" apart from "configuration invalid".
		if (config_mode == 2)
		{
			if (!guide_base_path.empty())
			{
				std::error_code path_ec;
				std::filesystem::path custom_path = std::filesystem::u8path(guide_base_path);
				if (resolve_path(custom_path, path_ec, reshade_dll_parent_path) && std::filesystem::is_directory(custom_path, path_ec))
				{
					resolution.base = custom_path;
					return resolution;
				}
			}
			break;
		}

		break; // Mode 0: continue with the official logic below
	}

	// Cannot use global config here yet, since it uses base path for look up, so look at config file next to target executable instead
	std::filesystem::path path_override;
	if (reshade::ini_file(target_executable_parent_path / L"ReShade.ini").get("INSTALL", "BasePath", path_override) &&
		resolve_path(path_override, ec, reshade_dll_parent_path) && std::filesystem::is_directory(path_override, ec))
	{
		resolution.base = path_override;
		return resolution;
	}

	WCHAR buf[4096];
	path_override.assign(buf, buf + GetEnvironmentVariableW(L"RESHADE_BASE_PATH_OVERRIDE", buf, ARRAYSIZE(buf)));
	if (resolve_path(path_override, ec, reshade_dll_parent_path) && std::filesystem::is_directory(path_override, ec))
	{
		resolution.base = path_override;
		return resolution;
	}

	resolution.base = default_to_target_executable_path ? target_executable_parent_path : reshade_dll_parent_path;
	return resolution;
}
/// <summary>
/// Returns the path to the Windows System32 directory.
/// </summary>
std::filesystem::path get_system_path()
{
	WCHAR buf[4096];
	return std::filesystem::path(buf, buf + GetSystemDirectoryW(buf, ARRAYSIZE(buf)));
}

/// <summary>
/// Returns the path to the module file identified by the specified <paramref name="module"/> handle.
/// </summary>
std::filesystem::path get_module_path(HMODULE module)
{
	WCHAR buf[4096];
	return std::filesystem::path(buf, buf + GetModuleFileNameW(module, buf, ARRAYSIZE(buf)));
}

#ifndef RESHADE_TEST_APPLICATION

#ifndef NDEBUG
#include <DbgHelp.h>

static PVOID s_exception_handler_handle = nullptr;
#endif

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID lpReserved)
{
	switch (fdwReason)
	{
	case DLL_PROCESS_ATTACH:
		{
			// Do NOT call 'DisableThreadLibraryCalls', since we are linking against the static CRT, which requires the thread notifications to work properly
			// It does not do anything when static TLS is used anyway, which is the case (see https://docs.microsoft.com/windows/win32/api/libloaderapi/nf-libloaderapi-disablethreadlibrarycalls)
			g_module_handle = hModule;
			g_reshade_dll_path = get_module_path(hModule);
			g_target_executable_path = get_module_path(nullptr);

			const std::filesystem::path module_name = g_reshade_dll_path.stem();

			const bool is_d3d = _wcsnicmp(module_name.c_str(), L"d3d", 3) == 0;
			const bool is_ddraw = _wcsicmp(module_name.c_str(), L"ddraw") == 0;
			const bool is_dxgi = _wcsicmp(module_name.c_str(), L"dxgi") == 0;
			const bool is_opengl = _wcsicmp(module_name.c_str(), L"opengl32") == 0;
			const bool is_dinput = _wcsnicmp(module_name.c_str(), L"dinput", 6) == 0;
			const bool is_asi = g_reshade_dll_path.extension() == L".asi";

			// UWP apps do not have write access to the application directory, so never default the base path to it for them
			const bool default_base_to_target_executable_path = !is_d3d && !is_ddraw && !is_dxgi && !is_opengl && !is_dinput && !is_asi && !is_uwp_app();

			// Path, mode and guide file state are returned as one value, so they cannot drift apart:
			// a multi-exit function assigning each of them separately is what produced "base path already switched,
			// but the recorded mode still reads zero" and, through the loading check below, a silently missing ReShade.
			const base_path_resolution resolution = get_base_path(default_base_to_target_executable_path);
			g_reshade_base_path = resolution.base;
			// Keep the established '-1 means no guide file' semantics for the remaining consumers
			g_configured_base_path_mode = resolution.guide == config_guide_state::absent ? -1 : resolution.mode;
			g_config_guide_state = resolution.guide;

			const reshade::ini_file &config = reshade::global_config();

			// A present guide file means the user explicitly stated that ReShade is meant to run for this application.
			// The official rule below ("only load when a configuration file exists") is premised on nobody having configured
			// the application yet, which a guide file contradicts. Gating on "mode greater than zero" instead silently
			// reclassified a present but unparsable guide file as "not configured", and the 'INSTALL.BasePath' lookup could
			// then redirect the base path to a directory without a 'ReShade.ini', making 'LoadLibrary' fail with no log at all
			// in release builds. Worst case now is a fallback to the default location, never a missing product.
			const bool guide_file_present = g_config_guide_state != config_guide_state::absent;

			// When ReShade is not loaded by proxy, only actually load when a configuration file exists for the target executable
			// This e.g. prevents loading the implicit Vulkan layer when not explicitly enabled for an application
			if (default_base_to_target_executable_path && !guide_file_present && !GetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", nullptr, 0))
			{
#ifndef NDEBUG
				// Avoid loading in the ReShade test application
				if (g_target_executable_path.filename() ==
#ifndef _WIN64
						L"ReShade32.exe"
#else
						L"ReShade64.exe"
#endif
						)
				{
					return FALSE;
				}
#endif

				std::error_code ec;
				if (!std::filesystem::exists(config.path(), ec))
				{
#ifndef NDEBUG
					// Log was not yet opened at this point, so this only writes to debug output
					reshade::log::message(reshade::log::level::warning, "ReShade was not enabled for '%s'! Aborting initialization ...", g_target_executable_path.u8string().c_str());
#endif
					return FALSE; // Make the 'LoadLibrary' call that loaded this instance fail
				}
			}

			if (config.get("INSTALL", "Logging") || (!config.has("INSTALL", "Logging") && !GetEnvironmentVariableW(L"RESHADE_DISABLE_LOGGING", nullptr, 0)))
			{
				std::filesystem::path log_path = config.path();
				log_path.replace_extension(L".log");

				std::error_code ec;
				if (!reshade::log::open_log_file(log_path, ec))
				{
					// Try a different file if the default failed to open (e.g. because currently in use by another ReShade instance)
					for (int log_index = 0; log_index < 10 && std::filesystem::exists(log_path, ec); ++log_index)
					{
						log_path.replace_extension(L".log" + std::to_wstring(log_index + 1));

						if (reshade::log::open_log_file(log_path, ec))
							break;
					}

#ifndef NDEBUG
					if (ec)
						reshade::log::message(reshade::log::level::error, "Opening the ReShade log file failed with error code %d.", ec.value());
#endif
				}
			}

			// 诊断：确认配置根路径与引导文件的实际解析结果
			{
				std::error_code diag_ec;
				reshade::log::message(reshade::log::level::info,
"Configuration base path is '%s' (guide file: %s, mode: %d [%s], configuration file exists: %s).",
					g_reshade_base_path.u8string().c_str(),
					g_config_guide_state == config_guide_state::valid ? "valid" :
					g_config_guide_state == config_guide_state::unreadable ? "unreadable, fell back to default" : "absent",
					g_configured_base_path_mode,
					g_configured_base_path_mode < 0 ? "no explicit configuration" :
					g_configured_base_path_mode == 0 ? "follow game directory" :
					g_configured_base_path_mode == 1 ? "follow DLL directory" : "custom path",
					std::filesystem::exists(config.path(), diag_ec) ? "yes" : "no");
			}

			reshade::log::message(reshade::log::level::info,
				"Initializing crosire's ReShade version '" VERSION_STRING_FILE "' "
#ifndef _WIN64
				"(32-bit) "
#else
				"(64-bit) "
#endif
				"loaded from '%s' into '%s' (0x%X) ...",
				g_reshade_dll_path.u8string().c_str(),
#ifndef NDEBUG
				static_cast<const char *>(GetCommandLineA()),
#else
				// Do not log full command-line in release builds, since it may contain sensitive information like authentication tokens
				g_target_executable_path.u8string().c_str(),
#endif
				static_cast<unsigned int>(std::hash<std::string>()(g_target_executable_path.stem().u8string()) & 0xFFFFFFFF));

			// Check if another ReShade instance was already loaded into the process
			if (HMODULE modules[1024]; K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &fdwReason)) // Use kernel32 variant which is available in DllMain
			{
				// Skip first module (the main application module)
				for (DWORD i = 1; i < std::min<DWORD>(fdwReason / sizeof(HMODULE), std::size(modules)); ++i)
				{
					if (modules[i] != hModule && GetProcAddress(modules[i], "ReShadeVersion") != nullptr)
					{
						reshade::log::message(reshade::log::level::warning, "Another ReShade instance was already loaded from '%s'! Aborting initialization ...", get_module_path(modules[i]).u8string().c_str());
						return FALSE; // Make the 'LoadLibrary' call that loaded this instance fail
					}
				}
			}

#ifndef NDEBUG
			if (config.get("INSTALL", "DumpExceptions"))
			{
				// Load debug helper library as soon as possible, so that it is later available when an exception is handled
				CreateThread(nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(&LoadLibraryW), const_cast<LPVOID>(static_cast<LPCVOID>(L"dbghelp.dll")), 0, nullptr);

				s_exception_handler_handle = AddVectoredExceptionHandler(1, [](PEXCEPTION_POINTERS ex) -> LONG {
					// Ignore debugging and some common language exceptions
					if (const DWORD code = ex->ExceptionRecord->ExceptionCode;
						code == CONTROL_C_EXIT || code == 0x406D1388 /* SetThreadName */ ||
						code == DBG_PRINTEXCEPTION_C || code == DBG_PRINTEXCEPTION_WIDE_C || code == STATUS_BREAKPOINT ||
						code == 0xE0434352 /* CLR exception */ ||
						code == 0xE06D7363 /* Visual C++ exception */ ||
						((code ^ 0xE24C4A00) <= 0xFF) /* LuaJIT exception */)
						goto continue_search;

					// Create dump with exception information for the first 100 occurrences
					if (static unsigned int dump_index = 0; dump_index < 100)
					{
						const auto dbghelp_module = GetModuleHandleW(L"dbghelp.dll");
						if (dbghelp_module == nullptr)
							goto continue_search;

						const auto dbghelp_write_dump = reinterpret_cast<BOOL(WINAPI *)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION)>(
							GetProcAddress(dbghelp_module, "MiniDumpWriteDump"));
						if (dbghelp_write_dump == nullptr)
							goto continue_search;

						char dump_name[] = "exception_00.dmp";
						dump_name[10] = '0' + static_cast<char>(dump_index / 10);
						dump_name[11] = '0' + static_cast<char>(dump_index % 10);

						const HANDLE file = CreateFileA(dump_name, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
						if (file == INVALID_HANDLE_VALUE)
							goto continue_search;

						MINIDUMP_EXCEPTION_INFORMATION info;
						info.ThreadId = GetCurrentThreadId();
						info.ExceptionPointers = ex;
						info.ClientPointers = TRUE;

						if (dbghelp_write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, MiniDumpNormal, &info, nullptr, nullptr))
							dump_index++;
						else
							reshade::log::message(reshade::log::level::error, "Failed to write minidump!");

						CloseHandle(file);
					}

				continue_search:
					return EXCEPTION_CONTINUE_SEARCH;
				});
			}
#endif

			if (config.get("INSTALL", "PreventUnloading"))
			{
				GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(hModule), &hModule);
			}

			// Register modules to hook
			{
				std::filesystem::path export_module_path;
				if (config.get("PROXY", "EnableProxyLibrary") &&
					config.get("PROXY", "ProxyLibrary", export_module_path))
				{
					reshade::hooks::register_export_module(g_reshade_base_path / export_module_path);
				}

				if (!GetEnvironmentVariableW(L"RESHADE_DISABLE_INPUT_HOOK", nullptr, 0))
				{
					g_exit_event = CreateEvent(nullptr, TRUE, FALSE, nullptr);

					reshade::hooks::register_module(L"user32.dll");

					reshade::hooks::register_module(get_system_path() / L"dinput.dll");
					reshade::hooks::register_module(get_system_path() / L"dinput8.dll");
				}

#if RESHADE_ADDON == 1
				if (!GetEnvironmentVariableW(L"RESHADE_DISABLE_NETWORK_HOOK", nullptr, 0))
				{
					reshade::hooks::register_module(L"ws2_32.dll");
				}
				else
				{
					// Disable network hooks when requested through an environment variable and always disable add-ons in that case
					extern volatile long g_network_traffic;
					g_network_traffic = std::numeric_limits<long>::max(); // Special value to indicate that add-ons should never be enabled
					reshade::addon_enabled = false;
				}
#endif

				if (!GetEnvironmentVariableW(L"RESHADE_DISABLE_GRAPHICS_HOOK", nullptr, 0))
				{
					// Can optionally hook the graphics entry points exported by NVIDIA Streamline, instead of the system ones, to have ReShade apply before Streamline
					// This does not work when module is called dxgi.dll though, as Streamline would then load the ReShade module itself again to continue its call chain
					const bool streamline = !is_d3d && !is_dxgi && config.get("INSTALL", "HookStreamline");
					if (streamline)
					{
						reshade::hooks::register_module(L"sl.interposer.dll");
					}

					const auto get_target_path = [](bool any, const wchar_t *dll) { return any ? dll : get_system_path() / dll; };

					// Only register DirectX hooks when module is not called opengl32.dll
					if ((!is_opengl && !streamline) || config.get("INSTALL", "HookDirectX"))
					{
						// Register DirectDraw module in case it was used to load ReShade (but ignore otherwise)
						if (_wcsicmp(module_name.c_str(), L"ddraw") == 0)
							reshade::hooks::register_module(get_system_path() / L"ddraw.dll");

						reshade::hooks::register_module(get_system_path() / L"d2d1.dll");
						reshade::hooks::register_module(get_system_path() / L"d3d9.dll");

						reshade::hooks::register_module(get_target_path(!export_module_path.empty() && is_dxgi, L"d3d10.dll"));
						reshade::hooks::register_module(get_target_path(!export_module_path.empty() && is_dxgi, L"d3d10_1.dll"));
						reshade::hooks::register_module(get_target_path(!export_module_path.empty() && is_dxgi, L"d3d11.dll"));

						// On Windows 7 the d3d12on7 module is not in the system path, so register to hook any d3d12.dll loaded instead
						reshade::hooks::register_module(get_target_path(is_windows7() && _wcsicmp(module_name.c_str(), L"d3d12") != 0 || (!export_module_path.empty() && is_dxgi), L"d3d12.dll"));

						reshade::hooks::register_module(get_target_path(!export_module_path.empty() && is_d3d && !is_dxgi, L"dxgi.dll"));
					}

					// Only register OpenGL hooks when module is not called any D3D module name
					if ((!is_d3d && !is_dxgi && !streamline) || config.get("INSTALL", "HookOpenGL"))
					{
						reshade::hooks::register_module(get_system_path() / L"opengl32.dll");
					}

					// Do not register Vulkan hooks, since Vulkan layering mechanism is used instead

					reshade::hooks::register_module(L"openvr_api.dll");
				}
			}

			reshade::log::message(reshade::log::level::info, "Initialized.");

#if RESHADE_ADDON >= 2
			// It is not safe to call 'LoadLibrary' from 'DllMain', but there are cases where add-ons want to be loaded as early as possible, so at least give the option
			if (std::vector<std::filesystem::path> addons;
				config.get("ADDON", "LoadFromDllMain", addons))
			{
				std::filesystem::path addon_search_path = g_reshade_base_path;
				if (config.get("ADDON", "AddonPath", addon_search_path))
					addon_search_path = g_reshade_base_path / addon_search_path;

				for (std::filesystem::path &path : addons)
				{
					path = addon_search_path / path;

					reshade::log::message(reshade::log::level::info, "Loading add-on module \"%s\" ...", path.u8string().c_str());

					// Any add-ons registered by this module are marked external by default
					if (!LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
						reshade::log::message(reshade::log::level::error, "Failed to load add-on from '%s' with error code %lu!", path.u8string().c_str(), GetLastError());
				}
			}
#endif
		}
		break;
	case DLL_PROCESS_DETACH:
		{
			reshade::log::message(reshade::log::level::info, "Exiting ...");

#if RESHADE_ADDON >= 2
			if (reshade::has_loaded_addons())
				reshade::log::message(reshade::log::level::warning, "Add-ons are still loaded! Application may crash on exit.");
#endif

			reshade::hooks::uninstall();

			// Module is now invalid, so break out of any message loops that may still have it in the call stack (see 'HookGetMessage' implementation in input_windows.cpp)
			// This is necessary since a different thread may have called into the 'GetMessage' hook from ReShade, but may not receive a message until after the ReShade module was unloaded
			// At that point it would return to code that was already unloaded and crash
			// Hooks were already uninstalled now, so after returning from any existing 'GetMessage' hook call, application will call the real one next and things continue to work
			if (g_exit_event != nullptr)
			{
				// When the process is terminating, all other threads were already stopped
				if (lpReserved == nullptr)
				{
					SetEvent(g_exit_event);
					Sleep(1000);
				}

				CloseHandle(g_exit_event);
			}

#ifndef NDEBUG
			if (s_exception_handler_handle != nullptr)
				RemoveVectoredExceptionHandler(s_exception_handler_handle);
#endif

			reshade::log::message(reshade::log::level::info, "Finished exiting.");
		}
		break;
	}

	return TRUE;
}

static FARPROC WINAPI DliNotifyHook2(unsigned dliNotify, PDelayLoadInfo pdli)
{
	if (dliNotify == dliNotePreLoadLibrary && _stricmp(pdli->szDll, "D3DCompiler_47.dll") == 0)
	{
		// Prefer loading up-to-date system D3DCompiler DLL over local variants
		// Do not check system path when running in Wine though, since the D3DCompiler DLL there does not support various features
		if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") == nullptr)
		{
			const HMODULE d3dcompiler_47_module = LoadLibraryW((get_system_path() / L"D3DCompiler_47.dll").c_str());
			return reinterpret_cast<FARPROC>(d3dcompiler_47_module);
		}

		if (const HMODULE d3dcompiler_47_module = LoadLibraryW(L"D3DCompiler_47.dll"))
		{
			return reinterpret_cast<FARPROC>(d3dcompiler_47_module);
		}

		// Fall back to older D3DCompiler version
		if (const HMODULE d3dcompiler_43_module = LoadLibraryW(L"D3DCompiler_43.dll"))
		{
			return reinterpret_cast<FARPROC>(d3dcompiler_43_module);
		}
	}

	return nullptr;
}

// See https://learn.microsoft.com/cpp/build/reference/understanding-the-helper-function
extern "C" const PfnDliHook __pfnDliNotifyHook2 = DliNotifyHook2;

#endif
