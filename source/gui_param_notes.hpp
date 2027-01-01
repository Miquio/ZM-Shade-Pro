/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#pragma once

// 参数备注与收藏的本地持久化（sidecar 文件，不写回 .fx）
// 存储位置: <base_path>/ZM-Params.ini
// 键格式:   "<效果文件名>|<变量名>"

// ZM: 参数备注与收藏（功能建议 #7 的 sidecar 部分）。
//
// 存到 base path 下的 "ZM-Params.ini"，绝不写回 .fx 源文件：
// .fx 经常被上游更新，任何写回都会产生冲突；而备注纯属本地偏好。
// 其中 [Favorites] 是「收藏」集合，[Notes] 是「备注」文本，
// 键统一为「效果文件名|变量名」，用变量名而不是下标，避免重载后错位。

#include <string>
#include <unordered_map>
#include <filesystem>

// 返回备注文本，没有备注时返回空串
const std::string &zm_param_note(const std::string &effect_name, const std::string &variable_name);

// 写入备注（空串表示删除该条）
void zm_param_set_note(const std::string &effect_name, const std::string &variable_name, const std::string &note);

// 是否被收藏
bool zm_param_is_favorite(const std::string &effect_name, const std::string &variable_name);

// 切换收藏状态，返回切换后的状态
bool zm_param_toggle_favorite(const std::string &effect_name, const std::string &variable_name);

// 当前副作用范围内的收藏计数（用于开关上的角标）
size_t zm_param_favorite_count();

// 从磁盘加载 / 保存到磁盘（base_path 为空表示无法定位，调用方无需处理）
void zm_param_notes_load(const std::filesystem::path &base_path);
void zm_param_notes_save(const std::filesystem::path &base_path);

// 是否有尚未落盘的改动（由 GUI 帧循环统一刷盘，避免每敲一个字就写文件）
bool zm_param_notes_dirty();
