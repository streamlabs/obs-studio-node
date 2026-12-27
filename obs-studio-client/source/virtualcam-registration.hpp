#pragma once

#include <filesystem>
#include <functional>
#include <windows.h>

namespace virtualcam {
bool isInstalled(const std::filesystem::path &workingDirectory, HKEY classesRoot = HKEY_CLASSES_ROOT);
DWORD install(const std::filesystem::path &workingDirectory);
DWORD install(const std::filesystem::path &workingDirectory, HKEY classesRoot, const std::function<DWORD(const std::filesystem::path &)> &registerModule);
}
