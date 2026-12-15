#include "cef-sandbox-host.hpp"

namespace {

void *bootstrap_sandbox_info = nullptr;

} // namespace

void osn::cef::SetBootstrapSandboxInfo(void *sandbox_info)
{
	// Capture can start before the first browser source, or without one at all.
	if (sandbox_info)
		RestoreElevatedCaptureTokenAccess();
	bootstrap_sandbox_info = sandbox_info;
}

extern "C" __declspec(dllexport) void *__cdecl OsnGetBrowserSandboxInfo()
{
	// The CEF bootstrap owns this object for the process lifetime. The plugin
	// retains its existing ABI but receives a borrowed pointer.
	return bootstrap_sandbox_info;
}
