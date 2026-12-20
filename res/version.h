#pragma once

#define VERSION_FULL 1.1.0.0
#define VERSION_MAJOR 1
#define VERSION_MINOR 1
#define VERSION_REVISION 0
#define VERSION_BUILD 0

#define VERSION_STRING_FILE "1.1.0.0"
#define VERSION_STRING_PRODUCT "ZM Shade Pro 1.1.0"

// 内核 API 兼容版本（构建脚本自动维护，勿手工修改）
// 用于 __RESHADE__ 宏与效果缓存标识，必须与 ReShade 上游内核保持一致
#define RESHADE_API_VERSION_MAJOR 6
#define RESHADE_API_VERSION_MINOR 8
#define RESHADE_API_VERSION_REVISION 0
