#pragma once

#include <ShlObj.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

namespace osn {

inline bool ReadForceGpuAsRenderDevice(std::istream &settings)
{
	const auto trim = [](std::string_view text) {
		const auto first = text.find_first_not_of(" \t\r");
		return first == std::string_view::npos ? std::string_view{} : text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
	};
	bool video_section = false;
	std::string line;
	while (std::getline(settings, line)) {
		std::string_view entry(line);
		if (entry.starts_with("\xef\xbb\xbf"))
			entry.remove_prefix(3);
		entry = trim(entry);
		if (entry.starts_with('[')) {
			video_section = entry == "[Video]";
		} else if (video_section) {
			const auto separator = entry.find('=');
			if (separator != entry.npos && trim(entry.substr(0, separator)) == "ForceGPUAsRenderDevice")
				return trim(entry.substr(separator + 1)) != "false";
		}
	}
	return true;
}

inline bool ReadForceGpuAsRenderDevice()
{
	PWSTR path = nullptr;
	const HRESULT result = SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &path);
	std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> roaming(path, CoTaskMemFree);
	if (FAILED(result) || !roaming)
		return true;

	std::ifstream settings(std::filesystem::path(roaming.get()) / L"slobs-client" / L"basic.ini");
	return ReadForceGpuAsRenderDevice(settings);
}

} // namespace osn
