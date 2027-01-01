/*
* Copyright (C) 2014 Patrick Mours
* SPDX-License-Identifier: BSD-3-Clause
*/

#pragma once

#include "reshade_api.hpp"
#include "imgui.h" // ImGuiMouseCursor_COUNT
#include <windows.h> // WNDPROC
#include <atomic>
#include <mutex>
#include <string>
#include <filesystem>

// 自定义光标皮肤条目（定义迁出自 runtime_gui.cpp，供 gui_visual.cpp 填充、runtime_gui.cpp 绘制）
struct cursor_skin_entry {
	reshade::api::resource tex = {};
	reshade::api::resource_view srv = {};
	int w = 0;
	int h = 0;
	int hot_x = 0;
	int hot_y = 0;
	bool loaded = false;
};

// ---- 光标皮肤状态 ----
inline cursor_skin_entry s_cursor_skins[ImGuiMouseCursor_COUNT];
inline bool s_skins_loaded_global = false;
inline std::atomic<WNDPROC> s_orig_wnd_proc { nullptr }; // 游戏消息线程读取、渲染线程写入，必须原子
inline bool s_wnd_hooked = false; // 窗口过程是否已被 cursor_wnd_proc 子类化（draw_gui 懒装、deinit_gui 撤销）
inline std::atomic<bool> s_hide_system_cursor { false };

// ---- 界面背景图状态（gui_visual.cpp 加载/绘制，runtime_gui.cpp 配置读写与设置页） ----
inline std::filesystem::path s_bg_image_path;            // 用户自定义界面背景图路径（持久化到 ini）
inline float s_bg_image_opacity = 1.0f;                  // 背景图不透明度
inline bool s_bg_reload_needed = false;                  // 背景图需重新加载（路径/开关变更时）
inline bool s_bg_image_load_failed = false;              // 背景图加载失败标记（避免每帧重试）
inline reshade::api::resource      s_bg_tex = {};        // 背景图 GPU 纹理
inline reshade::api::resource_view s_bg_srv = {};        // 背景图 SRV
inline int s_bg_width = 0;                               // 背景图原始宽度
inline int s_bg_height = 0;                              // 背景图原始高度
inline int s_bg_image_mode = 1;                          // 背景图自适应模式：0=拉伸 1=适应 2=填充 3=平铺
inline float s_bg_tile_scale = 1.0f;                     // 平铺模式下的图块缩放（相对原始尺寸）
static float s_bg_offset_x = 0.0f;                       // 背景图水平偏移（像素）
static float s_bg_offset_y = 0.0f;                       // 背景图垂直偏移（像素）

// ---- Logo 加载进度动画状态（gui_visual.cpp 专用资源，runtime_gui.cpp 销毁） ----
// === Logo 加载进度纹理 ===
inline reshade::api::resource      s_logo_tex = {};
inline reshade::api::resource_view s_logo_srv = {};
inline int s_logo_width = 0;   // Logo 原始像素宽度
inline int s_logo_height = 0;  // Logo 原始像素高度

// === Logo 中心纹理（始终显示） ===
inline reshade::api::resource      s_logo_overlay_tex = {};
inline reshade::api::resource_view s_logo_overlay_srv = {};

// === Logo 内容感知进度网格（跳过中心与四角空白） ===
// 仅记录"有内容"的格子及该格子的出现阈值；空白格阈值置 -1，永不点亮。
constexpr int LOGO_REVEAL_GRID = 32;                                      // 每边网格数（越大越精细）
inline float     s_logo_cell_reveal[LOGO_REVEAL_GRID * LOGO_REVEAL_GRID];   // 每格出现阈值，<0 表示空白格
inline bool      s_logo_reveal_ready = false;                                // 网格是否已计算

// ---- IME 对话框共享状态（gui_ime.cpp 写、runtime_gui.cpp 读；其余 IME 静态留在 gui_ime.cpp） ----
inline std::mutex         s_ime_mutex;
inline std::string        s_ime_result;
inline std::atomic<bool>  s_ime_is_group_edit { false };  // 新增：标记当前是否为组标签编辑模式
inline std::atomic<bool>  s_ime_active { false };
inline std::atomic<bool>  s_ime_filter_pending { false };
inline int                s_ime_edit_width = 300;
inline int                s_ime_edit_height = 25;
inline std::atomic<bool>  s_ime_clear_pending { false };
inline std::atomic<int>  s_ime_target_x { 0 };
inline std::atomic<int>  s_ime_target_y { 0 };
inline std::atomic<bool> s_ime_pos_update { false };

// ---- 组标签编辑通道（gui_ime.cpp 写、runtime_gui.cpp 读） ----
// === 组标签编辑状态（独立 IME 通道）===
inline bool s_group_ime_edit_active = false;       // 是否处于组标签编辑模式
inline std::string s_group_ime_tech;               // 正在编辑的 technique 名称
inline std::filesystem::path s_group_ime_source;   // 正在编辑的 fx 文件路径
inline std::mutex s_group_ime_mutex;               // 结果互斥锁（IME 线程写入、UI 线程读取）
inline std::string s_group_ime_result;             // IME 输入结果
inline bool s_group_ime_done = false;              // IME 对话框已关闭，等待处理

// ---- 配置引导页共享状态（gui_config_guide.cpp 与 runtime_gui.cpp 设置页共用） ----
inline bool s_config_guide_fallback = false;
inline int  s_config_mode = -1;                        // -1 = 尚未从引导文件读取
inline std::filesystem::path s_config_base_path;       // 模式 2 的自定义路径
inline bool s_config_guide_missing = true;             // 引导文件当前是否存在
