#include "osn-multitrack-video-system-info.hpp"

#include <util/platform.h>

#include <sys/utsname.h>
#include <fstream>
#include <sstream>
#include <string>

namespace osn {

static std::string cpu_model_name()
{
	std::ifstream cpuinfo("/proc/cpuinfo");
	std::string line;
	while (std::getline(cpuinfo, line)) {
		const std::string key = "model name";
		if (line.rfind(key, 0) != 0)
			continue;
		const size_t colon = line.find(':');
		if (colon == std::string::npos)
			continue;
		std::string model = line.substr(colon + 1);
		const size_t first = model.find_first_not_of(" \t");
		return first == std::string::npos ? std::string() : model.substr(first);
	}
	return {};
}

void system_info(Capabilities &capabilities)
{
	capabilities.cpu.name = cpu_model_name();
	capabilities.cpu.physical_cores = os_get_physical_cores();
	capabilities.cpu.logical_cores = os_get_logical_cores();

	capabilities.memory.total = os_get_sys_total_size();
	capabilities.memory.free = os_get_sys_free_size();

	// There is no portable sysfs/ioctl interface that gives the detailed GPU
	// topology and memory data expected by the Windows implementation. Leave
	// the GPU list empty rather than reporting misleading devices.
	capabilities.gpu = std::nullopt;

	struct utsname uts {};
	if (uname(&uts) == 0) {
		capabilities.system.name = uts.sysname;
		capabilities.system.version = uts.release;
		capabilities.system.release = uts.version;
	} else {
		capabilities.system.name = "Linux";
	}
	capabilities.system.bits = sizeof(void *) * 8;
	capabilities.system.arm = false;
	capabilities.system.armEmulation = false;
}

} // namespace osn
