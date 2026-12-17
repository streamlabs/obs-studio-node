#pragma once

#ifdef _WIN32

namespace osn::cef {

void RestoreElevatedCaptureTokenAccess();
void SetBootstrapSandboxInfo(void *sandbox_info);

} // namespace osn::cef

extern "C" __declspec(dllexport) void *__cdecl OsnGetBrowserSandboxInfo();

#endif
