Param(
	[Parameter(Mandatory = $true)][string]
	$path,
	[string]
	$config = "",
	[string]
	$platform = ""
)

# ============================================================
# ZM Shade Pro 版本管理脚本
# 产品版本号由构建流程自动维护；
# 内核 API 版本常量独立维护，供 __RESHADE__ 宏与效果缓存标识使用
# ============================================================

# 内核 API 兼容版本（必须与 ReShade 上游内核一致，勿随产品版本修改）
$apiVersion = 6, 8, 0

$exists = Test-Path $path
$version = 1, 0, 0, 0

# Get version from existing file
if ($exists -and $(Get-Content $path | Out-String) -match "VERSION_FULL (\d+).(\d+).(\d+).(\d+)") {
	$version = [int]::Parse($matches[1]), [int]::Parse($matches[2]), [int]::Parse($matches[3]), [int]::Parse($matches[4])
}
elseif ($(git describe --tags) -match "v(\d+)\.(\d+)\.(\d+)(-\d+-\w+)?") {
	$version = [int]::Parse($matches[1]), [int]::Parse($matches[2]), [int]::Parse($matches[3]), 0
}

$global:ReShadeVersion = $version

# 检查已存在的文件是否包含内核 API 版本常量（旧版文件需补全重写）
$needsRewrite = $false
if ($exists) {
	$content = Get-Content $path -Raw
	if ($content -notmatch "RESHADE_API_VERSION_MAJOR") {
		$needsRewrite = $true
		"Detected missing API version constants, rewriting $path ..."
	}
}

# Increment build version for release builds
if (($config -eq "Release") -or
    ($config -eq "Release Signed")) {
	$version[2] += 1
	"Updating version to $([string]::Join('.', $version)) ..."
}
elseif ($exists -and -not $needsRewrite) {
	return
}

# Update version file with the new version information
@"
#pragma once

#define VERSION_FULL $([string]::Join('.', $version))
#define VERSION_MAJOR $($version[0])
#define VERSION_MINOR $($version[1])
#define VERSION_REVISION $($version[2])
#define VERSION_BUILD $($version[3])

#define VERSION_STRING_FILE "$([string]::Join('.', $version))"
#define VERSION_STRING_PRODUCT "ZM Shade Pro $($version[0]).$($version[1]).$($version[2])"

// 内核 API 兼容版本（构建脚本自动维护，勿手工修改）
// 用于 __RESHADE__ 宏与效果缓存标识，必须与 ReShade 上游内核保持一致
#define RESHADE_API_VERSION_MAJOR $($apiVersion[0])
#define RESHADE_API_VERSION_MINOR $($apiVersion[1])
#define RESHADE_API_VERSION_REVISION $($apiVersion[2])
"@ | Out-File -FilePath $path -Encoding ASCII
