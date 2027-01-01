/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#if RESHADE_GUI

#include "gui_helpers.hpp"
#include <windows.h> // SH_DENYNO
#include <filesystem>
#include <string>
#include <vector>
#include <fstream>
#include <cstdio>
#include <cstring>
#include <algorithm>

/// <summary>

/// <summary>
/// 在 fx 文件中定位 technique 的注释区（<...>）位置。
/// 返回 false 表示定位失败（文件无法读取、technique 未找到等）。
/// </summary>
/// 在 [from, end) 范围内查找第一个不在字符串字面量内部的字符。
/// 支持 \" 与 \\ 转义：字符串内部遇反斜杠转义时不改变进出字符串状态。
/// 找到时返回 true 并把命中位置写入 out_pos，否则返回 false。
static bool find_unquoted_char(const std::string &text, size_t from, size_t end, char target, size_t &out_pos)
{
	bool inside_string = false;
	bool escaped = false;
	for (size_t i = from; i < end; ++i)
	{
		const char c = text[i];
		if (escaped)
		{
			escaped = false; // 转义序列的第二个字符不参与定界判断
			continue;
		}
		if (c == '\\' && inside_string)
		{
			escaped = true;
			continue;
		}
		if (c == '"')
			inside_string = !inside_string;
		else if (c == target && !inside_string)
		{
			out_pos = i;
			return true;
		}
	}
	return false;
}

bool find_technique_annotation_region(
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

		// 找到对应的 >（排除字符串字面量内部的 >，支持 \" 转义）
		size_t cand_end = std::string::npos;
		size_t gt_pos = std::string::npos;
		if (find_unquoted_char(out_info.content, cand_start + 1, out_info.content.size(), '>', gt_pos))
			cand_end = gt_pos;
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
bool write_technique_file(const std::filesystem::path &source_file, const std::string &content)
{
	// 滚动备份：当前文件与最近一份备份相同时（自上次备份后未再变化）跳过本次备份，
	// 否则以时间戳为后缀生成备份（最多保留 5 份，超出时淘汰最旧），并同时刷新固定名 .bak 以兼容原有恢复路径
	if (g_zm_auto_backup_fx)
	{
		std::error_code backup_ec;

		const std::filesystem::path latest_backup = source_file.wstring() + L".bak";

		bool need_backup = true;
		std::ifstream latest_in(latest_backup, std::ios::binary);
		if (latest_in)
		{
			const std::string prev((std::istreambuf_iterator<char>(latest_in)), std::istreambuf_iterator<char>());
			latest_in.close();

			std::ifstream cur_in(source_file, std::ios::binary);
			if (cur_in)
			{
				const std::string cur((std::istreambuf_iterator<char>(cur_in)), std::istreambuf_iterator<char>());
				if (cur == prev)
					need_backup = false; // 磁盘内容与最近备份一致，无需新增备份
			}
		}

		if (need_backup)
		{
			SYSTEMTIME st;
			GetLocalTime(&st);
			wchar_t stamp[40];
			swprintf(stamp, 40, L".bak_%04u%02u%02u_%02u%02u%02u",
				st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

			std::filesystem::copy_file(source_file, source_file.wstring() + stamp, std::filesystem::copy_options::overwrite_existing, backup_ec);
			std::filesystem::copy_file(source_file, latest_backup, std::filesystem::copy_options::overwrite_existing, backup_ec);

			// 轮转：按名字排序即按时间排序（定宽时间戳），保留最新 5 份
			const std::wstring prefix = source_file.wstring() + L".bak_";
			const std::filesystem::path parent = source_file.has_parent_path() ? source_file.parent_path() : std::filesystem::path(L".");
			std::vector<std::filesystem::path> backups;
			try
			{
				for (const std::filesystem::directory_entry &entry : std::filesystem::directory_iterator(parent))
				{
					const std::wstring name = entry.path().wstring();
					if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0)
						backups.push_back(entry.path());
				}
			}
			catch (...)
			{
				// 目录枚举失败不影响主写入流程
			}
			std::sort(backups.begin(), backups.end());
			if (backups.size() > 5)
			{
				const size_t remove_count = backups.size() - 5;
				for (size_t i = 0; i < remove_count; ++i)
					std::filesystem::remove(backups[i], backup_ec);
			}
		}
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

bool toggle_technique_hidden_annotation(const std::filesystem::path &source_file, const std::string &tech_name)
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
				// 精确解析布尔值：去除空白后按词比较，避免 "hidden = 10;" 这类数值被误判为 true
				std::string val = info.content.substr(eq_pos + 1, semi_pos - eq_pos - 1);
				{
					const size_t b = val.find_first_not_of(" \t\r\n");
					const size_t e = val.find_last_not_of(" \t\r\n");
					val = (b == std::string::npos) ? std::string() : val.substr(b, e - b + 1);
				}
				const bool current = (val == "true" || val == "TRUE" || val == "1");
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
bool is_valid_ui_group(const std::string &value)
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
bool set_technique_ui_group_annotation(const std::filesystem::path &source_file, const std::string &tech_name, const std::string &group_value)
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

				// 找到参数末尾的分号，跳过字符串值内部的 ;（支持 \" 转义）
				size_t semi = std::string::npos;
				{
					size_t cand_semi = std::string::npos;
					if (find_unquoted_char(info.content, group_pos, info.ann_end, ';', cand_semi))
						semi = cand_semi;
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
					// 跳过字符串值内部的 ;（支持 \" 转义）
					size_t cand_semi = std::string::npos;
					if (find_unquoted_char(info.content, eq + 1, info.ann_end, ';', cand_semi))
						semi = cand_semi;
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
				// ui_label 的值是字符串字面量，跳过其内部的 ;（支持 \" 转义）
				size_t label_semi = std::string::npos;
				size_t cand_semi = std::string::npos;
				if (find_unquoted_char(info.content, label_pos, info.ann_end, ';', cand_semi))
					label_semi = cand_semi;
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

#endif // RESHADE_GUI
