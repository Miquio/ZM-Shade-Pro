/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#if RESHADE_GUI

#include "runtime.hpp"
#include "runtime_effect.hpp"
#include "version.h"
#include "dll_log.hpp"
#include "dll_resources.hpp"
#include "ini_file.hpp"
#include "com_ptr.hpp" // com_ptr
#include "addon_manager.hpp"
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
#include <fstream> // std::ifstream（滚动备份的内容比较）
#include <vector>
#include "gui_state.hpp"
#include "gui_util.hpp"
#include "gui_pinyin.hpp" // pinyin_initials
#include "gui_helpers.hpp"
#include "gui_param_notes.hpp" // zm_param_note 等
#include <chrono> // std::chrono::steady_clock（拖放提示计时）

// ZM: 修改效果文件前自动备份开关（gui_fx_annotation.cpp 的 write_technique_file 会读取）
bool g_zm_auto_backup_fx = true;

// 分组批量操作语义（s_group_mode / OVERLAY/GroupMode 持久化取值）。
// 注意与 s_group_action 的编码不同：mode 0=展开所有，action 1=展开所有 —— 两套枚举
// 曾只靠注释区分、互赋时极易踩错，现统一为具名常量。
enum : int
{
	kGroupExpandAll = 0,     // mode/action 无 0 值：mode 展开所有
	kGroupExpandEnabled = 1, // mode 展开启用组
	kGroupCollapseAll = 2,   // mode 折叠所有组
};
// 一次性批量动作编码（s_group_action，帧内消费后清零）
enum : int
{
	kActionNone = 0,
	kActionExpandAll = 1,
	kActionCollapseAll = 2,
	kActionExpandEnabled = 3,
};

static int s_group_action = kActionNone; // 一次性动作，见上方编码
static int s_group_mode = kGroupExpandAll;   // 记录当前批量操作模式（持久化到 OVERLAY/GroupMode）

static void apply_group_mode()
{
	switch (s_group_mode)
	{
	case kGroupExpandAll:
		s_group_action = kActionExpandAll;
		break;
	case kGroupExpandEnabled:
		s_group_action = kActionExpandEnabled;
		break;
	case kGroupCollapseAll:
		s_group_action = kActionCollapseAll;
		break;
	}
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
// 构造分组树节点 ID（"名字###techgroup<uid>"），写入调用方提供的缓冲。
// 原实现返回共享 static 缓冲的 c_str()，任何"先取指针再使用"的交错调用都会踩脏数据。
static void tech_group_id(char *buf, size_t buf_size, const std::string &name, int uid)
{
	ImFormatString(buf, buf_size, "%s###techgroup%d", name.c_str(), uid);
}
static bool s_show_filename_in_list = false; // 着色器列表是否显示文件名，默认显示

// #11 拖放导入：最近一次拖放的结果提示（显示几秒后自动消失）
static zm_drop_result s_drop_notice;
static std::chrono::steady_clock::time_point s_drop_notice_until;
static bool s_show_time_stats = true;       // 是否显示每个效果的编译耗时
static bool s_drag_drop_import_enabled = true;   // ZM: 拖放导入开关
static bool s_pinyin_search_enabled = true;      // ZM: 拼音首字母搜索开关
static bool s_list_keyboard_nav_enabled = true;  // ZM: 效果列表键盘导航开关
static bool s_show_compile_error_list = true;    // ZM: 编译错误列表开关
static bool s_search_highlight_enabled = true;   // ZM: 搜索关键词高亮开关
static bool s_auto_backup_effects = true;        // ZM: 修改效果文件前自动备份开关

// === 加载耗时计时（独立于 overlay 状态） ===
static std::chrono::steady_clock::time_point s_reload_start_time;   // 最近一次重载开始时间点
static size_t s_reload_recorded_count = 0;                          // 已记录耗时的 reload_count
static bool s_reload_timing_active = false;                         // 是否正在计时（防止重复触发）
static float s_last_load_duration = 0.0f;                           // 上次加载耗时（秒）

static std::unordered_map<std::string, float> s_effect_compile_times; // 效果文件路径 -> 编译耗时(秒)
static std::vector<float> s_effect_compile_times_by_index; // 按效果索引缓存的编译耗时(秒)，避免每帧为每行构造文件名并哈希查找
static bool s_compile_times_by_index_dirty = true; // 索引表需重建标记（仅在编译耗时数据变化时重建）
static std::vector<bool> s_prev_effect_compiled; // 上一帧各效果的编译状态快照

static size_t s_scroll_to_effect = std::numeric_limits<size_t>::max(); // 编辑组标签后需滚动到的效果索引
static std::string s_scroll_to_tech_name;                               // 编辑组标签后需滚动到的着色器名称






extern bool resolve_path(std::filesystem::path &path, std::error_code &ec, const std::filesystem::path &base = g_reshade_base_path);

static auto is_invalid_path_element(ImGuiInputTextCallbackData *data) -> int
{
	return data->EventChar == L'\"' || data->EventChar == L'*' || data->EventChar == L':' || data->EventChar == L'<' || data->EventChar == L'>' || data->EventChar == L'?' || data->EventChar == L'|';
}
static auto is_invalid_filename_element(ImGuiInputTextCallbackData *data) -> int
{
	// A file name cannot contain any of the following characters
	return is_invalid_path_element(data) || data->EventChar == L'/' || data->EventChar == L'\\';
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
	// ZM: 撤销 draw_gui 里懒装的窗口子类化与拖放接收（#11）。
	// 之前只 DestroyContext，s_wnd_hooked / DragAcceptFiles 状态残留：
	// 运行时销毁重建后会二次 SetWindowLongPtrW（旧 WNDPROC 钩链错乱），
	// 且窗口过程仍指向即将失效的 s_orig_wnd_proc，同时 DragAcceptFiles 未关闭。
	if (s_wnd_hooked)
	{
		if (HWND game_hwnd = static_cast<HWND>(get_hwnd()); game_hwnd != nullptr)
		{
			zm_dropfiles_disable_sync(game_hwnd);
			// 仅当窗口过程仍是我们的子类化函数时才还原，避免把别人后来装的钩子覆盖掉
			const WNDPROC orig_proc = s_orig_wnd_proc.load();
			if (orig_proc != nullptr &&
				reinterpret_cast<WNDPROC>(GetWindowLongPtrW(game_hwnd, GWLP_WNDPROC)) == cursor_wnd_proc)
			{
				SetWindowLongPtrW(game_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig_proc));
			}
		}
		s_orig_wnd_proc.store(nullptr);
		s_wnd_hooked = false;
	}

	ImGui::DestroyContext(_imgui_context);
}

