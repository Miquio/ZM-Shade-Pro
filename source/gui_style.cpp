/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#if RESHADE_GUI

#include "runtime.hpp"
#include "ini_file.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_code_editor.hpp"

void reshade::runtime::load_custom_style()
{
	const ini_file &config = ini_file::load_cache(_config_path);

	ImVec4 *const colors = _imgui_context->Style.Colors;
	switch (_style_index)
	{
	case 0:
		ImGui::StyleColorsDark(&_imgui_context->Style);
		break;
	case 1:
		ImGui::StyleColorsLight(&_imgui_context->Style);
		break;
	case 2:
		colors[ImGuiCol_Text] = ImVec4(0.862745f, 0.862745f, 0.862745f, 1.00f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.58f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.117647f, 0.117647f, 0.117647f, 1.00f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.00f);
		colors[ImGuiCol_Border] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.30f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.00f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.470588f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.588235f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.45f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.35f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.58f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.57f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.00f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.31f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.78f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.117647f, 0.117647f, 0.117647f, 0.92f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.80f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.784314f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_Button] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.44f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.86f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_Header] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.76f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.86f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_Separator] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.32f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.78f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.862745f, 0.862745f, 0.862745f, 1.00f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.20f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.78f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_Tab] = colors[ImGuiCol_Button];
		colors[ImGuiCol_TabSelected] = colors[ImGuiCol_ButtonActive];
		colors[ImGuiCol_TabSelectedOverline] = colors[ImGuiCol_ButtonActive];
		colors[ImGuiCol_TabHovered] = colors[ImGuiCol_ButtonHovered];
		colors[ImGuiCol_TabDimmed] = ImLerp(colors[ImGuiCol_Tab], colors[ImGuiCol_TitleBg], 0.80f);
		colors[ImGuiCol_TabDimmedSelected] = ImLerp(colors[ImGuiCol_TabSelected], colors[ImGuiCol_TitleBg], 0.40f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = colors[ImGuiCol_TabDimmedSelected];
		colors[ImGuiCol_DockingPreview] = colors[ImGuiCol_Header] * ImVec4(1.0f, 1.0f, 1.0f, 0.7f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.20f, 0.20f, 0.20f, 1.00f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.63f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.63f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.43f);
		break;
	case 3: // Solarized Dark（补齐：此前 3/4 落到 default 分支，读 STYLE 配置键，未保存时显示为未初始化颜色）
	{
		const ImVec4 accent(0.149020f, 0.545098f, 0.823529f, 1.00f); // Solarized blue #268bd2
		colors[ImGuiCol_Text] = ImVec4(0.513725f, 0.631373f, 0.631373f, 1.00f);    // base0 #839496
		colors[ImGuiCol_TextDisabled] = ImVec4(0.345098f, 0.431373f, 0.458824f, 1.00f); // base01 #586e75
		colors[ImGuiCol_WindowBg] = ImVec4(0.000000f, 0.168627f, 0.211765f, 1.00f); // base03 #002b36
		colors[ImGuiCol_ChildBg] = ImVec4(0.027451f, 0.211765f, 0.258824f, 1.00f);  // base02 #073642
		colors[ImGuiCol_Border] = ImVec4(0.345098f, 0.431373f, 0.458824f, 0.50f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.027451f, 0.211765f, 0.258824f, 1.00f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(accent.x, accent.y, accent.z, 0.47f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(accent.x, accent.y, accent.z, 0.59f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.000000f, 0.168627f, 0.211765f, 1.00f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.000000f, 0.168627f, 0.211765f, 0.75f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(accent.x * 0.6f, accent.y * 0.6f, accent.z * 0.6f, 1.00f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.027451f, 0.211765f, 0.258824f, 1.00f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.000000f, 0.168627f, 0.211765f, 1.00f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(accent.x, accent.y, accent.z, 0.31f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(accent.x, accent.y, accent.z, 0.78f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.000000f, 0.168627f, 0.211765f, 0.94f);
		colors[ImGuiCol_CheckMark] = ImVec4(accent.x, accent.y, accent.z, 0.90f);
		colors[ImGuiCol_SliderGrab] = ImVec4(accent.x, accent.y, accent.z, 0.78f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_Button] = ImVec4(accent.x, accent.y, accent.z, 0.44f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(accent.x, accent.y, accent.z, 0.86f);
		colors[ImGuiCol_ButtonActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_Header] = ImVec4(accent.x, accent.y, accent.z, 0.76f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(accent.x, accent.y, accent.z, 0.86f);
		colors[ImGuiCol_HeaderActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_Separator] = ImVec4(0.345098f, 0.431373f, 0.458824f, 0.50f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.345098f, 0.431373f, 0.458824f, 0.78f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.345098f, 0.431373f, 0.458824f, 1.00f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(accent.x, accent.y, accent.z, 0.20f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(accent.x, accent.y, accent.z, 0.78f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_Tab] = colors[ImGuiCol_Button];
		colors[ImGuiCol_TabSelected] = colors[ImGuiCol_ButtonActive];
		colors[ImGuiCol_TabSelectedOverline] = colors[ImGuiCol_ButtonActive];
		colors[ImGuiCol_TabHovered] = colors[ImGuiCol_ButtonHovered];
		colors[ImGuiCol_TabDimmed] = ImLerp(colors[ImGuiCol_Tab], colors[ImGuiCol_TitleBg], 0.80f);
		colors[ImGuiCol_TabDimmedSelected] = ImLerp(colors[ImGuiCol_TabSelected], colors[ImGuiCol_TitleBg], 0.40f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = colors[ImGuiCol_TabDimmed];
		colors[ImGuiCol_DockingPreview] = colors[ImGuiCol_Header] * ImVec4(1.0f, 1.0f, 1.0f, 0.7f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.000000f, 0.168627f, 0.211765f, 1.00f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.513725f, 0.631373f, 0.631373f, 0.63f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.513725f, 0.631373f, 0.631373f, 0.63f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.43f);
		break;
	}
	case 4: // Solarized Light
	{
		const ImVec4 accent(0.149020f, 0.545098f, 0.823529f, 1.00f); // Solarized blue #268bd2
		colors[ImGuiCol_Text] = ImVec4(0.396078f, 0.482353f, 0.513725f, 1.00f);    // base00 #657b83
		colors[ImGuiCol_TextDisabled] = ImVec4(0.615686f, 0.701961f, 0.690196f, 1.00f); // base1 #93a1a1
		colors[ImGuiCol_WindowBg] = ImVec4(0.992157f, 0.964706f, 0.890196f, 1.00f); // base3 #fdf6e3
		colors[ImGuiCol_ChildBg] = ImVec4(0.933333f, 0.909804f, 0.835294f, 1.00f);  // base2 #eee8d5
		colors[ImGuiCol_Border] = ImVec4(0.615686f, 0.701961f, 0.690196f, 0.50f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.933333f, 0.909804f, 0.835294f, 1.00f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(accent.x, accent.y, accent.z, 0.47f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(accent.x, accent.y, accent.z, 0.59f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.933333f, 0.909804f, 0.835294f, 1.00f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.933333f, 0.909804f, 0.835294f, 0.75f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(accent.x, accent.y, accent.z, 0.60f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.933333f, 0.909804f, 0.835294f, 1.00f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.933333f, 0.909804f, 0.835294f, 1.00f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(accent.x, accent.y, accent.z, 0.31f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(accent.x, accent.y, accent.z, 0.78f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.992157f, 0.964706f, 0.890196f, 0.94f);
		colors[ImGuiCol_CheckMark] = ImVec4(accent.x, accent.y, accent.z, 0.90f);
		colors[ImGuiCol_SliderGrab] = ImVec4(accent.x, accent.y, accent.z, 0.78f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_Button] = ImVec4(accent.x, accent.y, accent.z, 0.44f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(accent.x, accent.y, accent.z, 0.86f);
		colors[ImGuiCol_ButtonActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_Header] = ImVec4(accent.x, accent.y, accent.z, 0.76f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(accent.x, accent.y, accent.z, 0.86f);
		colors[ImGuiCol_HeaderActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_Separator] = ImVec4(0.615686f, 0.701961f, 0.690196f, 0.50f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.615686f, 0.701961f, 0.690196f, 0.78f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.615686f, 0.701961f, 0.690196f, 1.00f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(accent.x, accent.y, accent.z, 0.20f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(accent.x, accent.y, accent.z, 0.78f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_Tab] = colors[ImGuiCol_Button];
		colors[ImGuiCol_TabSelected] = colors[ImGuiCol_ButtonActive];
		colors[ImGuiCol_TabSelectedOverline] = colors[ImGuiCol_ButtonActive];
		colors[ImGuiCol_TabHovered] = colors[ImGuiCol_ButtonHovered];
		colors[ImGuiCol_TabDimmed] = ImLerp(colors[ImGuiCol_Tab], colors[ImGuiCol_TitleBg], 0.80f);
		colors[ImGuiCol_TabDimmedSelected] = ImLerp(colors[ImGuiCol_TabSelected], colors[ImGuiCol_TitleBg], 0.40f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = colors[ImGuiCol_TabDimmed];
		colors[ImGuiCol_DockingPreview] = colors[ImGuiCol_Header] * ImVec4(1.0f, 1.0f, 1.0f, 0.7f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.933333f, 0.909804f, 0.835294f, 1.00f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.396078f, 0.482353f, 0.513725f, 0.63f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.396078f, 0.482353f, 0.513725f, 0.63f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(accent.x, accent.y, accent.z, 1.00f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.43f);
		break;
	}
	case 5:
		colors[ImGuiCol_Text] = ImColor(0xff969483);
		colors[ImGuiCol_TextDisabled] = ImColor(0xff756e58);
		colors[ImGuiCol_WindowBg] = ImColor(0xff362b00);
		colors[ImGuiCol_ChildBg] = ImColor();
		colors[ImGuiCol_PopupBg] = ImColor(0xfc362b00); // Customized
		colors[ImGuiCol_Border] = ImColor(0xff423607);
		colors[ImGuiCol_BorderShadow] = ImColor();
		colors[ImGuiCol_FrameBg] = ImColor(0xfc423607); // Customized
		colors[ImGuiCol_FrameBgHovered] = ImColor(0xff423607);
		colors[ImGuiCol_FrameBgActive] = ImColor(0xff423607);
		colors[ImGuiCol_TitleBg] = ImColor(0xff362b00);
		colors[ImGuiCol_TitleBgActive] = ImColor(0xff362b00);
		colors[ImGuiCol_TitleBgCollapsed] = ImColor(0xff362b00);
		colors[ImGuiCol_MenuBarBg] = ImColor(0xff423607);
		colors[ImGuiCol_ScrollbarBg] = ImColor(0xff362b00);
		colors[ImGuiCol_ScrollbarGrab] = ImColor(0xff423607);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImColor(0xff423607);
		colors[ImGuiCol_ScrollbarGrabActive] = ImColor(0xff423607);
		colors[ImGuiCol_CheckMark] = ImColor(0xff756e58);
		colors[ImGuiCol_SliderGrab] = ImColor(0xff5e5025); // Customized
		colors[ImGuiCol_SliderGrabActive] = ImColor(0xff5e5025); // Customized
		colors[ImGuiCol_Button] = ImColor(0xff423607);
		colors[ImGuiCol_ButtonHovered] = ImColor(0xff423607);
		colors[ImGuiCol_ButtonActive] = ImColor(0xff362b00);
		colors[ImGuiCol_Header] = ImColor(0xff423607);
		colors[ImGuiCol_HeaderHovered] = ImColor(0xff423607);
		colors[ImGuiCol_HeaderActive] = ImColor(0xff423607);
		colors[ImGuiCol_Separator] = ImColor(0xff423607);
		colors[ImGuiCol_SeparatorHovered] = ImColor(0xff423607);
		colors[ImGuiCol_SeparatorActive] = ImColor(0xff423607);
		colors[ImGuiCol_ResizeGrip] = ImColor(0xff423607);
		colors[ImGuiCol_ResizeGripHovered] = ImColor(0xff423607);
		colors[ImGuiCol_ResizeGripActive] = ImColor(0xff756e58);
		colors[ImGuiCol_Tab] = ImColor(0xff362b00);
		colors[ImGuiCol_TabHovered] = ImColor(0xff423607);
		colors[ImGuiCol_TabSelected] = ImColor(0xff423607);
		colors[ImGuiCol_TabSelectedOverline] = ImColor(0xff423607);
		colors[ImGuiCol_TabDimmed] = ImColor(0xff362b00);
		colors[ImGuiCol_TabDimmedSelected] = ImColor(0xff423607);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImColor(0xff423607);
		colors[ImGuiCol_DockingPreview] = ImColor(0xee837b65); // Customized
		colors[ImGuiCol_DockingEmptyBg] = ImColor();
		colors[ImGuiCol_PlotLines] = ImColor(0xff756e58);
		colors[ImGuiCol_PlotLinesHovered] = ImColor(0xff756e58);
		colors[ImGuiCol_PlotHistogram] = ImColor(0xff756e58);
		colors[ImGuiCol_PlotHistogramHovered] = ImColor(0xff756e58);
		colors[ImGuiCol_TextSelectedBg] = ImColor(0xff756e58);
		colors[ImGuiCol_DragDropTarget] = ImColor(0xff756e58);
		colors[ImGuiCol_NavCursor] = ImColor();
		colors[ImGuiCol_NavWindowingHighlight] = ImColor(0xee969483); // Customized
		colors[ImGuiCol_NavWindowingDimBg] = ImColor(0x20e3f6fd); // Customized
		colors[ImGuiCol_ModalWindowDimBg] = ImColor(0x20e3f6fd); // Customized
		break;
	case 6:
		colors[ImGuiCol_Text] = ImColor(0xff837b65);
		colors[ImGuiCol_TextDisabled] = ImColor(0xffa1a193);
		colors[ImGuiCol_WindowBg] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_ChildBg] = ImColor();
		colors[ImGuiCol_PopupBg] = ImColor(0xfce3f6fd); // Customized
		colors[ImGuiCol_Border] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_BorderShadow] = ImColor();
		colors[ImGuiCol_FrameBg] = ImColor(0xfcd5e8ee); // Customized
		colors[ImGuiCol_FrameBgHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_FrameBgActive] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TitleBg] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_TitleBgActive] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_TitleBgCollapsed] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_MenuBarBg] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ScrollbarBg] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_ScrollbarGrab] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ScrollbarGrabActive] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_CheckMark] = ImColor(0xffa1a193);
		colors[ImGuiCol_SliderGrab] = ImColor(0xffc3d3d9); // Customized
		colors[ImGuiCol_SliderGrabActive] = ImColor(0xffc3d3d9); // Customized
		colors[ImGuiCol_Button] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ButtonHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ButtonActive] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_Header] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_HeaderHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_HeaderActive] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_Separator] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_SeparatorHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_SeparatorActive] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ResizeGrip] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ResizeGripHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_ResizeGripActive] = ImColor(0xffa1a193);
		colors[ImGuiCol_Tab] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_TabHovered] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TabSelected] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TabSelectedOverline] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TabDimmed] = ImColor(0xffe3f6fd);
		colors[ImGuiCol_TabDimmedSelected] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImColor(0xffd5e8ee);
		colors[ImGuiCol_DockingPreview] = ImColor(0xeea1a193); // Customized
		colors[ImGuiCol_DockingEmptyBg] = ImColor();
		colors[ImGuiCol_PlotLines] = ImColor(0xffa1a193);
		colors[ImGuiCol_PlotLinesHovered] = ImColor(0xffa1a193);
		colors[ImGuiCol_PlotHistogram] = ImColor(0xffa1a193);
		colors[ImGuiCol_PlotHistogramHovered] = ImColor(0xffa1a193);
		colors[ImGuiCol_TextSelectedBg] = ImColor(0xffa1a193);
		colors[ImGuiCol_DragDropTarget] = ImColor(0xffa1a193);
		colors[ImGuiCol_NavCursor] = ImColor();
		colors[ImGuiCol_NavWindowingHighlight] = ImColor(0xee837b65); // Customized
		colors[ImGuiCol_NavWindowingDimBg] = ImColor(0x20362b00); // Customized
		colors[ImGuiCol_ModalWindowDimBg] = ImColor(0x20362b00); // Customized
		break;
	case 7:
		colors[ImGuiCol_Text] = ImColor(0xff6b4a57);
		colors[ImGuiCol_TextDisabled] = ImColor(0xffb79ba6);
		colors[ImGuiCol_WindowBg] = ImColor(0xfffff0f5);
		colors[ImGuiCol_ChildBg] = ImColor(0x00fff0f5);
		colors[ImGuiCol_PopupBg] = ImColor(0xfdfaf0f5);
		colors[ImGuiCol_Border] = ImColor(0xfff3d9e2);
		colors[ImGuiCol_BorderShadow] = ImColor();
		colors[ImGuiCol_FrameBg] = ImColor(0xfdfbe4ec);
		colors[ImGuiCol_FrameBgHovered] = ImColor(0xfff6d3df);
		colors[ImGuiCol_FrameBgActive] = ImColor(0xfff6d3df);
		colors[ImGuiCol_TitleBg] = ImColor(0xfffff0f5);
		colors[ImGuiCol_TitleBgActive] = ImColor(0xfffbe4ec);
		colors[ImGuiCol_TitleBgCollapsed] = ImColor(0xfffff0f5);
		colors[ImGuiCol_MenuBarBg] = ImColor(0xfffbe4ec);
		colors[ImGuiCol_ScrollbarBg] = ImColor(0xfffff0f5);
		colors[ImGuiCol_ScrollbarGrab] = ImColor(0xfff6d3df);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImColor(0xffecc0d0);
		colors[ImGuiCol_ScrollbarGrabActive] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_CheckMark] = ImColor(0xffd1698c);
		colors[ImGuiCol_SliderGrab] = ImColor(0xffe8a7bd);
		colors[ImGuiCol_SliderGrabActive] = ImColor(0xffd1698c);
		colors[ImGuiCol_Button] = ImColor(0xfffbe4ec);
		colors[ImGuiCol_ButtonHovered] = ImColor(0xfff6d3df);
		colors[ImGuiCol_ButtonActive] = ImColor(0xffecc0d0);
		colors[ImGuiCol_Header] = ImColor(0xfff6d3df);
		colors[ImGuiCol_HeaderHovered] = ImColor(0xffecc0d0);
		colors[ImGuiCol_HeaderActive] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_Separator] = ImColor(0xfff3d9e2);
		colors[ImGuiCol_SeparatorHovered] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_SeparatorActive] = ImColor(0xffd1698c);
		colors[ImGuiCol_ResizeGrip] = ImColor(0xfff6d3df);
		colors[ImGuiCol_ResizeGripHovered] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_ResizeGripActive] = ImColor(0xffd1698c);
		colors[ImGuiCol_Tab] = ImColor(0xfffff0f5);
		colors[ImGuiCol_TabHovered] = ImColor(0xfff6d3df);
		colors[ImGuiCol_TabSelected] = ImColor(0xfff6d3df);
		colors[ImGuiCol_TabSelectedOverline] = ImColor(0xffe0a9bd);
		colors[ImGuiCol_TabDimmed] = ImColor(0xfffff0f5);
		colors[ImGuiCol_TabDimmedSelected] = ImColor(0xfff6d3df);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImColor(0xfff6d3df);
		colors[ImGuiCol_DockingPreview] = ImColor(0xeee0a9bd);
		colors[ImGuiCol_DockingEmptyBg] = ImColor();
		colors[ImGuiCol_PlotLines] = ImColor(0xffd1698c);
		colors[ImGuiCol_PlotLinesHovered] = ImColor(0xffb0506e);
		colors[ImGuiCol_PlotHistogram] = ImColor(0xffd1698c);
		colors[ImGuiCol_PlotHistogramHovered] = ImColor(0xffb0506e);
		colors[ImGuiCol_TextSelectedBg] = ImColor(0xfff19cb8);
		colors[ImGuiCol_DragDropTarget] = ImColor(0xffd1698c);
		colors[ImGuiCol_NavCursor] = ImColor();
		colors[ImGuiCol_NavWindowingHighlight] = ImColor(0xeee8a7bd);
		colors[ImGuiCol_NavWindowingDimBg] = ImColor(0x40bf7a94);
		colors[ImGuiCol_ModalWindowDimBg] = ImColor(0x40bf7a94);
		break;
	case 8: // Nord
		colors[ImGuiCol_Text] = ImVec4(0.847059f, 0.870588f, 0.913725f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.847059f, 0.870588f, 0.913725f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.298039f, 0.337255f, 0.415686f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.262745f, 0.298039f, 0.368627f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.298039f, 0.337255f, 0.415686f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.262745f, 0.298039f, 0.368627f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.298039f, 0.337255f, 0.415686f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.505882f, 0.631373f, 0.756863f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.298039f, 0.337255f, 0.415686f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.505882f, 0.631373f, 0.756863f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.560784f, 0.737255f, 0.733333f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.262745f, 0.298039f, 0.368627f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.298039f, 0.337255f, 0.415686f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.231373f, 0.258824f, 0.321569f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.231373f, 0.258824f, 0.321569f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.505882f, 0.631373f, 0.756863f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.180392f, 0.203922f, 0.250980f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.505882f, 0.631373f, 0.756863f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.505882f, 0.631373f, 0.756863f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.505882f, 0.631373f, 0.756863f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.533333f, 0.752941f, 0.815686f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.533333f, 0.752941f, 0.815686f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 9: // Dracula
		colors[ImGuiCol_Text] = ImVec4(0.972549f, 0.972549f, 0.949020f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.972549f, 0.972549f, 0.949020f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.384314f, 0.447059f, 0.643137f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.305882f, 0.321569f, 0.439216f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.384314f, 0.447059f, 0.643137f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.129412f, 0.133333f, 0.172549f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.129412f, 0.133333f, 0.172549f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.266667f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.305882f, 0.321569f, 0.439216f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.384314f, 0.447059f, 0.643137f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.313725f, 0.980392f, 0.482353f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.741176f, 0.576471f, 0.976471f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.384314f, 0.447059f, 0.643137f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.741176f, 0.576471f, 0.976471f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.545098f, 0.913725f, 0.992157f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.305882f, 0.321569f, 0.439216f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.384314f, 0.447059f, 0.643137f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.266667f, 0.278431f, 0.352941f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.266667f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.266667f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.741176f, 0.576471f, 0.976471f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.156863f, 0.164706f, 0.211765f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.741176f, 0.576471f, 0.976471f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.741176f, 0.576471f, 0.976471f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.741176f, 0.576471f, 0.976471f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(1.000000f, 0.474510f, 0.776471f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.000000f, 0.474510f, 0.776471f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 10: // Monokai
		colors[ImGuiCol_Text] = ImVec4(0.972549f, 0.972549f, 0.949020f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.972549f, 0.972549f, 0.949020f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.458824f, 0.443137f, 0.368627f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.290196f, 0.278431f, 0.235294f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.286275f, 0.282353f, 0.243137f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.117647f, 0.121569f, 0.109804f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.117647f, 0.121569f, 0.109804f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.243137f, 0.239216f, 0.196078f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.290196f, 0.278431f, 0.235294f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.286275f, 0.282353f, 0.243137f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.976471f, 0.149020f, 0.447059f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.458824f, 0.443137f, 0.368627f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.976471f, 0.149020f, 0.447059f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.650980f, 0.886275f, 0.180392f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.290196f, 0.278431f, 0.235294f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.286275f, 0.282353f, 0.243137f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.243137f, 0.239216f, 0.196078f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.243137f, 0.239216f, 0.196078f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.243137f, 0.239216f, 0.196078f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.976471f, 0.149020f, 0.447059f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.152941f, 0.156863f, 0.133333f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.976471f, 0.149020f, 0.447059f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.976471f, 0.149020f, 0.447059f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.976471f, 0.149020f, 0.447059f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.992157f, 0.592157f, 0.121569f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.992157f, 0.592157f, 0.121569f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 11: // Gruvbox Dark
		colors[ImGuiCol_Text] = ImVec4(0.921569f, 0.858824f, 0.698039f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.921569f, 0.858824f, 0.698039f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.313725f, 0.286275f, 0.270588f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.313725f, 0.286275f, 0.270588f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.400000f, 0.360784f, 0.329412f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.196078f, 0.188235f, 0.184314f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.196078f, 0.188235f, 0.184314f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.235294f, 0.219608f, 0.211765f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.313725f, 0.286275f, 0.270588f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.400000f, 0.360784f, 0.329412f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.721569f, 0.733333f, 0.149020f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.313725f, 0.286275f, 0.270588f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.996078f, 0.501961f, 0.098039f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.839216f, 0.364706f, 0.054902f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.313725f, 0.286275f, 0.270588f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.400000f, 0.360784f, 0.329412f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.235294f, 0.219608f, 0.211765f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.235294f, 0.219608f, 0.211765f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.235294f, 0.219608f, 0.211765f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.996078f, 0.501961f, 0.098039f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.996078f, 0.501961f, 0.098039f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.996078f, 0.501961f, 0.098039f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.996078f, 0.501961f, 0.098039f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.980392f, 0.741176f, 0.184314f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.980392f, 0.741176f, 0.184314f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 12: // Tokyo Night
		colors[ImGuiCol_Text] = ImVec4(0.752941f, 0.792157f, 0.960784f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.752941f, 0.792157f, 0.960784f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.231373f, 0.258824f, 0.380392f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.184314f, 0.207843f, 0.286275f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.231373f, 0.258824f, 0.380392f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.086275f, 0.086275f, 0.117647f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.086275f, 0.086275f, 0.117647f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.141176f, 0.156863f, 0.231373f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.184314f, 0.207843f, 0.286275f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.231373f, 0.258824f, 0.380392f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.619608f, 0.807843f, 0.415686f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.478431f, 0.635294f, 0.968627f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.231373f, 0.258824f, 0.380392f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.478431f, 0.635294f, 0.968627f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.733333f, 0.603922f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.184314f, 0.207843f, 0.286275f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.231373f, 0.258824f, 0.380392f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.141176f, 0.156863f, 0.231373f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.141176f, 0.156863f, 0.231373f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.141176f, 0.156863f, 0.231373f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.478431f, 0.635294f, 0.968627f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.101961f, 0.105882f, 0.149020f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.478431f, 0.635294f, 0.968627f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.478431f, 0.635294f, 0.968627f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.478431f, 0.635294f, 0.968627f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.490196f, 0.811765f, 1.000000f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.490196f, 0.811765f, 1.000000f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	case 13: // Catppuccin Mocha
		colors[ImGuiCol_Text] = ImVec4(0.803922f, 0.839216f, 0.956863f, 1.000000f);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.803922f, 0.839216f, 0.956863f, 0.500000f);
		colors[ImGuiCol_WindowBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_ChildBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 0.000000f);
		colors[ImGuiCol_PopupBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 0.950000f);
		colors[ImGuiCol_Border] = ImVec4(0.270588f, 0.278431f, 0.352941f, 0.600000f);
		colors[ImGuiCol_BorderShadow] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_FrameBg] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.900000f);
		colors[ImGuiCol_FrameBgHovered] = ImVec4(0.270588f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_FrameBgActive] = ImVec4(0.345098f, 0.356863f, 0.439216f, 1.000000f);
		colors[ImGuiCol_TitleBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_TitleBgActive] = ImVec4(0.094118f, 0.094118f, 0.145098f, 1.000000f);
		colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_MenuBarBg] = ImVec4(0.094118f, 0.094118f, 0.145098f, 1.000000f);
		colors[ImGuiCol_ScrollbarBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.192157f, 0.196078f, 0.266667f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.270588f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.345098f, 0.356863f, 0.439216f, 1.000000f);
		colors[ImGuiCol_CheckMark] = ImVec4(0.650980f, 0.890196f, 0.631373f, 1.000000f);
		colors[ImGuiCol_SliderGrab] = ImVec4(0.537255f, 0.705882f, 0.980392f, 1.000000f);
		colors[ImGuiCol_SliderGrabActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Button] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.700000f);
		colors[ImGuiCol_ButtonHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_ButtonActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Header] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.800000f);
		colors[ImGuiCol_HeaderHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 0.800000f);
		colors[ImGuiCol_HeaderActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Separator] = ImVec4(0.270588f, 0.278431f, 0.352941f, 0.600000f);
		colors[ImGuiCol_SeparatorHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_SeparatorActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_ResizeGrip] = ImVec4(0.537255f, 0.705882f, 0.980392f, 0.200000f);
		colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_ResizeGripActive] = ImVec4(0.796078f, 0.650980f, 0.968627f, 1.000000f);
		colors[ImGuiCol_Tab] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.600000f);
		colors[ImGuiCol_TabHovered] = ImVec4(0.270588f, 0.278431f, 0.352941f, 1.000000f);
		colors[ImGuiCol_TabSelected] = ImVec4(0.345098f, 0.356863f, 0.439216f, 1.000000f);
		colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_TabDimmed] = ImVec4(0.192157f, 0.196078f, 0.266667f, 0.300000f);
		colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.192157f, 0.196078f, 0.266667f, 1.000000f);
		colors[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.192157f, 0.196078f, 0.266667f, 1.000000f);
		colors[ImGuiCol_DockingPreview] = ImVec4(0.537255f, 0.705882f, 0.980392f, 0.700000f);
		colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.117647f, 0.117647f, 0.180392f, 1.000000f);
		colors[ImGuiCol_PlotLines] = ImVec4(0.537255f, 0.705882f, 0.980392f, 1.000000f);
		colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_PlotHistogram] = ImVec4(0.537255f, 0.705882f, 0.980392f, 1.000000f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_TextSelectedBg] = ImVec4(0.537255f, 0.705882f, 0.980392f, 0.400000f);
		colors[ImGuiCol_DragDropTarget] = ImVec4(0.537255f, 0.862745f, 0.921569f, 1.000000f);
		colors[ImGuiCol_NavCursor] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.000000f);
		colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.537255f, 0.862745f, 0.921569f, 0.900000f);
		colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.200000f);
		colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.000000f, 0.000000f, 0.000000f, 0.350000f);
		break;
	default:
		for (ImGuiCol i = 0; i < ImGuiCol_COUNT; i++)
			config.get("STYLE", ImGui::GetStyleColorName(i), (float(&)[4])colors[i]);
		break;
	}

	// ImGui 1.93 起「复选框勾选时的底色」改用独立的 ImGuiCol_CheckboxSelectedBg（不再复用 FrameBg）。
	// 内置主题（case 2~13）的配色没有给它赋值，会沿用 ImGui 默认的深色，浅色主题下勾选后就是一块黑底。
	// 这里按各主题自身的 FrameBg → FrameBgHovered 插值补齐（算法与 ImGui 默认 StyleColorsDark 一致）。
	if (_style_index >= 2)
		colors[ImGuiCol_CheckboxSelectedBg] = ImLerp(colors[ImGuiCol_FrameBg], colors[ImGuiCol_FrameBgHovered], 0.65f);

	switch (_editor_style_index)
	{
	case 0: // Dark
		_editor_palette[imgui::code_editor::color_default] = 0xffffffff;
		_editor_palette[imgui::code_editor::color_keyword] = 0xffd69c56;
		_editor_palette[imgui::code_editor::color_number_literal] = 0xff00ff00;
		_editor_palette[imgui::code_editor::color_string_literal] = 0xff7070e0;
		_editor_palette[imgui::code_editor::color_punctuation] = 0xffffffff;
		_editor_palette[imgui::code_editor::color_preprocessor] = 0xff409090;
		_editor_palette[imgui::code_editor::color_identifier] = 0xffaaaaaa;
		_editor_palette[imgui::code_editor::color_known_identifier] = 0xff9bc64d;
		_editor_palette[imgui::code_editor::color_preprocessor_identifier] = 0xffc040a0;
		_editor_palette[imgui::code_editor::color_comment] = 0xff206020;
		_editor_palette[imgui::code_editor::color_multiline_comment] = 0xff406020;
		_editor_palette[imgui::code_editor::color_background] = 0xff101010;
		_editor_palette[imgui::code_editor::color_cursor] = 0xffe0e0e0;
		_editor_palette[imgui::code_editor::color_selection] = 0x80a06020;
		_editor_palette[imgui::code_editor::color_error_marker] = 0x800020ff;
		_editor_palette[imgui::code_editor::color_warning_marker] = 0x8000ffff;
		_editor_palette[imgui::code_editor::color_line_number] = 0xff707000;
		_editor_palette[imgui::code_editor::color_current_line_fill] = 0x40000000;
		_editor_palette[imgui::code_editor::color_current_line_fill_inactive] = 0x40808080;
		_editor_palette[imgui::code_editor::color_current_line_edge] = 0x40a0a0a0;
		break;
	case 1: // Light
		_editor_palette[imgui::code_editor::color_default] = 0xff000000;
		_editor_palette[imgui::code_editor::color_keyword] = 0xffff0c06;
		_editor_palette[imgui::code_editor::color_number_literal] = 0xff008000;
		_editor_palette[imgui::code_editor::color_string_literal] = 0xff2020a0;
		_editor_palette[imgui::code_editor::color_punctuation] = 0xff000000;
		_editor_palette[imgui::code_editor::color_preprocessor] = 0xff409090;
		_editor_palette[imgui::code_editor::color_identifier] = 0xff404040;
		_editor_palette[imgui::code_editor::color_known_identifier] = 0xff606010;
		_editor_palette[imgui::code_editor::color_preprocessor_identifier] = 0xffc040a0;
		_editor_palette[imgui::code_editor::color_comment] = 0xff205020;
		_editor_palette[imgui::code_editor::color_multiline_comment] = 0xff405020;
		_editor_palette[imgui::code_editor::color_background] = 0xffffffff;
		_editor_palette[imgui::code_editor::color_cursor] = 0xff000000;
		_editor_palette[imgui::code_editor::color_selection] = 0x80600000;
		_editor_palette[imgui::code_editor::color_error_marker] = 0xa00010ff;
		_editor_palette[imgui::code_editor::color_warning_marker] = 0x8000ffff;
		_editor_palette[imgui::code_editor::color_line_number] = 0xff505000;
		_editor_palette[imgui::code_editor::color_current_line_fill] = 0x40000000;
		_editor_palette[imgui::code_editor::color_current_line_fill_inactive] = 0x40808080;
		_editor_palette[imgui::code_editor::color_current_line_edge] = 0x40000000;
		break;
	case 3: // Solarized Dark
		_editor_palette[imgui::code_editor::color_default] = 0xff969483;
		_editor_palette[imgui::code_editor::color_keyword] = 0xff0089b5;
		_editor_palette[imgui::code_editor::color_number_literal] = 0xff98a12a;
		_editor_palette[imgui::code_editor::color_string_literal] = 0xff98a12a;
		_editor_palette[imgui::code_editor::color_punctuation] = 0xff969483;
		_editor_palette[imgui::code_editor::color_preprocessor] = 0xff164bcb;
		_editor_palette[imgui::code_editor::color_identifier] = 0xff969483;
		_editor_palette[imgui::code_editor::color_known_identifier] = 0xff969483;
		_editor_palette[imgui::code_editor::color_preprocessor_identifier] = 0xffc4716c;
		_editor_palette[imgui::code_editor::color_comment] = 0xff756e58;
		_editor_palette[imgui::code_editor::color_multiline_comment] = 0xff756e58;
		_editor_palette[imgui::code_editor::color_background] = 0xff362b00;
		_editor_palette[imgui::code_editor::color_cursor] = 0xff969483;
		_editor_palette[imgui::code_editor::color_selection] = 0xa0756e58;
		_editor_palette[imgui::code_editor::color_error_marker] = 0x7f2f32dc;
		_editor_palette[imgui::code_editor::color_warning_marker] = 0x7f0089b5;
		_editor_palette[imgui::code_editor::color_line_number] = 0xff756e58;
		_editor_palette[imgui::code_editor::color_current_line_fill] = 0x7f423607;
		_editor_palette[imgui::code_editor::color_current_line_fill_inactive] = 0x7f423607;
		_editor_palette[imgui::code_editor::color_current_line_edge] = 0x7f423607;
		break;
	case 4: // Solarized Light
		_editor_palette[imgui::code_editor::color_default] = 0xff837b65;
		_editor_palette[imgui::code_editor::color_keyword] = 0xff0089b5;
		_editor_palette[imgui::code_editor::color_number_literal] = 0xff98a12a;
		_editor_palette[imgui::code_editor::color_string_literal] = 0xff98a12a;
		_editor_palette[imgui::code_editor::color_punctuation] = 0xff756e58;
		_editor_palette[imgui::code_editor::color_preprocessor] = 0xff164bcb;
		_editor_palette[imgui::code_editor::color_identifier] = 0xff837b65;
		_editor_palette[imgui::code_editor::color_known_identifier] = 0xff837b65;
		_editor_palette[imgui::code_editor::color_preprocessor_identifier] = 0xffc4716c;
		_editor_palette[imgui::code_editor::color_comment] = 0xffa1a193;
		_editor_palette[imgui::code_editor::color_multiline_comment] = 0xffa1a193;
		_editor_palette[imgui::code_editor::color_background] = 0xffe3f6fd;
		_editor_palette[imgui::code_editor::color_cursor] = 0xff837b65;
		_editor_palette[imgui::code_editor::color_selection] = 0x60a1a193;
		_editor_palette[imgui::code_editor::color_error_marker] = 0x7f2f32dc;
		_editor_palette[imgui::code_editor::color_warning_marker] = 0x7f0089b5;
		_editor_palette[imgui::code_editor::color_line_number] = 0xffa1a193;
		_editor_palette[imgui::code_editor::color_current_line_fill] = 0x7fd5e8ee;
		_editor_palette[imgui::code_editor::color_current_line_fill_inactive] = 0x7fd5e8ee;
		_editor_palette[imgui::code_editor::color_current_line_edge] = 0x7fd5e8ee;
		break;
	case 2:
	default:
		ImVec4 value;
		for (ImGuiCol i = 0; i < imgui::code_editor::color_palette_max; i++)
			value = ImGui::ColorConvertU32ToFloat4(_editor_palette[i]), // Get default value first
			config.get("STYLE", imgui::code_editor::get_palette_color_name(i), (float(&)[4])value),
			_editor_palette[i] = ImGui::ColorConvertFloat4ToU32(value);
		break;
	}

	_editor_palette[imgui::code_editor::color_background] = ImGui::ColorConvertFloat4ToU32(_imgui_context->Style.Colors[ImGuiCol_Button]);
	_editor_palette[imgui::code_editor::color_default] = ImGui::ColorConvertFloat4ToU32(_imgui_context->Style.Colors[ImGuiCol_Text]);
}
void reshade::runtime::save_custom_style() const
{
	ini_file &config = ini_file::load_cache(_config_path);

	if (_style_index == 3 || _style_index == 4) // Custom Simple, Custom Advanced
	{
		for (ImGuiCol i = 0; i < ImGuiCol_COUNT; i++)
			config.set("STYLE", ImGui::GetStyleColorName(i), (const float(&)[4])_imgui_context->Style.Colors[i]);
	}

	if (_editor_style_index == 2) // Custom
	{
		ImVec4 value;
		for (ImGuiCol i = 0; i < imgui::code_editor::color_palette_max; i++)
			value = ImGui::ColorConvertU32ToFloat4(_editor_palette[i]),
			config.set("STYLE", imgui::code_editor::get_palette_color_name(i), (const float(&)[4])value);
	}
}

#endif // RESHADE_GUI
