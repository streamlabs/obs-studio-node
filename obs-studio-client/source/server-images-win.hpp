#pragma once

#include <windows.h>

#include <filesystem>
#include <string_view>

namespace osn {
inline bool HasExplicitGpuPreference(std::wstring_view settings)
{
	while (!settings.empty()) {
		auto end = settings.find(L';');
		auto entry = settings.substr(0, end);
		if (entry == L"GpuPreference=1" || entry == L"GpuPreference=2")
			return true;
		if (end == settings.npos)
			break;
		settings.remove_prefix(end + 1);
	}
	return false;
}

class ServerImages {
public:
	ServerImages(const std::filesystem::path &configured, const std::filesystem::path &addonDirectory) : standard(configured)
	{
		const auto directory = configured.parent_path();
		std::error_code ec;
		if (configured.filename() != L"obs64.exe" || !std::filesystem::equivalent(directory, addonDirectory, ec))
			return;

		const auto candidate = directory / L"default-obs64.exe";
		if (std::filesystem::is_regular_file(candidate, ec) && std::filesystem::is_regular_file(directory / L"default-obs64.dll", ec))
			neutral = candidate;
	}

	// Optimus can reorder DXGI adapters for obs64.exe before the CEF launcher loads osncore.dll.
	// Use the same bootstrap under a neutral name so OBS and its encoders agree on adapter zero.
	const std::filesystem::path &select(bool forceGpu) const
	{
		if (forceGpu || neutral.empty())
			return standard;

		// Windows Graphics settings are keyed by the full executable path.
		wchar_t settings[512]{};
		DWORD bytes = sizeof(settings);
		const auto status = RegGetValueW(HKEY_CURRENT_USER, LR"(Software\Microsoft\DirectX\UserGpuPreferences)", standard.c_str(), RRF_RT_REG_SZ,
						 nullptr, settings, &bytes);
		if (status == ERROR_MORE_DATA || (status == ERROR_SUCCESS && HasExplicitGpuPreference(settings)))
			return standard;
		return neutral;
	}

	bool matches(const wchar_t *image) const
	{
		return CompareStringOrdinal(image, -1, standard.c_str(), -1, TRUE) == CSTR_EQUAL ||
		       (!neutral.empty() && CompareStringOrdinal(image, -1, neutral.c_str(), -1, TRUE) == CSTR_EQUAL);
	}

private:
	std::filesystem::path standard;
	std::filesystem::path neutral;
};
} // namespace osn
