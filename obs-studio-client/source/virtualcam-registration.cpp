#include "virtualcam-registration.hpp"

#include <objbase.h>
#include <shellapi.h>

#include <fstream>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

namespace virtualcam {
static fs::path cameraModule(const fs::path &workingDirectory)
{
	return workingDirectory / L"core/win-dshow/data/obs-virtualcam-module64.dll";
}

static std::wstring cameraServerKey(const fs::path &directory)
{
	std::ifstream script(directory / L"virtualcam-install.bat");
	std::string line;
	while (std::getline(script, line)) {
		constexpr std::string_view prefix = "CLSID\\";
		const auto pos = line.find(prefix);
		if (pos == std::string::npos)
			continue;

		const auto id = line.substr(pos + prefix.size(), 38);
		if (id.size() != 38 || id.front() != '{' || id.back() != '}')
			continue;
		const std::wstring guid(id.begin(), id.end());
		CLSID clsid;
		if (SUCCEEDED(CLSIDFromString(guid.c_str(), &clsid)))
			return L"CLSID\\" + guid + L"\\InprocServer32";
	}
	return {};
}

bool isInstalled(const fs::path &workingDirectory, HKEY classesRoot)
{
	const auto module = cameraModule(workingDirectory).lexically_normal();
	std::error_code ec;
	if (!module.is_absolute() || !fs::is_regular_file(module, ec))
		return false;

	const auto key = cameraServerKey(module.parent_path());
	if (key.empty())
		return false;

	std::wstring registered(32768, L'\0');
	DWORD bytes = static_cast<DWORD>(registered.size() * sizeof(wchar_t));
	if (RegGetValueW(classesRoot, key.c_str(), nullptr, RRF_SUBKEY_WOW6464KEY | RRF_RT_REG_SZ, nullptr, registered.data(), &bytes) != ERROR_SUCCESS ||
	    bytes < sizeof(wchar_t))
		return false;

	registered.resize(bytes / sizeof(wchar_t) - 1);
	const auto registeredPath = fs::path(registered).lexically_normal();
	return CompareStringOrdinal(registeredPath.c_str(), static_cast<int>(registeredPath.native().size()), module.c_str(),
				    static_cast<int>(module.native().size()), TRUE) == CSTR_EQUAL;
}

static DWORD registerWithWindows(const fs::path &module)
{
	wchar_t systemDirectory[MAX_PATH];
	const UINT length = GetSystemDirectoryW(systemDirectory, MAX_PATH);
	if (!length)
		return GetLastError();
	if (length >= MAX_PATH)
		return ERROR_INSUFFICIENT_BUFFER;

	const auto registrar = fs::path(systemDirectory) / L"regsvr32.exe";
	const std::wstring arguments = L"/s /n /i:\"1\" \"" + module.native() + L"\"";
	SHELLEXECUTEINFOW exec{};
	exec.cbSize = sizeof(exec);
	exec.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
	exec.lpVerb = L"runas";
	exec.lpFile = registrar.c_str();
	exec.lpParameters = arguments.c_str();
	exec.nShow = SW_HIDE;
	if (!ShellExecuteExW(&exec))
		return GetLastError();
	if (!exec.hProcess)
		return ERROR_INVALID_HANDLE;

	DWORD result = 0;
	if (WaitForSingleObject(exec.hProcess, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess(exec.hProcess, &result))
		result = GetLastError();
	CloseHandle(exec.hProcess);
	return result;
}

DWORD install(const fs::path &workingDirectory, HKEY classesRoot, const std::function<DWORD(const fs::path &)> &registerModule)
{
	const auto module = cameraModule(workingDirectory).lexically_normal();
	std::error_code ec;
	if (!module.is_absolute() || !fs::is_regular_file(module, ec))
		return ERROR_FILE_NOT_FOUND;

	const DWORD result = registerModule(module);
	if (result != ERROR_SUCCESS)
		return result;
	return isInstalled(workingDirectory, classesRoot) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

DWORD install(const fs::path &workingDirectory)
{
	return install(workingDirectory, HKEY_CLASSES_ROOT, registerWithWindows);
}
}