void reshade::runtime::build_font_atlas()
{
	_imgui_context->Style.FontSizeBase = _font_size;
	// Adjust default font size based on the vertical resolution
	if (float &font_scale = _imgui_context->Style.FontScaleMain; font_scale == 0.0f)
		font_scale = _height >= 2160 ? 2.0f : _height >= 1440 ? 1.5f : 1.0f;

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
	if (_gamepad_navigation)
		_imgui_context->IO.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
	else
		_imgui_context->IO.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad, _imgui_context->IO.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;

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
		int enabled = s_drag_drop_import_enabled ? 1 : 0;
		config.get("OVERLAY", "DragDropImport", enabled);
		s_drag_drop_import_enabled = enabled != 0;
	}
	{
		int enabled = s_pinyin_search_enabled ? 1 : 0;
		config.get("OVERLAY", "PinyinSearch", enabled);
		s_pinyin_search_enabled = enabled != 0;
	}
	{
		int enabled = s_list_keyboard_nav_enabled ? 1 : 0;
		config.get("OVERLAY", "ListKeyboardNav", enabled);
		s_list_keyboard_nav_enabled = enabled != 0;
	}
	{
		int enabled = s_show_compile_error_list ? 1 : 0;
		config.get("OVERLAY", "ShowCompileErrorList", enabled);
		s_show_compile_error_list = enabled != 0;
	}
	{
		int enabled = s_search_highlight_enabled ? 1 : 0;
		config.get("OVERLAY", "SearchHighlight", enabled);
		s_search_highlight_enabled = enabled != 0;
	}
	{
		int enabled = s_auto_backup_effects ? 1 : 0;
		config.get("OVERLAY", "AutoBackupEffects", enabled);
		s_auto_backup_effects = enabled != 0;
		g_zm_auto_backup_fx = s_auto_backup_effects;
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
	config.set("INPUT", "KeyFrameTime", _frametime_key_data);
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
	config.set("OVERLAY", "DragDropImport", s_drag_drop_import_enabled ? 1 : 0);
	config.set("OVERLAY", "PinyinSearch", s_pinyin_search_enabled ? 1 : 0);
	config.set("OVERLAY", "ListKeyboardNav", s_list_keyboard_nav_enabled ? 1 : 0);
	config.set("OVERLAY", "ShowCompileErrorList", s_show_compile_error_list ? 1 : 0);
	config.set("OVERLAY", "SearchHighlight", s_search_highlight_enabled ? 1 : 0);
	config.set("OVERLAY", "AutoBackupEffects", s_auto_backup_effects ? 1 : 0);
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


void reshade::runtime::draw_gui()
{
	assert(_is_initialized);

	bool show_overlay = _show_overlay;
	api::input_source show_overlay_source = _imgui_context->NavInputSource == ImGuiInputSource_Mouse ? api::input_source::mouse : api::input_source::keyboard;

	if (_show_overlay && !_ignore_shortcuts && is_key_pressed(0x1B /* VK_ESCAPE */) &&
		(_input_processing_mode == 2 || (_input_processing_mode == 1 && (_imgui_context->IO.WantCaptureMouse || _imgui_context->IO.WantCaptureKeyboard))) && !_imgui_context->IO.NavVisible)
		show_overlay = false; // Close when pressing the escape button, input focus is on the overlay and not currently navigating with the keyboard
	else if (!_ignore_shortcuts && is_key_pressed(_overlay_key_data) && _imgui_context->ActiveId == 0)
		show_overlay = !_show_overlay;

	if (!_ignore_shortcuts)
	{
		if (is_key_pressed(_fps_key_data))
			_show_fps = _show_fps ? 0 : 1;
		if (is_key_pressed(_frametime_key_data))
			_show_frametime = _show_frametime ? 0 : 1;
	}

	// Gamepad state is passed on to ImGui every frame (even if no GUI elements are drawn), so that the button combination to open the overlay is detected
	if (_gamepad_navigation && update_gamepad_input())
	{
		show_overlay = !_show_overlay;
		show_overlay_source = api::input_source::gamepad;
	}

	if (show_overlay != _show_overlay)
		open_overlay(show_overlay, show_overlay_source);

	const bool show_splash_window = _show_splash && (is_loading() || (_reload_count <= 1 && (_last_present_time - _last_reload_time) < std::chrono::seconds(5)) || (!_show_overlay && _tutorial_index == 0 && get_hwnd() != nullptr && !(_mouse_position[0] == 0 && _mouse_position[1] == 0)));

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

	// #11 拖放导入：把队列里的文件分派到 Shaders / Textures 目录。
	// 只在叠加层打开时处理（没开叠加层说明用户不在操作界面，此时拖进来的文件大概不是给效果的）；
	// 与加载期互斥，避免加载中途重入 reload_effects。
	if (s_drag_drop_import_enabled && _show_overlay && !is_loading())
	{
		zm_drop_result drop_result;
		if (zm_process_dropped_files(_effect_search_paths, _texture_search_paths, g_reshade_base_path, drop_result))
		{
			// 纹理也要重载：纹理是在效果创建时载入的，只重编译不会重新读图
			reload_effects(true);

			s_drop_notice = drop_result;
			s_drop_notice_until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
		}
		else if (drop_result.skipped != 0)
		{
			s_drop_notice = drop_result;
			s_drop_notice_until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
		}
	}

	// 检测加载状态变化，计算加载耗时（独立于 overlay 和 splash 窗口状态）
	{
		// 与 runtime.hpp 的 is_loading() 口径统一：把 effect 创建队列阶段也计入加载期，
		// 并且 _reload_remaining_effects == 0（队列排空中）不再被误判为"未加载"
		const bool is_now_loading = is_loading();

		if (is_now_loading && !s_reload_timing_active && _reload_count != s_reload_recorded_count)
		{
			// 加载开始：记录起始时间，清除旧编译耗时记录。
			// 额外要求 _reload_count 有新变化，防止 reload_effect（单文件重载，count 不变）
			// 把剩余数临时置 1 时误触发整套计时逻辑（否则会清空编译耗时表并留下永远悬置的计时状态）
			s_reload_start_time = std::chrono::steady_clock::now();
			s_reload_timing_active = true;
			s_effect_compile_times.clear();
			s_effect_compile_times_by_index.clear();
			s_compile_times_by_index_dirty = true;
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
			// 只回读文件尾部（最多 256KB）：大日志可能达数百 MB，UI 线程整读会造成明显卡顿；
			// 最近一次加载的记录位于文件末尾，尾部窗口足够覆盖，且同文件的旧记录本就会被新值覆盖
			{
				std::filesystem::path log_path = global_config().path();
				log_path.replace_extension(L".log");

				FILE *file = _wfsopen(log_path.c_str(), L"rb", SH_DENYNO);
				if (file)
				{
					constexpr __int64 k_tail_size = 256 * 1024;
					if (_fseeki64(file, 0, SEEK_END) == 0)
					{
						const __int64 fsize64 = _ftelli64(file);
						const __int64 start = fsize64 > k_tail_size ? fsize64 - k_tail_size : 0;
						if (_fseeki64(file, start, SEEK_SET) == 0 && start > 0)
						{
							// 起始点对齐到下一行开头，防止解析出被截断的残缺行
							char skip;
							while (fread(&skip, 1, 1, file) == 1 && skip != '\n')
								;
						}

						char line[4096];
						while (fgets(line, sizeof(line), file))
						{
							const char *found = strstr(line, reshade::EFFECT_COMPILE_LOG_MARKER);
							if (!found)
								continue;

							found += sizeof(reshade::EFFECT_COMPILE_LOG_MARKER) - 1;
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
					}
					fclose(file);
				}
			}

			s_compile_times_by_index_dirty = true;
		}
		// 构建按效果索引的编译耗时数组：仅在编译耗时数据或效果数量变化时重建，
		// 避免关闭叠加层时每帧仍为每个效果构造文件名并哈希查找（早退路径前纯浪费）。
		if (s_compile_times_by_index_dirty || s_effect_compile_times_by_index.size() != _effects.size())
		{
			s_compile_times_by_index_dirty = false;
			s_effect_compile_times_by_index.assign(_effects.size(), 0.0f);
			for (size_t i = 0; i < _effects.size(); ++i)
			{
				if (const auto compile_it = s_effect_compile_times.find(_effects[i].source_file.filename().u8string());
					compile_it != s_effect_compile_times.end())
					s_effect_compile_times_by_index[i] = compile_it->second;
			}
		}

		if (is_now_loading && s_reload_timing_active)
		{
			// 加载过程中：逐帧检测每个效果文件的编译状态变化
			const auto now = std::chrono::steady_clock::now();

			// 确保跟踪数组大小与效果数量一致
			if (s_prev_effect_compiled.size() != _effects.size())
				s_prev_effect_compiled.assign(_effects.size(), false);

			for (size_t idx = 0; idx < _effects.size(); ++idx)
			{
				if (_effects[idx].compiled && !s_prev_effect_compiled[idx])
				{
					// 此效果文件刚编译完成，记录从加载开始到现在的累计耗时
					const std::string filename = _effects[idx].source_file.filename().u8string();
					const float elapsed = std::chrono::duration_cast<std::chrono::duration<float>>(
						now - s_reload_start_time).count();
					s_effect_compile_times[filename] = elapsed;
					s_compile_times_by_index_dirty = true;
				}
				s_prev_effect_compiled[idx] = _effects[idx].compiled;
			}
		}
	}
	if (!show_splash_window && !show_message_window && !show_statistics_window && !_show_overlay && _preview_texture == std::numeric_limits<size_t>::max()
#if RESHADE_ADDON
		&& !has_addon_event<addon_event::reshade_overlay>()
#endif
		)
	{
		block_mouse_input(_block_input_next_frame);
		block_keyboard_input(_block_input_next_frame);
		block_mouse_cursor_warping(_block_input_next_frame);

		// Discard any input events that were queued (e.g. gamepad state), since they are not processed without a new ImGui frame and would otherwise pile up
		// This is fine, since all input is passed on as state rather than as transitions, so the next frame will queue events for anything that changed in the meantime
		_imgui_context->InputEventsQueue.resize(0);

		s_hide_system_cursor.store(false);
		return; // Early-out to avoid costly ImGui calls when no GUI elements are on the screen
	}

	build_font_atlas();

	ImGuiContext *const backup_context = ImGui::GetCurrentContext();
	ImGui::SetCurrentContext(_imgui_context);

	ImGuiIO &imgui_io = _imgui_context->IO;
	imgui_io.DeltaTime = _last_frame_duration.count() * 1e-9f;
	imgui_io.DisplaySize.x = static_cast<float>(_width);
	imgui_io.DisplaySize.y = static_cast<float>(_height);
	imgui_io.MouseDrawCursor = _show_overlay && (!_should_save_screenshot || !_screenshot_save_gui);

	imgui_io.MouseDrawCursor = false;

	// Scale mouse position in case render resolution does not match the window size
	if (_max_mouse_position[0] != 0 && _max_mouse_position[1] != 0)
		imgui_io.AddMousePosEvent(
			_mouse_position[0] * (imgui_io.DisplaySize.x / _max_mouse_position[0]),
			_mouse_position[1] * (imgui_io.DisplaySize.y / _max_mouse_position[1]));
	else
		imgui_io.AddMousePosEvent(
			static_cast<float>(_mouse_position[0]),
			static_cast<float>(_mouse_position[1]));

	// Add wheel delta to the current absolute mouse wheel position
	imgui_io.AddMouseWheelEvent(0.0f, _mouse_wheel_delta);

	// Update all the button states
	constexpr std::pair<ImGuiKey, unsigned int> key_mappings[] = {
		{ ImGuiKey_Tab, 0x09 }, // VK_TAB
		{ ImGuiKey_LeftArrow, 0x25 }, // VK_LEFT
		{ ImGuiKey_RightArrow, 0x27 }, // VK_RIGHT
		{ ImGuiKey_UpArrow, 0x26 }, // VK_UP
		{ ImGuiKey_DownArrow, 0x28 }, // VK_DOWN
		{ ImGuiKey_PageUp, 0x21 }, // VK_PRIOR
		{ ImGuiKey_PageDown, 0x22 }, // VK_NEXT
		{ ImGuiKey_End, 0x23 }, // VK_END
		{ ImGuiKey_Home, 0x24 }, // VK_HOME
		{ ImGuiKey_Insert, 0x2D }, // VK_INSERT
		{ ImGuiKey_Delete, 0x2E }, // VK_DELETE
		{ ImGuiKey_Backspace, 0x08 }, // VK_BACK
		{ ImGuiKey_Space, 0x20 }, // VK_SPACE
		{ ImGuiKey_Enter, 0x0D }, // VK_RETURN
		{ ImGuiKey_Escape, 0x1B }, // VK_ESCAPE
		{ ImGuiKey_LeftCtrl, 0xA2 }, // VK_LCONTROL
		{ ImGuiKey_LeftShift, 0xA0 }, // VK_LSHIFT
		{ ImGuiKey_LeftAlt, 0xA4 }, // VK_LMENU
		{ ImGuiKey_LeftSuper, 0x5B }, // VK_LWIN
		{ ImGuiKey_RightCtrl, 0xA3 }, // VK_RCONTROL
		{ ImGuiKey_RightShift, 0xA1 }, // VK_RSHIFT
		{ ImGuiKey_RightAlt, 0xA5 }, // VK_RMENU
		{ ImGuiKey_RightSuper, 0x5C }, // VK_RWIN
		{ ImGuiKey_Menu, 0x5D }, // VK_APPS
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
		{ ImGuiKey_F1, 0x70 }, // VK_F1
		{ ImGuiKey_F2, 0x71 }, // VK_F2
		{ ImGuiKey_F3, 0x72 }, // VK_F3
		{ ImGuiKey_F4, 0x73 }, // VK_F4
		{ ImGuiKey_F5, 0x74 }, // VK_F5
		{ ImGuiKey_F6, 0x75 }, // VK_F6
		{ ImGuiKey_F7, 0x76 }, // VK_F7
		{ ImGuiKey_F8, 0x77 }, // VK_F8
		{ ImGuiKey_F9, 0x78 }, // VK_F9
		{ ImGuiKey_F10, 0x79 }, // VK_F10
		{ ImGuiKey_F11, 0x7A }, // VK_F11
		{ ImGuiKey_F12, 0x7B }, // VK_F12
		{ ImGuiKey_Apostrophe, 0xDE }, // VK_OEM_7
		{ ImGuiKey_Comma, 0xBC }, // VK_OEM_COMMA
		{ ImGuiKey_Minus, 0xBD }, // VK_OEM_MINUS
		{ ImGuiKey_Period, 0xBE }, // VK_OEM_PERIOD
		{ ImGuiKey_Slash, 0xBF }, // VK_OEM_2
		{ ImGuiKey_Semicolon, 0xBA }, // VK_OEM_1
		{ ImGuiKey_Equal, 0xBB }, // VK_OEM_PLUS
		{ ImGuiKey_LeftBracket, 0xDB }, // VK_OEM_4
		{ ImGuiKey_Backslash, 0xDC }, // VK_OEM_5
		{ ImGuiKey_RightBracket, 0xDD }, // VK_OEM_6
		{ ImGuiKey_GraveAccent, 0xC0 }, // VK_OEM_3
		{ ImGuiKey_CapsLock, 0x14 }, // VK_CAPITAL
		{ ImGuiKey_ScrollLock, 0x91 }, // VK_SCROLL
		{ ImGuiKey_NumLock, 0x90 }, // VK_NUMLOCK
		{ ImGuiKey_PrintScreen, 0x2C }, // VK_SNAPSHOT
		{ ImGuiKey_Pause, 0x13 }, // VK_PAUSE
		{ ImGuiKey_Keypad0, 0x60 }, // VK_NUMPAD0
		{ ImGuiKey_Keypad1, 0x61 }, // VK_NUMPAD1
		{ ImGuiKey_Keypad2, 0x62 }, // VK_NUMPAD2
		{ ImGuiKey_Keypad3, 0x63 }, // VK_NUMPAD3
		{ ImGuiKey_Keypad4, 0x64 }, // VK_NUMPAD4
		{ ImGuiKey_Keypad5, 0x65 }, // VK_NUMPAD5
		{ ImGuiKey_Keypad6, 0x66 }, // VK_NUMPAD6
		{ ImGuiKey_Keypad7, 0x67 }, // VK_NUMPAD7
		{ ImGuiKey_Keypad8, 0x68 }, // VK_NUMPAD8
		{ ImGuiKey_Keypad9, 0x69 }, // VK_NUMPAD9
		{ ImGuiKey_KeypadDecimal, 0x6E }, // VK_DECIMAL
		{ ImGuiKey_KeypadDivide, 0x6F }, // VK_DIVIDE
		{ ImGuiKey_KeypadMultiply, 0x6A }, // VK_MULTIPLY
		{ ImGuiKey_KeypadSubtract, 0x6D }, // VK_SUBTRACT
		{ ImGuiKey_KeypadAdd, 0x6B }, // VK_ADD
		{ ImGuiMod_Ctrl, 0x11 }, // VK_CONTROL
		{ ImGuiMod_Shift, 0x10 }, // VK_SHIFT
		{ ImGuiMod_Alt, 0x12 }, // VK_MENU
		{ ImGuiMod_Super, 0x5D }, // VK_APPS
	};

	for (const std::pair<ImGuiKey, unsigned int> &mapping : key_mappings)
		imgui_io.AddKeyEvent(mapping.first, is_key_down(mapping.second));
	for (ImGuiMouseButton i = 0; i < ImGuiMouseButton_COUNT; i++)
		imgui_io.AddMouseButtonEvent(i, is_mouse_button_down(i));
	for (const wchar_t c : _text_input)
		imgui_io.AddInputCharacterUTF16(c);

	ImGui::NewFrame();

	// Reset input source to mouse when the cursor is moved
	if (_mouse_position[0] != _last_mouse_position[0] || _mouse_position[1] != _last_mouse_position[1])
		_imgui_context->NavInputSource = ImGuiInputSource_Mouse;

#if RESHADE_LOCALIZATION
	const std::string prev_language = resources::set_current_language(_selected_language);
	_current_language = resources::get_current_language();
#endif

	ImVec2 viewport_offset = ImVec2(0, 0);
	const bool show_spinner = (_reload_count > 1 && _tutorial_index != 0) || _tutorial_index >= 5;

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

				if (_mouse_position[0] == 0 && _mouse_position[1] == 0)
				{
					ImGui::TextColored(COLOR_YELLOW, _("No keyboard or mouse input available."));
					if (_gamepad_navigation)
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
					ImGui::TextUnformatted(imgui::key_name(_overlay_key_data).c_str());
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
					ImGui::TextUnformatted(imgui::key_name(_overlay_key_data).c_str());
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
		[this](const size_t effect_index) { return effect_index < _effects.size() && _effects[effect_index].rendering; }))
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
			// s_wnd_hooked 定义在 gui_state.hpp：deinit_gui 撤销后复位，下次 draw_gui 重新子类化
			if (!s_wnd_hooked)
			{
				HWND game_hwnd = static_cast<HWND>(get_hwnd());
				if (game_hwnd != nullptr)
				{
					const WNDPROC prev_proc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(game_hwnd, GWLP_WNDPROC));
					if (prev_proc != cursor_wnd_proc)
					{
						// 先写好原窗口过程再替换，避免游戏消息线程在替换瞬间进入 cursor_wnd_proc 读到空指针
						s_orig_wnd_proc.store(prev_proc);
						SetWindowLongPtrW(game_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(cursor_wnd_proc));
						if (reinterpret_cast<WNDPROC>(GetWindowLongPtrW(game_hwnd, GWLP_WNDPROC)) != cursor_wnd_proc)
							s_orig_wnd_proc.store(nullptr);
					}
					if (s_orig_wnd_proc.load() != nullptr || prev_proc == cursor_wnd_proc)
					{
						// #11 拖放导入：窗口消息在游戏消息线程，文件落地在这里（渲染线程）处理
						if (s_drag_drop_import_enabled)
							zm_dropfiles_enable(game_hwnd);
						s_wnd_hooked = true;
					}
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

	const bool block_input = _input_processing_mode != 0 && (_show_overlay || _block_input_next_frame);
	block_mouse_input(block_input && (imgui_io.WantCaptureMouse || _input_processing_mode == 2));
	block_keyboard_input(block_input && (imgui_io.WantCaptureKeyboard || _input_processing_mode == 2) && !s_ime_active);
	block_mouse_cursor_warping(_show_overlay || _block_input_next_frame || _block_mouse);

	if (ImDrawData *const draw_data = ImGui::GetDrawData();
		draw_data != nullptr && draw_data->CmdLists.Size != 0 && draw_data->TotalVtxCount != 0)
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

		if (ImGui::BeginPopupContextItem())
		{
			auto preset_shortcut_it = std::find_if(_preset_shortcuts.begin(), _preset_shortcuts.end(),
				[this](const preset_shortcut &shortcut) { return shortcut.preset_path == _current_preset_path; });

			preset_shortcut shortcut;
			if (preset_shortcut_it != _preset_shortcuts.end())
				shortcut = *preset_shortcut_it;
			else
				shortcut.preset_path = _current_preset_path;

			ImGui::SetNextItemWidth(18.0f * ImGui::GetFontSize());
			if (imgui::key_input_box("##toggle_key", shortcut.key_data, *this))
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

			// 判断单个关键词是否命中某技巧（原始标签 / 各语言本地化标签 / 效果文件名 / 拼音首字母）
			const auto technique_matches_term = [this, &ui_label_keys](const technique &tech, const std::string_view label, const std::string_view term) -> bool
			{
				if (string_contains(label, term))
					return true;
				// ASCII 首字母串（如 "bj"）命中中文标签（如 "背景"）
				if (s_pinyin_search_enabled && string_contains(pinyin_initials(label), term))
					return true;
				for (const std::string &key : ui_label_keys)
				{
					const std::string_view localized_label = tech.annotation_as_string(key);
					if (string_contains(localized_label, term))
						return true;
					if (s_pinyin_search_enabled && string_contains(pinyin_initials(localized_label), term))
						return true;
				}
				// 防御：技巧所属效果下标必须落在当前效果表内（效果被卸载/重载时可能瞬时错位）
				return tech.effect_index < _effects.size() &&
					string_contains(_effects[tech.effect_index].source_file.filename().u8string(), term);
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

			const char *btn_label = (s_group_mode == kGroupExpandEnabled) ? "当前:展开启用组" :
				(s_group_mode == kGroupCollapseAll) ? "当前:折叠所有组" : "当前:展开所有组";

			if (ImGui::ButtonEx(btn_label, ImVec2(btn_w, 0), ImGuiButtonFlags_NoNavFocus))
			{
				s_group_mode++;
				if (s_group_mode > kGroupCollapseAll) s_group_mode = kGroupExpandAll;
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

		// #11 拖放导入的结果提示（几秒后自动消失，不做成弹窗以免打断操作）
		if (std::chrono::steady_clock::now() < s_drop_notice_until)
		{
			ImGui::Spacing();
			const bool has_failure = !s_drop_notice.last_error.empty();
			ImGui::PushStyleColor(ImGuiCol_Text, has_failure ? COLOR_YELLOW : ImGui::GetStyleColorVec4(ImGuiCol_Text));
			if (s_drop_notice.effects_copied != 0 || s_drop_notice.textures_copied != 0)
				ImGui::Text("拖放导入：%zu 个效果文件、%zu 个纹理已装入", s_drop_notice.effects_copied, s_drop_notice.textures_copied);
			if (s_drop_notice.skipped != 0)
				ImGui::Text("拖放导入：%zu 个文件被跳过（扩展名不支持或复制失败）", s_drop_notice.skipped);
			if (has_failure)
				ImGui::Text("拖放导入：%s", s_drop_notice.last_error.c_str());
			ImGui::PopStyleColor();
			ImGui::SameLine();
			if (ImGui::SmallButton("关闭##drop_notice"))
				s_drop_notice_until = std::chrono::steady_clock::time_point();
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
			ImGui::Text(_("Effects are disabled. Press '%s' to enable them again."), imgui::key_name(_effects_key_data).c_str());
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


void reshade::runtime::draw_gui_settings()
{
	if (ImGui::Button(ICON_FK_FOLDER " " + _("Open base folder in explorer"), ImVec2(ImGui::GetContentRegionAvail().x, 0)))
		utils::open_explorer(_config_path);

	ImGui::Spacing();

	bool modified = false;
	bool modified_custom_style = false;

	if (ImGui::CollapsingHeader(_("General"), ImGuiTreeNodeFlags_DefaultOpen))
	{
		std::string input_processing_mode_items = _(
			"Pass on all input\n"
			"Block input when cursor is on overlay\n"
			"Block all input when overlay is visible\n");
		std::replace(input_processing_mode_items.begin(), input_processing_mode_items.end(), '\n', '\0');
		modified |= ImGui::Combo(_("Input processing"), reinterpret_cast<int *>(&_input_processing_mode), input_processing_mode_items.c_str());

		modified |= imgui::key_input_box(_("Overlay key"), _overlay_key_data, *this);

		modified |= imgui::key_input_box(_("Effect toggle key"), _effects_key_data, *this);
		modified |= imgui::key_input_box(_("Effect reload key"), _reload_key_data, *this);

		modified |= imgui::key_input_box(_("Previous preset key"), _prev_preset_key_data, *this);
		modified |= imgui::key_input_box(_("Next preset key"), _next_preset_key_data, *this);

		modified |= ImGui::SliderInt(_("Preset transition duration"), reinterpret_cast<int *>(&_preset_transition_duration), 0, 10 * 1000);
		ImGui::SetItemTooltip(_(
			"Make a smooth transition when switching presets, but only for floating point values.\n"
			"Recommended for multiple presets that contain the same effects, otherwise set this to zero.\n"
			"Values are in milliseconds."));

		ImGui::Spacing();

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
		modified |= imgui::key_input_box(_("Screenshot key"), _screenshot_key_data, *this);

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
		if (_back_buffer_format == api::format::r16g16b16a16_float || _back_buffer_color_space == api::color_space::hdr10_pq || _back_buffer_color_space == api::color_space::hdr10_hlg)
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

		modified |= ImGui::Checkbox("效果文件变动自动重载", &_auto_reload_effects);
		ImGui::SetItemTooltip("监视所有已加载效果的源文件和 #include 依赖文件，检测到修改并保存约 1 秒后自动重载受影响的效果。\n仅重载受影响的效果文件，不会打断当前预设或启用状态。");

		if (ImGui::Checkbox("拖放导入效果文件", &s_drag_drop_import_enabled))
		{
			modified = true;
			if (s_wnd_hooked)
			{
				if (HWND game_hwnd = static_cast<HWND>(get_hwnd()); game_hwnd != nullptr)
				{
					if (s_drag_drop_import_enabled)
						zm_dropfiles_enable(game_hwnd);
					else
						zm_dropfiles_disable(game_hwnd);
				}
			}
		}
		ImGui::SetItemTooltip("在界面打开时，把 .fx/.fxh/.inc/.hlsl 等效果文件直接拖进游戏窗口，\n会自动复制到效果目录并重载；图片会复制到纹理目录。");

		if (ImGui::Checkbox("拼音首字母搜索", &s_pinyin_search_enabled))
			modified = true;
		ImGui::SetItemTooltip("在效果列表和参数搜索中支持拼音首字母，例如输入 bj 可匹配中文标签「背景」。");

		if (ImGui::Checkbox("效果列表键盘导航", &s_list_keyboard_nav_enabled))
			modified = true;
		ImGui::SetItemTooltip("用方向键 / PageUp / PageDown / Home / End 在效果列表中移动高亮，空格键切换启用。");

		if (ImGui::Checkbox("显示编译错误列表", &s_show_compile_error_list))
			modified = true;
		ImGui::SetItemTooltip("编译失败或警告时在效果下方逐条列出，点击可跳转到代码编辑器的对应行。");

		if (ImGui::Checkbox("搜索关键词高亮", &s_search_highlight_enabled))
			modified = true;
		ImGui::SetItemTooltip("在效果列表中把搜索命中的关键词用高亮颜色标出。");

		if (ImGui::Checkbox("修改效果文件时自动备份", &s_auto_backup_effects))
		{
			modified = true;
			g_zm_auto_backup_fx = s_auto_backup_effects;
		}
		ImGui::SetItemTooltip("通过界面修改 .fx 文件前，自动保存带时间戳的备份副本（默认保留最近 5 份）。");

		modified |= ImGui::Checkbox(_("Group effect files with tabs instead of a tree"), &_variable_editor_tabs);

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

			modified |= imgui::key_input_box(_("FPS key"), _fps_key_data, *this);
			modified |= imgui::key_input_box(_("Frame time key"), _frametime_key_data, *this);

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
			explicit texture_format_info(reshadefx::effect::texture_format format)
			{
				switch (format)
				{
				default:
					assert(false);
					[[fallthrough]];
				case reshadefx::effect::texture_format::unknown:
					name = "unknown";
					bytes_per_pixel = 0;
					components = 0;
					break;
				case reshadefx::effect::texture_format::r8:
					name = "R8";
					bytes_per_pixel = 1;
					components = 1;
					break;
				case reshadefx::effect::texture_format::r16f:
					name = "R16F";
					bytes_per_pixel = 2;
					components = 1;
					break;
				case reshadefx::effect::texture_format::r16:
					name = "R16";
					bytes_per_pixel = 2;
					components = 1;
					break;
				case reshadefx::effect::texture_format::r32f:
					name = "R32F";
					bytes_per_pixel = 4;
					components = 1;
					break;
				case reshadefx::effect::texture_format::r32u:
					name = "R32U";
					bytes_per_pixel = 4;
					components = 1;
					break;
				case reshadefx::effect::texture_format::r32i:
					name = "R32I";
					bytes_per_pixel = 4;
					components = 1;
					break;
				case reshadefx::effect::texture_format::rg8:
					name = "RG8";
					bytes_per_pixel = 2;
					components = 2;
					break;
				case reshadefx::effect::texture_format::rg16f:
					name = "RG16F";
					bytes_per_pixel = 4;
					components = 2;
					break;
				case reshadefx::effect::texture_format::rg16:
					name = "RG16";
					bytes_per_pixel = 4;
					components = 2;
					break;
				case reshadefx::effect::texture_format::rg32f:
					name = "RG32F";
					bytes_per_pixel = 8;
					components = 2;
					break;
				case reshadefx::effect::texture_format::rgba8:
					name = "RGBA8";
					bytes_per_pixel = 4;
					components = 4;
					break;
				case reshadefx::effect::texture_format::rgba16f:
					name = "RGBA16F";
					bytes_per_pixel = 8;
					components = 4;
					break;
				case reshadefx::effect::texture_format::rgba16:
					name = "RGBA16";
					bytes_per_pixel = 8;
					components = 4;
					break;
				case reshadefx::effect::texture_format::rgba32f:
					name = "RGBA32F";
					bytes_per_pixel = 16;
					components = 4;
					break;
				case reshadefx::effect::texture_format::rgba32u:
					name = "RGBA32U";
					bytes_per_pixel = 16;
					components = 4;
					break;
				case reshadefx::effect::texture_format::rgba32i:
					name = "RGBA32I";
					bytes_per_pixel = 16;
					components = 4;
					break;
				case reshadefx::effect::texture_format::rgb10a2:
					name = "RGB10A2";
					bytes_per_pixel = 4;
					components = 4;
					break;
				case reshadefx::effect::texture_format::rg11b10f:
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
				[this](size_t effect_index) { return effect_index < _effects.size() && _effects[effect_index].rendering; }))
				continue;

			const texture_format_info format_info(tex.format);

			ImGui::PushID(texture_count);
			ImGui::BeginGroup();

			size_t memory_size = 0;
			for (uint32_t level = 0, width = tex.width, height = tex.height, depth = tex.depth; level < tex.levels; ++level, width = std::max(width / 2, 1u), height = std::max(height / 2, 1u), depth = std::max(depth / 2, 1u))
				memory_size += static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(depth) * texture_format_info(tex.format).bytes_per_pixel;

			post_processing_memory_size += memory_size;

			ImGui::TextColored(ImVec4(1, 1, 1, 1), "%s%s", tex.unique_name.c_str(), tex.shared.size() > 1 ? " (pooled)" : "");
			switch (tex.type)
			{
			case reshadefx::effect::texture_type::texture_1d:
				ImGui::Text("%u | %u mipmap(s) | %s | %.3f MiB",
					tex.width,
					tex.levels - 1,
					format_info.name,
					memory_size / memory_size_unit);
				break;
			case reshadefx::effect::texture_type::texture_2d:
				ImGui::Text("%ux%u | %u mipmap(s) | %s | %.3f MiB",
					tex.width,
					tex.height,
					tex.levels - 1,
					format_info.name,
					memory_size / memory_size_unit);
				break;
			case reshadefx::effect::texture_type::texture_3d:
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
				// 防御：技巧所属效果可能已被卸载，越界即跳过该技巧的引用统计
				if (tech.effect_index >= _effects.size() || _effects[tech.effect_index].permutations.empty())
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
					for (const reshadefx::effect::texture_binding &binding : tech.permutations[0].passes[pass_index].texture_bindings)
					{
						if (_effects[tech.effect_index].permutations[0].module.samplers[binding.index].texture_name == tex.unique_name)
						{
							referenced = true;
							reference.second.emplace_back(pass_name + " (sampler)");
							break;
						}
					}

					for (const reshadefx::effect::storage_binding &binding : tech.permutations[0].passes[pass_index].storage_bindings)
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

			const bool supports_saving = (tex.type != reshadefx::effect::texture_type::texture_3d) && (
				tex.format == reshadefx::effect::texture_format::r8 ||
				tex.format == reshadefx::effect::texture_format::rg8 ||
				tex.format == reshadefx::effect::texture_format::rgba8 ||
				tex.format == reshadefx::effect::texture_format::rgb10a2);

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

			if (tex.type == reshadefx::effect::texture_type::texture_2d)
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

	{
		const std::string label = _("Visit %s for news, updates, effects and discussion.");
		const size_t key_offset = label.find("%s");
		ImGui::TextUnformatted(label.c_str(), label.c_str() + key_offset);
		ImGui::SameLine(0.0f, 0.0f);
		ImGui::TextLinkOpenURL("https://reshade.me");
		ImGui::SameLine(0.0f, 0.0f);
		ImGui::TextUnformatted(label.c_str() + key_offset + 2, label.c_str() + label.size());
	}

	ImGui::Spacing();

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

	// 挂接参数备注/收藏的 sidecar 文件（ZM-Params.ini，位于 base path）。
	// load 对同一路径只真正读一次；save 只在有改动时落盘（避免每帧写文件）。
	// 顺序是先 save 后 load：脏数据优先落盘，load 遇到同路径会直接短路。
	if (zm_param_notes_dirty())
		zm_param_notes_save(g_reshade_base_path);
	zm_param_notes_load(g_reshade_base_path);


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

	// 参数可发现性工具条：搜索（支持拼音首字母）+ 只看已修改 / 只看收藏 / 只看备注。
	// 三者互相独立，可叠加；与搜索词也是 AND 关系。
	static char s_variable_filter[128] = "";
	static bool s_variable_show_modified = false;
	static bool s_variable_show_favorite = false;
	static bool s_variable_show_notes = false;

	const bool variable_filter_active =
		s_variable_filter[0] != '\0' || s_variable_show_modified || s_variable_show_favorite || s_variable_show_notes;

	{
		const float toggle_size = ImGui::GetFrameHeight();
		const float item_spacing = ImGui::GetStyle().ItemSpacing.x;
		const int toggle_count = 3;

		// search_input_box 的 width 是「含它自己的清除按钮」的总宽，
		// 后面每个按钮还要额外吃掉一个 SameLine 间距，所以这里一并预留，
		// 否则过滤生效、多出「清除过滤」按钮时整行会折行。
		float reserved = (toggle_size + item_spacing) * toggle_count;
		if (variable_filter_active)
			reserved += ImGui::CalcTextSize(ICON_FK_CANCEL " 清除过滤").x + ImGui::GetStyle().FramePadding.x * 2.0f + item_spacing;

		imgui::search_input_box(s_variable_filter, sizeof(s_variable_filter),
			std::max(60.0f, ImGui::GetContentRegionAvail().x - reserved));

		const auto filter_toggle = [toggle_size](const char *label, const char *tooltip, bool &state)
		{
			ImGui::SameLine();
			if (state)
				ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
			const bool pressed = ImGui::Button(label, ImVec2(toggle_size, 0));
			if (state)
				ImGui::PopStyleColor();
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", tooltip);
			if (pressed)
				state = !state;
		};

		filter_toggle(ICON_FK_PENCIL, "只看已修改的参数（与 .fx 中的默认值不同）", s_variable_show_modified);
		{
			// 收藏数进 tooltip，让 zm_param_favorite_count 有实际出口（否则就是一个没人读的接口）
			char favorite_tooltip[96];
			if (const size_t favorite_count = zm_param_favorite_count(); favorite_count != 0)
				std::snprintf(favorite_tooltip, sizeof(favorite_tooltip), "只看已收藏的参数（当前 %zu 个）", favorite_count);
			else
				std::snprintf(favorite_tooltip, sizeof(favorite_tooltip), "%s", "只看已收藏的参数");
			filter_toggle(ICON_FK_STAR, favorite_tooltip, s_variable_show_favorite);
		}
		filter_toggle(ICON_FK_COMMENT, "只看带备注的参数", s_variable_show_notes);

		if (variable_filter_active)
		{
			ImGui::SameLine();
			if (ImGui::SmallButton(ICON_FK_CANCEL " 清除过滤"))
			{
				s_variable_filter[0] = '\0';
				s_variable_show_modified = false;
				s_variable_show_favorite = false;
				s_variable_show_notes = false;
			}
		}
	}

	if (_variable_editor_tabs)
		ImGui::BeginTabBar("##variables", ImGuiTabBarFlags_TabListPopupButton | ImGuiTabBarFlags_FittingPolicyScroll);

	// 判断 uniform 当前值是否仍等于 .fx 中声明的初始值（"只看已修改"过滤用）。
	// 与下方控件循环里的 is_default_value 判定保持同一套比较逻辑与阈值。
	// 只在"只看已修改"开启时才会被调用，因此不会给未开启过滤的路径增加取值开销。
	const auto zm_variable_is_default = [this](const uniform &variable) -> bool
	{
		reshadefx::constant value;
		switch (variable.type.base)
		{
		case reshadefx::type::t_bool:
			get_uniform_value(variable, value.as_uint, variable.type.components());
			for (size_t i = 0; i < variable.type.components(); i++)
				if ((value.as_uint[i] != 0) != (variable.initializer_value.as_uint[i] != 0))
					return false;
			return true;
		case reshadefx::type::t_int:
		case reshadefx::type::t_uint:
			get_uniform_value(variable, value.as_int, variable.type.components());
			return std::memcmp(value.as_int, variable.initializer_value.as_int, variable.type.components() * sizeof(int)) == 0;
		case reshadefx::type::t_float:
		{
			const float threshold = variable.annotation_as_float("ui_step", 0, 0.001f) * 0.75f + FLT_EPSILON;
			get_uniform_value(variable, value.as_float, variable.type.components());
			for (size_t i = 0; i < variable.type.components(); i++)
				if (std::abs(value.as_float[i] - variable.initializer_value.as_float[i]) >= threshold)
					return false;
			return true;
		}
		}
		return true;
	};

	// 参数是否通过当前过滤条件。搜索词同时匹配本地化标签、变量名与两者的拼音首字母。
	const auto zm_variable_matches_filter = [this, &zm_variable_is_default](const std::string &effect_name, uniform &variable) -> bool
	{
		if (s_variable_filter[0] != '\0')
		{
			const std::string_view localized_label = get_localized_annotation(variable, "ui_label", _current_language);
			const std::string_view label = localized_label.empty() ? std::string_view(variable.name) : localized_label;

			if (!string_contains(label, s_variable_filter) &&
				!string_contains(variable.name, s_variable_filter) &&
				!(s_pinyin_search_enabled && (string_contains(pinyin_initials(label), s_variable_filter) ||
				string_contains(pinyin_initials(variable.name), s_variable_filter))))
				return false;
		}

		if (s_variable_show_modified && zm_variable_is_default(variable))
			return false;
		if (s_variable_show_favorite && !zm_param_is_favorite(effect_name, variable.name))
			return false;
		if (s_variable_show_notes && zm_param_note(effect_name, variable.name).empty())
			return false;

		return true;
	};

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

			// 应用搜索词 / 已修改 / 收藏 / 备注过滤。
			// 必须在分类标题之前判断：被过滤掉的变量不更新 current_category，
			// 于是分类标题会顺延到该分类第一个可见参数上，不会留下空标题。
			if (!zm_variable_matches_filter(effect_name, variable))
				continue;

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

			// 备注内容存 sidecar（ZM-Params.ini），绝不写回 .fx 文件。
			// is_favorite 是值拷贝；备注文本不能在这里取引用，因为下面的弹出菜单
			// 会通过 zm_param_set_note 增删 s_notes 中的元素，使引用失效。
			const bool is_favorite = zm_param_is_favorite(effect_name, variable.name);

			// Create context menu
			// 注意：这里必须紧跟在控件之后，中间不能再插入其它 ImGui 项，
			// 否则 BeginPopupContextItem 认的是最后一项，右键就点不开菜单了。
			if (ImGui::BeginPopupContextItem("##context"))
			{
				ImGui::SetNextItemWidth(18.0f * ImGui::GetFontSize());
				if (variable.supports_toggle_key() &&
					imgui::key_input_box("##toggle_key", variable.toggle_key_data, *this))
					modified = true;

				if (ImGui::Button(ICON_FK_UNDO " " + _("Reset to default"), ImVec2(18.0f * ImGui::GetFontSize(), 0)))
				{
					modified = true;
					reset_uniform_value(variable);
					ImGui::CloseCurrentPopup();
				}

				// 收藏切换
				if (ImGui::Button(is_favorite ? ICON_FK_STAR " 取消收藏" : ICON_FK_STAR_EMPTY " 收藏此参数", ImVec2(18.0f * ImGui::GetFontSize(), 0)))
					zm_param_toggle_favorite(effect_name, variable.name);

				// 备注编辑：多行输入框 + 保存/清除
				ImGui::Separator();
				ImGui::TextUnformatted(ICON_FK_COMMENT " 参数备注");

				// 编辑缓冲按参数地址切换：弹出菜单换到别的参数时重新载入一次。
				static char s_note_buffer[512] = "";
				static uint32_t s_note_edit_uid = 0;
				const uint32_t note_uid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&variable));

				if (s_note_edit_uid != note_uid)
				{
					s_note_edit_uid = note_uid;
					const std::string &existing_note = zm_param_note(effect_name, variable.name);
					const size_t note_len = std::min(existing_note.size(), sizeof(s_note_buffer) - 1);
					std::memcpy(s_note_buffer, existing_note.data(), note_len);
					s_note_buffer[note_len] = '\0';
				}

				ImGui::InputTextMultiline("##note", s_note_buffer, sizeof(s_note_buffer), ImVec2(18.0f * ImGui::GetFontSize(), 3.0f * ImGui::GetTextLineHeight()));

				if (ImGui::Button("保存备注", ImVec2(8.5f * ImGui::GetFontSize(), 0)))
					zm_param_set_note(effect_name, variable.name, s_note_buffer);
				ImGui::SameLine();
				if (ImGui::Button("清除备注", ImVec2(8.5f * ImGui::GetFontSize(), 0)))
				{
					s_note_buffer[0] = '\0';
					zm_param_set_note(effect_name, variable.name, std::string());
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
				ImGui::TextDisabled("%s", imgui::key_name(variable.toggle_key_data).c_str());
			}

			// 参数名右侧的小标记：收藏星标 + 备注气泡（悬停显示备注全文）。
			// 备注在这里现取：上面的弹出菜单可能刚增删过 s_notes，
			// 此前拿到的引用已失效，而此处之后本帧不再修改该表。
			const std::string &note_text = zm_param_note(effect_name, variable.name);
			if (is_favorite || !note_text.empty())
			{
				ImGui::SameLine();
				ImGui::TextDisabled("%s%s", is_favorite ? ICON_FK_STAR : "", note_text.empty() ? "" : " " ICON_FK_COMMENT);
				if (!note_text.empty() && ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", note_text.c_str());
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
		size_t modified_definition_index = std::numeric_limits<size_t>::max();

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
								modified_definition_index = std::distance(effect_definitions.begin(), definition_it);
							}
							else
							{
								effect_definitions.emplace_back(definition.first, value);
								modified_definition_index = effect_definitions.size() - 1;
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
			if (!reload_effect(effect_index) && modified_definition_index < effect_definitions.size())
			{
				// The preprocessor definition that was just modified caused the effect to not compile, so reset to default and try again
				effect_definitions.erase(effect_definitions.begin() + modified_definition_index);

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

// 解析 ui_group 注解：按 ';' 分隔多条组路径，每条路径再按 '>' 分隔层级段；
// 空段跳过；某条路径所有段皆空时输出空向量（调用方据此归入"未分组"）。
// 原先这段切分逻辑在 total_all_count 统计与 techniques 归类两处各写一份，已抽成公共函数。
static void tech_parse_group_paths(const std::string &group_str, std::vector<std::vector<std::string>> &out_paths)
{
	out_paths.clear();
	size_t start = 0;
	while (start <= group_str.size())
	{
		const size_t end = group_str.find(';', start);
		const std::string path_str = (end == std::string::npos)
			? group_str.substr(start)
			: group_str.substr(start, end - start);

		std::vector<std::string> path;
		size_t pstart = 0;
		while (pstart <= path_str.size())
		{
			const size_t pend = path_str.find('>', pstart);
			std::string part = (pend == std::string::npos)
				? path_str.substr(pstart)
				: path_str.substr(pstart, pend - pstart);
			if (!part.empty())
				path.push_back(part);
			if (pend == std::string::npos) break;
			pstart = pend + 1;
		}

		out_paths.push_back(std::move(path));
		if (end == std::string::npos) break;
		start = end + 1;
	}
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

			// #10 编译失败定位：把错误逐条列成可点击的行，点击即打开对应文件并跳到出错行。
			// 原来错误只能靠悬停 tooltip 看，长列表既看不全也点不动。
			// 必须放在右键菜单之后：ImGui::IsItemHovered 指的是「最后提交的项」，
			// 若插在菜单之前，右键判定的落点会从效果标题变成最后一条错误行。
			if (s_show_compile_error_list && !effect.errors.empty())
			{
				constexpr size_t kMaxListedErrors = 24;
				size_t listed_count = 0;
				size_t total_count = 0;

				ImGui::Indent(ImGui::GetFrameHeight() * 1.5f);

				parse_errors(effect.errors,
					[this, effect_index, &effect, &listed_count, &total_count, kMaxListedErrors](const std::string_view file, int line, const std::string_view message) {
						total_count++;

						const bool is_warning = message.rfind("warning", 0) == 0;
						const bool is_error = message.rfind("error", 0) == 0;
						const ImVec4 entry_color = is_error ? ImVec4(COLOR_RED) : (is_warning ? ImVec4(COLOR_YELLOW) : ImGui::GetStyleColorVec4(ImGuiCol_Text));

						// 构造 "文件(行): 消息" 单行标签；消息过长时截断，完整内容放 tooltip
						std::string entry_label;
						if (!file.empty())
						{
							entry_label = std::filesystem::path(file).filename().u8string();
							if (line > 0)
								entry_label += "(" + std::to_string(line) + ")";
						}
						else
						{
							// localized_string 同时可转 const char* 与 std::string&&，
							// 直接赋值/assign 都会因重载二义而报 E0350，这里显式选定一种
							entry_label = static_cast<const char *>(_("(effect)"));
						}
						entry_label += ": ";

						constexpr size_t kMaxMessageChars = 160;
						const bool truncated = message.size() > kMaxMessageChars;
						entry_label.append(message.data(), truncated ? kMaxMessageChars : message.size());
						if (truncated)
							entry_label += "…";

						if (listed_count >= kMaxListedErrors)
							return; // 超出上限只计数，不再画控件
						listed_count++;

						ImGui::PushID(static_cast<int>(listed_count));
						ImGui::PushStyleColor(ImGuiCol_Text, entry_color);
						if (ImGui::Selectable(entry_label.c_str()))
						{
							// 点击：打开文件并请求跳转到该行（file 为空时退回主源文件）
							const std::filesystem::path target_file = file.empty() ? effect.source_file : std::filesystem::path(file);
							open_code_editor(effect_index, target_file);
							if (line > 0)
							{
								_pending_editor_line = static_cast<size_t>(line);
								_pending_editor_file = target_file;
							}
						}
						ImGui::PopStyleColor();
						if (truncated && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
							ImGui::SetTooltip("%.*s", static_cast<int>(message.size()), message.data());
						ImGui::PopID();
					});

				if (total_count > listed_count)
				{
					// localized_string 是类类型，不能走 TextDisabled 的 "..." 可变参（UB，且 /utf-8 下触发 C4890），
					// 与上方 entry_label 同样显式选定 const char* 转换
					ImGui::TextDisabled(static_cast<const char *>(_("… 另有 %zu 条未列出，完整列表见日志")), total_count - listed_count);
				}

				ImGui::Unindent(ImGui::GetFrameHeight() * 1.5f);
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

	// 分组指令流缓存：树构建与指令流重建的代价是每个分组一次索引向量收集 + 组名字符串深拷贝，
	// 原实现每帧执行。改为按输入键缓存：键覆盖所有影响树形状/内容的输入，仅当键变化时重建。
	// 启用状态（chip 计数与批量展开启用的组依赖它）每帧就地刷新，不受缓存影响。
	struct tech_cmd_cache_t
	{
		std::string key;
		std::vector<tech_render_cmd> commands;
	};
	static tech_cmd_cache_t s_tech_cmd_cache;
	std::vector<tech_render_cmd> &commands = s_tech_cmd_cache.commands;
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

	// 技巧表结构指纹：对 _technique_sorting 内容做一次 O(n) 摘要（n 为着色器数量，通常几百，开销可忽略）。
	// 用内容摘要替代"额外维护一个版本号成员"：增删技巧会改变元素个数，重排会改变元素顺序，
	// 两种失效场景都被摘要捕获，且不需要在 runtime.cpp 的每个改动点手动递增——
	// 漏掉任何一个改动点都会让缓存静默失效，那正是 Debug 版 vector 越界断言的来源。
	size_t tech_layout_fingerprint = _technique_sorting.size() * 0x9E3779B97F4A7C15ull;
	for (const size_t technique_index : _technique_sorting)
		tech_layout_fingerprint = (tech_layout_fingerprint ^ technique_index) * 0x100000001B3ull;

	if (_effects_grouping_enabled)
	{
		// 缓存键：重载代次 + 技巧表结构指纹 + 过滤串 + 显示开关 + 分组顺序 + 用户隐藏/过滤排除清单
		std::string cache_key;
		cache_key.reserve(64 + strlen(_effect_filter) * 2 + s_group_order.size() * 16 + s_user_hidden_techs.size() * 16 + s_filter_excluded_techs.size() * 16);
		cache_key += "G\x1f";
		cache_key += std::to_string(_reload_count);
		cache_key += '\x1f';
		// 技巧表结构指纹：单效果重载不改 _reload_count，但会 erase/重编号 _technique_sorting，
		// 重排也会改变下标语义；不纳入键就会让缓存里的 sort_index / group_indices 指向错位或越界的技巧
		cache_key += std::to_string(tech_layout_fingerprint);
		cache_key += '\x1f';
		cache_key += _effect_filter;
		cache_key += "\x1f";
		cache_key += s_show_hidden ? '1' : '0';
		cache_key += s_show_enabled_only ? '1' : '0';
		cache_key += "\x1f";
		for (const std::string &g : s_group_order) { cache_key += g; cache_key += '\x1e'; }
		cache_key += "\x1f";
		for (const std::string &t : s_user_hidden_techs) { cache_key += t; cache_key += '\x1e'; }
		cache_key += "\x1f";
		for (const std::string &t : s_filter_excluded_techs) { cache_key += t; cache_key += '\x1e'; }

		// 树构建同样昂贵（每着色器一次注解查找 + 路径字符串切分），与指令流一并纳入缓存键守卫。
		// 注意：本守卫块到 tech_build_commands 结束，之间代码缩进未整体调整。
		if (s_tech_cmd_cache.key != cache_key)
		{
		std::vector<tech_group_node> _root_groups;

		for (size_t index = 0; index < _technique_sorting.size(); ++index)
		{
			const size_t technique_index = _technique_sorting[index];
			if (technique_index >= _techniques.size())
				continue;
			const technique &tech = _techniques[technique_index];
			if (tech.effect_index >= _effects.size())
				continue;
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
					std::vector<std::vector<std::string>> paths;
					tech_parse_group_paths(group_str, paths);
					for (const auto &path : paths)
					{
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
				std::vector<std::vector<std::string>> paths;
				tech_parse_group_paths(group_str, paths);
				for (const auto &path : paths)
				{
					if (path.empty())
						tech_find_or_create_child(_root_groups, "未分组")->techniques.push_back(index);
					else
					{
						tech_group_node *current = tech_find_or_create_child(_root_groups, path[0]);
						for (size_t i = 1; i < path.size(); i++)
							current = tech_find_or_create_child(current->children, path[i]);
						current->techniques.push_back(index);
					}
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

		// 分组的 has_enabled 由守卫块之后的每帧刷新循环维护（见下），构建期无需重复计算
			s_tech_cmd_cache.key = std::move(cache_key);
			commands.clear();
			tech_build_commands(_root_groups, commands, uid_counter);
		}
	}
	else
	{
		// 不分组：按原始顺序平铺显示（无堆分配，直接每帧重建）
		std::string cache_key;
		cache_key.reserve(64 + strlen(_effect_filter) * 2 + s_user_hidden_techs.size() * 16 + s_filter_excluded_techs.size() * 16);
		cache_key += "F\x1f";
		cache_key += std::to_string(_reload_count);
		cache_key += '\x1f';
		cache_key += std::to_string(tech_layout_fingerprint);
		cache_key += '\x1f';
		cache_key += _effect_filter;
		cache_key += "\x1f";
		cache_key += s_show_hidden ? '1' : '0';
		cache_key += s_show_enabled_only ? '1' : '0';
		cache_key += "\x1f";
		for (const std::string &t : s_user_hidden_techs) { cache_key += t; cache_key += '\x1e'; }
		cache_key += "\x1f";
		for (const std::string &t : s_filter_excluded_techs) { cache_key += t; cache_key += '\x1e'; }

		if (s_tech_cmd_cache.key != cache_key)
		{
			s_tech_cmd_cache.key = std::move(cache_key);
			commands.clear();
			for (size_t index = 0; index < _technique_sorting.size(); ++index)
			{
				const size_t technique_index = _technique_sorting[index];
				if (technique_index >= _techniques.size())
					continue;
				const technique &tech = _techniques[technique_index];
				if (tech.effect_index >= _effects.size())
					continue;
				const effect &effect = _effects[tech.effect_index];
				if (!should_show(tech, effect))
					continue;

				commands.push_back({ 2, "", index, 0 });
			}
		}
	}

	// 每帧就地刷新各分组的 has_enabled（chip 计数与"展开启用的组"依赖它，
	// 而启用状态会随用户勾选即时变化，不能进入上面的缓存键）
	for (auto &cmd : commands)
	{
		if (cmd.type != 0)
			continue;
		cmd.has_enabled = false;
		for (size_t idx : cmd.group_indices)
		{
			// 防御：缓存可能早于最近一次技巧表重建（尺寸相同但内容已变），越界即跳过
			if (idx >= _technique_sorting.size())
				continue;
			const size_t ti = _technique_sorting[idx];
			if (ti < _techniques.size() && _techniques[ti].enabled)
			{
				cmd.has_enabled = true;
				break;
			}
		}
	}

	size_t hovered_technique_index = std::numeric_limits<size_t>::max();

	// #12 效果列表键盘导航：光标（行下标，与 hovered_technique_index 同义域）+ 本帧实际画出的行序列。
	// 用独立 static 而不复用 _selected_technique：后者是鼠标拖拽重排的源，复用会让
	// 键盘选中的行在下一次鼠标拖拽时被一起搬走。
	static size_t s_kb_cursor = std::numeric_limits<size_t>::max();
	static std::vector<size_t> s_kb_rows;
	s_kb_rows.clear();
	// 键盘导航请求下一帧把光标行滚到可见处（本帧行已布局完，改不了），消费后立即复位
	static bool s_kb_scroll_to_cursor = false;

	if (s_group_action != kActionNone)
	{
		for (const auto &cmd : commands)
		{
			if (cmd.type == 0) // group_open
			{
				char id_buf[512];
				tech_group_id(id_buf, sizeof(id_buf), cmd.name, cmd.uid);
				ImGuiID id = ImGui::GetID(id_buf);
				bool should_open = (s_group_action == kActionExpandAll) || (s_group_action == kActionExpandEnabled && cmd.has_enabled);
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
		s_group_action = kActionNone;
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
					if (idx >= _technique_sorting.size())
						continue;
					const size_t ti = _technique_sorting[idx];
					if (ti >= _techniques.size())
						continue;
					if (_techniques[ti].effect_index == s_scroll_to_effect &&
						(s_scroll_to_tech_name.empty() || _techniques[ti].name == s_scroll_to_tech_name))
					{
						contains_target = true;
						break;
					}
				}
				if (contains_target)
				{
					char id_buf[512];
					tech_group_id(id_buf, sizeof(id_buf), cmd.name, cmd.uid);
					ImGuiID id = ImGui::GetID(id_buf);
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
			char id_buf[512];
			tech_group_id(id_buf, sizeof(id_buf), cmd.name, cmd.uid);
			bool open = parent_all_open && ImGui::TreeNodeEx(id_buf, ImGuiTreeNodeFlags_DefaultOpen);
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
					if (idx >= _technique_sorting.size())
						continue;
					const size_t ti = _technique_sorting[idx];
					if (ti < _techniques.size() && _techniques[ti].enabled)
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
			// 防御：缓存下标可能早于最近一次技巧表重建（尺寸相同但内容已变），越界即跳过该行
			if (index >= _technique_sorting.size())
				continue;
			const size_t technique_index = _technique_sorting[index];
			if (technique_index >= _techniques.size())
				continue;
			technique &tech = _techniques[technique_index];
			const size_t effect_index = tech.effect_index;
			if (effect_index >= _effects.size() || !_effects[effect_index].compiled)
				continue;
			const effect &effect = _effects[effect_index];

			// #12 键盘导航：记录"这一行确实画出来了"，供帧末的上下移动/滚动计算使用。
			// 虚拟化跳过的行不会进列表，于是方向键只会在屏幕上真实存在的行之间移动。
			s_kb_rows.push_back(index);

			bool modified = false;

			ImGui::PushID(static_cast<int>(index * 10000 + cmd.uid));

			// 键盘光标行：与鼠标拖拽的 _selected_technique 分开高亮，避免拖拽时把光标行一起搬走
			const bool draw_border = _selected_technique == index;
			if (draw_border)
				ImGui::Separator();
			const bool is_kb_cursor = s_kb_cursor == index;
			if (is_kb_cursor)
			{
				// 上一帧键盘导航请求滚动到这里（一次性消费，避免和用户手动滚动打架）
				if (s_kb_scroll_to_cursor)
				{
					s_kb_scroll_to_cursor = false;
					ImGui::SetScrollHereY(0.4f);
				}
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_NavCursor));
				ImGui::Separator();
				ImGui::PopStyleColor();
			}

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

				// #12 空格切换：直接作用于键盘光标所在行。
				// 放在 Checkbox 之后，让它覆盖 Checkbox 的 nav 激活行为（该行恰好被 nav 聚焦时）。
				if (s_list_keyboard_nav_enabled && is_kb_cursor && !force_enabled && !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
					ImGui::IsKeyPressed(ImGuiKey_Space, false))
				{
					if (tech.enabled)
						disable_technique(tech);
					else
						enable_technique(tech);
					modified = true;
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
					if (!force_enabled &&
						imgui::key_input_box("##toggle_key", tech.toggle_key_data, *this))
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

					if (is_not_top || is_not_bottom || !force_enabled)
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

				// 显示编译耗时（按效果索引读取缓存数组，免每帧构造文件名）
				// 边界校验 + 空表短路：表在加载初期可能尚未重建，空表直接跳过
		if (s_show_time_stats && !s_effect_compile_times_by_index.empty() && tech.effect_index < s_effect_compile_times_by_index.size())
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
		if (s_search_highlight_enabled && _effect_filter[0] != '\0')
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
				ImGui::TextDisabled("%s", imgui::key_name(tech.toggle_key_data).c_str());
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

	// #12 效果列表键盘导航（帧末统一处理：此时已知道本帧画出了哪些行）
	// ↑/↓ 移动光标，Home/End 跳到首尾，PageUp/PageDown 翻页；空格切换启用状态（见上方行内处理）。
	// 光标值域 = 行下标（与鼠标 hover / _selected_technique 同域），只在"本帧画出来的行"之间移动，
	// 因此被过滤隐藏或折叠进未展开分组的着色器不会被选中。
	if (s_kb_cursor != std::numeric_limits<size_t>::max() &&
		(!s_list_keyboard_nav_enabled ||
		std::find(s_kb_rows.begin(), s_kb_rows.end(), s_kb_cursor) == s_kb_rows.end()))
	{
		s_kb_cursor = std::numeric_limits<size_t>::max(); // 关闭键盘导航或结构变化后旧光标已不可见
		s_kb_scroll_to_cursor = false;
	}

	const bool tech_list_focused =
		ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows | ImGuiFocusedFlags_AnyWindow) ||
		ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

	if (s_list_keyboard_nav_enabled && !s_kb_rows.empty() && tech_list_focused && !ImGui::IsAnyItemActive() &&
		!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
		_imgui_context->IO.WantTextInput == false)
	{
		// 光标当前所在的行序号；无光标时按 -1 处理，让第一次方向键落到首行
		size_t row_pos = 0;
		const bool had_cursor = s_kb_cursor != std::numeric_limits<size_t>::max();
		if (had_cursor)
		{
			const auto it = std::find(s_kb_rows.begin(), s_kb_rows.end(), s_kb_cursor);
			row_pos = static_cast<size_t>(std::distance(s_kb_rows.begin(), it));
		}

		const size_t last_row = s_kb_rows.size() - 1;
		const size_t page_step = static_cast<size_t>(std::max(1,
			static_cast<int>(ImGui::GetWindowHeight() / (ImGui::GetFrameHeight() + _imgui_context->Style.ItemSpacing.y)) - 1));

		size_t new_row = row_pos;
		bool moved = false;

		if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, true))
			new_row = std::min(row_pos + (had_cursor ? 1u : 0u), last_row), moved = true;
		else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true))
			new_row = had_cursor && row_pos > 0 ? row_pos - 1 : 0, moved = true;
		else if (ImGui::IsKeyPressed(ImGuiKey_PageDown, true))
			new_row = std::min(row_pos + page_step, last_row), moved = true;
		else if (ImGui::IsKeyPressed(ImGuiKey_PageUp, true))
			new_row = row_pos > page_step ? row_pos - page_step : 0, moved = true;
		else if (ImGui::IsKeyPressed(ImGuiKey_End, false))
			new_row = last_row, moved = true;
		else if (ImGui::IsKeyPressed(ImGuiKey_Home, false))
			new_row = 0, moved = true;

		if (moved)
		{
			const size_t target = s_kb_rows[new_row];
			const bool row_changed = target != s_kb_cursor;
			s_kb_cursor = target;

			if (row_changed)
			{
				// 光标移入某效果时同步 _focused_effect，让参数面板切到该效果的 tab
				const size_t ti = _technique_sorting[target];
				if (ti < _techniques.size() && _techniques[ti].effect_index < _effects.size())
					_focused_effect = _techniques[ti].effect_index;

				// 请求下一帧把光标行滚到窗口中部（本帧已在绘制循环之后，改不了已布局的行）
				s_kb_scroll_to_cursor = true;
			}
		}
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
		(is_key_pressed('S', true, false, false))))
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

	// #10 编译失败定位：处理待跳转的行（由错误列表点击设置），跳转后立即消费
	if (_pending_editor_line != 0 && !instance.generated && instance.file_path == _pending_editor_file)
	{
		instance.editor.scroll_to_line(_pending_editor_line - 1); // 错误行号是 1-based
		_pending_editor_line = 0;
		_pending_editor_file.clear();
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
		for (int n = 0; n < draw_data->CmdLists.Size; ++n)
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
		for (int n = 0; n < draw_data->CmdLists.Size; ++n)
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
	for (int n = 0; n < draw_data->CmdLists.Size; ++n)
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
