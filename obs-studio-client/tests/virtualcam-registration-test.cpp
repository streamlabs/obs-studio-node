#include "virtualcam-registration.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

namespace {
namespace fs = std::filesystem;
constexpr wchar_t classKey[] = LR"(CLSID\{27B05C2D-93DC-474A-A5DA-9BBA34CB2A9C})";
constexpr char installScript[] = R"(reg query "HKLM\SOFTWARE\Classes\CLSID\{27B05C2D-93DC-474A-A5DA-9BBA34CB2A9C}" >nul 2>&1)";

struct CameraFixture {
	const std::wstring name = L"OSN Camera Test " + std::to_wstring(GetCurrentProcessId()) + L"-" +
				  std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count());
	const std::wstring registryPath = L"Software\\" + name;
	const fs::path package = fs::temp_directory_path() / name;
	const fs::path data = package / L"core/win-dshow/data";
	const fs::path module = data / L"obs-virtualcam-module64.dll";
	const fs::path script = data / L"virtualcam-install.bat";
	HKEY classes = nullptr;

	void create()
	{
		DWORD disposition;
		REQUIRE(RegCreateKeyExW(HKEY_CURRENT_USER, registryPath.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr, &classes,
					&disposition) == ERROR_SUCCESS);
		REQUIRE(disposition == REG_CREATED_NEW_KEY);
		REQUIRE(fs::create_directories(data));
		writeFile(script, installScript);
		writeFile(module, "test module");
	}

	static void writeFile(const fs::path &path, const char *contents)
	{
		std::ofstream file(path);
		file << contents;
		file.close();
		REQUIRE(file.good());
	}

	void setDefault(const std::wstring &key, const std::wstring &value)
	{
		HKEY subkey;
		REQUIRE(RegCreateKeyExW(classes, key.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_SET_VALUE, nullptr, &subkey, nullptr) == ERROR_SUCCESS);
		const auto status = RegSetValueExW(subkey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()),
						   static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
		RegCloseKey(subkey);
		REQUIRE(status == ERROR_SUCCESS);
	}

	~CameraFixture()
	{
		if (classes) {
			RegCloseKey(classes);
			RegDeleteTreeW(HKEY_CURRENT_USER, registryPath.c_str());
		}
		std::error_code ec;
		fs::remove_all(package, ec);
	}
};
}

TEST_CASE("Windows virtual camera status follows the registered 64-bit DLL", "[virtualcam]")
{
	CameraFixture fixture;
	fixture.create();
	const std::wstring serverKey = std::wstring(classKey) + L"\\InprocServer32";

	REQUIRE_FALSE(virtualcam::isInstalled(fixture.package, fixture.classes));
	fixture.setDefault(classKey, L"Streamlabs Desktop Virtual Webcam");
	REQUIRE_FALSE(virtualcam::isInstalled(fixture.package, fixture.classes));

	SECTION("Replacing an OBS 32 registration in place repairs the camera")
	{
		const fs::path oldModule = fixture.package / "data/obs-plugins/win-dshow" / fixture.module.filename();
		REQUIRE(fs::create_directories(oldModule.parent_path()));
		fixture.writeFile(oldModule, "old module");
		fixture.setDefault(serverKey, oldModule.native());
		REQUIRE_FALSE(virtualcam::isInstalled(fixture.package, fixture.classes));
		REQUIRE(fs::remove(oldModule));
		REQUIRE_FALSE(virtualcam::isInstalled(fixture.package, fixture.classes));

		REQUIRE(virtualcam::install(fixture.package, fixture.classes, [](const fs::path &) { return ERROR_CANCELLED; }) == ERROR_CANCELLED);
		REQUIRE(virtualcam::install(fixture.package, fixture.classes, [](const fs::path &) { return ERROR_SUCCESS; }) == ERROR_INVALID_DATA);

		const auto registerModule = [&](const fs::path &module) {
			REQUIRE(module == fixture.module);
			fixture.setDefault(serverKey, module.native());
			return ERROR_SUCCESS;
		};
		REQUIRE(virtualcam::install(fixture.package, fixture.classes, registerModule) == ERROR_SUCCESS);
		REQUIRE(virtualcam::isInstalled(fixture.package, fixture.classes));
	}

	SECTION("The registered DLL must still exist in the current package")
	{
		fixture.setDefault(serverKey, (fixture.data / L"OBS-VIRTUALCAM-MODULE64.DLL").native());
		REQUIRE(virtualcam::isInstalled(fixture.package, fixture.classes));
		REQUIRE(fs::remove(fixture.module));
		REQUIRE_FALSE(virtualcam::isInstalled(fixture.package, fixture.classes));
		REQUIRE(virtualcam::install(fixture.package) != ERROR_SUCCESS);
	}

	SECTION("A missing or malformed packaged class ID cannot match a registration")
	{
		fixture.setDefault(serverKey, fixture.module.native());
		REQUIRE(fs::remove(fixture.script));
		REQUIRE_FALSE(virtualcam::isInstalled(fixture.package, fixture.classes));
		fixture.writeFile(fixture.script, R"(reg query "HKLM\SOFTWARE\Classes\CLSID\{broken")");
		REQUIRE_FALSE(virtualcam::isInstalled(fixture.package, fixture.classes));
	}
}
