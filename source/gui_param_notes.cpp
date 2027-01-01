/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "gui_param_notes.hpp"
#include "ini_file.hpp"

#include <cstddef>
#include <utility>
#include <vector>

namespace
{
	// 键 = 效果文件名 + '|' + 变量名。
	// 效果文件名与变量名都不含 '|'，因此不会歧义。
	std::string make_key(const std::string &effect_name, const std::string &variable_name)
	{
		std::string key;
		key.reserve(effect_name.size() + variable_name.size() + 1);
		key += effect_name;
		key += '|';
		key += variable_name;
		return key;
	}

	std::unordered_map<std::string, std::string> s_notes;
	std::unordered_map<std::string, bool> s_favorites;
	std::filesystem::path s_loaded_from;
	bool s_dirty = false;
}

const std::string &zm_param_note(const std::string &effect_name, const std::string &variable_name)
{
	static const std::string empty;
	const auto it = s_notes.find(make_key(effect_name, variable_name));
	return it != s_notes.end() ? it->second : empty;
}

void zm_param_set_note(const std::string &effect_name, const std::string &variable_name, const std::string &note)
{
	const std::string key = make_key(effect_name, variable_name);
	const auto it = s_notes.find(key);

	if (note.empty())
	{
		if (it != s_notes.end())
		{
			s_notes.erase(it);
			s_dirty = true;
		}
		return;
	}

	if (it == s_notes.end())
	{
		s_notes.emplace(key, note);
		s_dirty = true;
	}
	else if (it->second != note)
	{
		it->second = note;
		s_dirty = true;
	}
}

bool zm_param_is_favorite(const std::string &effect_name, const std::string &variable_name)
{
	const auto it = s_favorites.find(make_key(effect_name, variable_name));
	return it != s_favorites.end() && it->second;
}

bool zm_param_toggle_favorite(const std::string &effect_name, const std::string &variable_name)
{
	const std::string key = make_key(effect_name, variable_name);
	const bool state = !zm_param_is_favorite(effect_name, variable_name);
	if (state)
		s_favorites[key] = true;
	else
		s_favorites.erase(key);
	s_dirty = true;
	return state;
}

size_t zm_param_favorite_count()
{
	size_t count = 0;
	for (const auto &entry : s_favorites)
		if (entry.second)
			count++;
	return count;
}

bool zm_param_notes_dirty()
{
	return s_dirty;
}

void zm_param_notes_load(const std::filesystem::path &base_path)
{
	if (base_path.empty() || !base_path.is_absolute() || s_loaded_from == base_path)
		return;
	s_loaded_from = base_path;

	const std::filesystem::path notes_path = base_path / L"ZM-Params.ini";

	std::error_code ec;
	if (!std::filesystem::exists(notes_path, ec))
		return; // 首次运行，无 sidecar 文件

	// load_cache 内部构造时已读取文件；此处直接取缓存即可。
	// ini_file 没有「枚举键」的接口，所以 [Notes]/[Favorites] 各自用一个 "Entries" 键
	// 存放「键=值」列表（ini_file 的 vector<pair<string,string>> 读写形式正是这个语义）。
	reshade::ini_file &file = reshade::ini_file::load_cache(notes_path);

	std::vector<std::pair<std::string, std::string>> entries;
	if (file.get("Notes", "Entries", entries))
	{
		for (std::pair<std::string, std::string> &entry : entries)
		{
			if (!entry.first.empty() && !entry.second.empty())
				s_notes.emplace(std::move(entry.first), std::move(entry.second));
		}
	}

	entries.clear();
	if (file.get("Favorites", "Entries", entries))
	{
		for (std::pair<std::string, std::string> &entry : entries)
		{
			if (!entry.first.empty())
				s_favorites.emplace(std::move(entry.first), true);
		}
	}
}

void zm_param_notes_save(const std::filesystem::path &base_path)
{
	if (!s_dirty || base_path.empty() || !base_path.is_absolute())
		return;

	const std::filesystem::path notes_path = base_path / L"ZM-Params.ini";

	reshade::ini_file &file = reshade::ini_file::load_cache(notes_path);

	std::vector<std::pair<std::string, std::string>> entries;
	entries.reserve(s_notes.size());
	for (const auto &entry : s_notes)
		entries.emplace_back(entry.first, entry.second);
	file.set("Notes", "Entries", std::move(entries));

	entries.clear();
	entries.reserve(s_favorites.size());
	for (const auto &entry : s_favorites)
		if (entry.second)
			entries.emplace_back(entry.first, std::string());
	file.set("Favorites", "Entries", std::move(entries));

	// save() 失败（例如文件被外部改写）时保留 dirty 标记，下帧继续尝试
	if (file.save())
		s_dirty = false;
}
