#pragma once

// Paths (from UnleashedRecomp's user/paths.h, mod loader + installer bits removed).

#include <user/config.h>

extern std::filesystem::path g_executableRoot;

inline const std::filesystem::path& GetUserPath() { return Config::UserPath; }
inline const std::filesystem::path& GetGamePath() { return Config::GamePath; }
inline std::filesystem::path GetSavePath() { return GetUserPath() / "save"; }
inline std::filesystem::path GetCachePath() { return GetUserPath() / "cache"; }
