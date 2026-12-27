#include "server-images-win.hpp"
#include "gpu-preference-win.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <fstream>
#include <sstream>

namespace {
namespace fs = std::filesystem;

struct LauncherFixture {
	const fs::path dir = fs::temp_directory_path() / (L"OSN GPU " + std::to_wstring(GetCurrentProcessId()) + L"-" +
							  std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
	const fs::path standard = dir / "obs64.exe";
	const fs::path neutral = dir / "default-obs64.exe";
	const fs::path dll = dir / "default-obs64.dll";

	LauncherFixture()
	{
		REQUIRE(fs::create_directory(dir));
		REQUIRE(std::ofstream(standard).good());
	}

	~LauncherFixture()
	{
		std::error_code ec;
		fs::remove_all(dir, ec);
	}
};
} // namespace

TEST_CASE_METHOD(LauncherFixture, "Windows server launch honors the saved Optimus preference and keeps both server identities", "[gpu-preference]")
{
	REQUIRE(std::ofstream(neutral).good());
	REQUIRE(std::ofstream(dll).good());
	const osn::ServerImages images(standard, dir);
	std::istringstream disabled("[Video]\nForceGPUAsRenderDevice=false\n");
	std::istringstream enabled("[Video]\nForceGPUAsRenderDevice=true\n");
	CHECK(images.select(osn::ReadForceGpuAsRenderDevice(disabled)) == neutral);
	CHECK(images.select(osn::ReadForceGpuAsRenderDevice(enabled)) == standard);
	CHECK(images.matches(standard.c_str()));
	CHECK(images.matches(neutral.c_str()));
	CHECK(images.matches((dir / "DEFAULT-OBS64.EXE").c_str()));
	CHECK_FALSE(images.matches((dir / "other" / "obs64.exe").c_str()));
	CHECK_FALSE(images.matches((dir / "other" / "default-obs64.exe").c_str()));
}

TEST_CASE_METHOD(LauncherFixture, "Windows server launch requires a complete installed pair", "[gpu-preference]")
{
	CHECK(osn::ServerImages(standard, dir).select(false) == standard);
	REQUIRE(std::ofstream(neutral).good());
	CHECK(osn::ServerImages(standard, dir).select(false) == standard);
	REQUIRE(fs::remove(neutral));
	REQUIRE(std::ofstream(dll).good());
	CHECK(osn::ServerImages(standard, dir).select(false) == standard);
}

TEST_CASE_METHOD(LauncherFixture, "Windows server launch preserves custom paths", "[gpu-preference]")
{
	REQUIRE(std::ofstream(neutral).good());
	REQUIRE(std::ofstream(dll).good());
	const osn::ServerImages custom(standard, dir / "other");
	CHECK(custom.select(false) == standard);
	CHECK_FALSE(custom.matches(neutral.c_str()));
	const osn::ServerImages direct(neutral, dir);
	CHECK(direct.select(true) == neutral);
	CHECK_FALSE(direct.matches(standard.c_str()));
}

TEST_CASE_METHOD(LauncherFixture, "Electron can load the addon through an extended Windows path", "[gpu-preference]")
{
	REQUIRE(std::ofstream(neutral).good());
	REQUIRE(std::ofstream(dll).good());
	const osn::ServerImages images(standard, LR"(\\?\)" + dir.native());
	CHECK(images.select(false) == neutral);
}

TEST_CASE("An explicit Windows GPU choice takes precedence over the default launcher", "[gpu-preference]")
{
	CHECK(osn::HasExplicitGpuPreference(L"GpuPreference=1;"));
	CHECK(osn::HasExplicitGpuPreference(L"AutoHDREnable=0;GpuPreference=2;"));
	CHECK_FALSE(osn::HasExplicitGpuPreference(L"GpuPreference=0;"));
	CHECK_FALSE(osn::HasExplicitGpuPreference(L"OtherGpuPreference=2;"));
	CHECK_FALSE(osn::HasExplicitGpuPreference(L""));
}
