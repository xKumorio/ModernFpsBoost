// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
#include "game.h"
#include "plugin.h"

#include <stdio.h>

static bool CheckGta10US()
{
	// Check standard GTA SA 1.0 US CRT signature (0x82457C / 0x8245BC == 0x94BF, untouched by
	// fastman92 Limit Adjuster / Arizona RP runtime patches) with fallback to CCollision::Init.
	static const BYTE sig[] = { 0x68, 0x58, 0x02, 0x00, 0x00 };
	__try {
		if (*(const DWORD *)0x0082457C == 0x94BFu || *(const DWORD *)0x008245BC == 0x94BFu)
			return true;
		return !memcmp((void *)0x416260, sig, sizeof(sig));
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

// a global, so it is read while the module initializes: before DllMain runs any fix
static const bool g_gta10US = CheckGta10US();

bool IsGta10US()
{
	return g_gta10US;
}

static bool FileExistsInDir(const char *dir, const char *file)
{
	if (!dir || !dir[0]) return false;
	char path[MAX_PATH];
	if (snprintf(path, sizeof(path), "%s\\%s", dir, file) <= 0) return false;
	DWORD a = GetFileAttributesA(path);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsArizonaLauncher()
{
	static int s_state = -1;
	if (s_state >= 0) return s_state != 0;

	bool az = GetModuleHandleA("arizona.asi") != nullptr ||
	          GetModuleHandleA("core.asi") != nullptr ||
	          GetModuleHandleA("_chat.asi") != nullptr;
	if (!az) {
		char exeDir[MAX_PATH] = {};
		if (GetModuleFileNameA(nullptr, exeDir, MAX_PATH) > 0) {
			if (char *slash = strrchr(exeDir, '\\')) *slash = 0;
			az = FileExistsInDir(exeDir, "arizona.asi") ||
			     FileExistsInDir(exeDir, "core.asi") ||
			     FileExistsInDir(exeDir, "_chat.asi");
		}
	}
	if (!az && g_dir[0]) {
		az = FileExistsInDir(g_dir, "arizona.asi") ||
		     FileExistsInDir(g_dir, "core.asi") ||
		     FileExistsInDir(g_dir, "_chat.asi");
	}
	s_state = az ? 1 : 0;
	return az;
}
