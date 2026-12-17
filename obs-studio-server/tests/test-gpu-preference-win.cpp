#include "gpu-preference-win.hpp"

#include <catch2/catch_test_macros.hpp>

#include <sstream>

TEST_CASE("Windows GPU preference uses the saved Video setting at startup", "[gpu-preference]")
{
	std::istringstream disabled("\xef\xbb\xbf[Video]\r\nForceGPUAsRenderDevice=false\r\n");
	CHECK_FALSE(osn::ReadForceGpuAsRenderDevice(disabled));

	std::istringstream spaced("[Video]\n  ForceGPUAsRenderDevice = false \n");
	CHECK_FALSE(osn::ReadForceGpuAsRenderDevice(spaced));

	std::istringstream enabled("[Other]\nForceGPUAsRenderDevice=false\n[Video]\nForceGPUAsRenderDevice=true\n");
	CHECK(osn::ReadForceGpuAsRenderDevice(enabled));

	std::istringstream missing("[Video]\n;ForceGPUAsRenderDevice=false\n[Other]\nForceGPUAsRenderDevice=false\n");
	CHECK(osn::ReadForceGpuAsRenderDevice(missing));

	std::ifstream unreadable;
	CHECK(osn::ReadForceGpuAsRenderDevice(unreadable));
}
