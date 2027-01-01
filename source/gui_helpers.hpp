/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#pragma once

// runtime_gui.cpp 模块化拆分（C1）后的导出接口。
// 各实现文件：gui_visual.cpp（光标皮肤/背景图/Logo 加载动画）、gui_ime.cpp（原生 IME 输入窗口）、
// gui_fx_annotation.cpp（.fx 注解读写）、gui_style.cpp（自定义样式成员函数）、gui_config_guide.cpp（配置引导）。

#include "reshade_api.hpp"
#include <windows.h>
#include "imgui.h" // ImU32, ImVec4
#include <filesystem>
#include <string>
#include <vector>

// ---- gui_visual.cpp ----
void load_all_cursor_skins(reshade::api::device *device, reshade::api::command_queue *queue);
LRESULT CALLBACK cursor_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
bool load_background_texture(reshade::api::device *device, reshade::api::command_queue *queue);
void draw_background_image_in_window();
bool load_logo_texture(reshade::api::device *device, reshade::api::command_queue *queue);
void draw_loading_logo(float progress, bool centered = false, const char *detail = nullptr);
std::string zm_build_load_detail(size_t total, size_t remaining, float elapsed);

// ---- gui_dropfiles.cpp（#11 拖放导入）----
/// <summary>
/// 一次拖放处理的结果，供界面给出反馈。
/// </summary>
struct zm_drop_result {
	size_t effects_copied = 0;  // 装入 Shaders 目录的文件数
	size_t textures_copied = 0; // 装入 Textures 目录的文件数
	size_t skipped = 0;         // 扩展名不认、源与目标相同或复制失败的数量
	std::string target_directory; // 最近一次用到的目标目录（仅用于提示）
	std::string last_error;       // 最近一次复制失败的错误文本
};

// 认领窗口句柄并开启/关闭 WM_DROPFILES。
// 必须在 SetWindowLongPtrW 之后调用 enable；窗口销毁前调用 disable（见 draw_gui 的光标钩子与 deinit_gui）。
// enable/disable 通过投递窗口消息在消息线程调用 DragAcceptFiles，避免与输入锁死锁；
// disable_sync 仅用于卸载窗口过程前需要立即撤销接收状态的场景。
void zm_dropfiles_enable(HWND hwnd);
void zm_dropfiles_disable(HWND hwnd);
void zm_dropfiles_disable_sync(HWND hwnd);

// 由窗口过程调用：把 WM_DROPFILES 里的路径收进待处理队列，返回是否已消费该消息
bool zm_dropfiles_handle_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// 取出并清空待处理队列（渲染线程调用）
std::vector<std::filesystem::path> zm_dropfiles_take();

// 把队列里的文件按扩展名分发到 Shaders / Textures 目录；
// 返回 true 表示有文件被装入（调用方据此触发一次 reload_effects）
bool zm_process_dropped_files(const std::vector<std::filesystem::path> &effect_search_paths, const std::vector<std::filesystem::path> &texture_search_paths, const std::filesystem::path &base_path, zm_drop_result &out);

// ---- gui_ime.cpp ----
COLORREF ime_opaque_bg_from_u32(ImU32 col);
COLORREF ime_text_color_from_style();
void open_ime_input_dialog(const char *initial_text, int pos_x, int pos_y, int edit_width, int edit_height, const wchar_t *font_path, int font_size, COLORREF bg_color, COLORREF text_color, bool for_config_path = false);

// ---- gui_fx_annotation.cpp ----
// ZM: 修改效果文件前是否自动备份（设置页开关，定义在 runtime_gui.cpp）
extern bool g_zm_auto_backup_fx;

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
bool find_technique_annotation_region(const std::filesystem::path &source_file, const std::string &tech_name, technique_annotation_info &out_info);
bool write_technique_file(const std::filesystem::path &source_file, const std::string &content);
bool toggle_technique_hidden_annotation(const std::filesystem::path &source_file, const std::string &tech_name);
bool is_valid_ui_group(const std::string &value);
bool set_technique_ui_group_annotation(const std::filesystem::path &source_file, const std::string &tech_name, const std::string &group_value);

// ---- gui_config_guide.cpp ----
bool save_config_guide_file(int mode, const std::filesystem::path &base_path);
void load_config_guide_state();
std::filesystem::path resolve_config_mode_base_path(int mode, const std::filesystem::path &base_path);
void seed_config_ini_for_mode(int mode, const std::filesystem::path &base_path);
