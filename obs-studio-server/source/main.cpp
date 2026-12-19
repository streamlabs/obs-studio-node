/******************************************************************************
    Copyright (C) 2016-2019 by Streamlabs (General Workings Inc)

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

******************************************************************************/

#include <atomic>
#include <chrono>
#include <csignal>
#include <inttypes.h>
#include <iostream>
#include <ipc-class.hpp>
#include <ipc.hpp>
#include <ipc-function.hpp>
#include <ipc-server.hpp>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>
#include "osn-error.hpp"
#include "nodeobs_api.h"
#include "nodeobs_auto_optimizer.h"
#include "nodeobs_content.h"
#include "nodeobs_service.h"
#include "nodeobs_settings.h"
#include "osn-fader.hpp"
#include "osn-filter.hpp"
#include "osn-global.hpp"
#include "osn-input.hpp"
#include "osn-module.hpp"
#include "osn-properties.hpp"
#include "osn-scene.hpp"
#include "osn-sceneitem.hpp"
#include "osn-source.hpp"
#include "osn-transition.hpp"
#include "osn-video.hpp"
#include "osn-volmeter.hpp"
#include "callback-manager.h"
#include "osn-video-encoder.hpp"
#include "osn-service.hpp"
#include "osn-audio.hpp"
#include "osn-simple-streaming.hpp"
#include "osn-advanced-streaming.hpp"
#include "osn-delay.hpp"
#include "osn-reconnect.hpp"
#include "osn-network.hpp"
#include "osn-audio-track.hpp"
#include "osn-simple-recording.hpp"
#include "osn-audio-encoder.hpp"
#include "osn-advanced-recording.hpp"
#include "osn-simple-replay-buffer.hpp"
#include "osn-advanced-replay-buffer.hpp"
#include "osn-file-output.hpp"
#include "osn-enhanced-broadcasting-simple-streaming.hpp"
#include "osn-enhanced-broadcasting-advanced-streaming.hpp"

#ifdef _WIN32
#include "cef-sandbox-host.hpp"
#include <util/windows/dll-blocklist.h>
#endif

#include "util-crashmanager.h"
#include "shared.hpp"
#include "shutdown-watchdog.hpp"

#ifndef OSN_VERSION
#define OSN_VERSION "DEVMODE_VERSION"
#endif

#define GET_OSN_VERSION                                  \
	[]() {                                           \
		const char *__CHECK_EMPTY = OSN_VERSION; \
		if (strlen(__CHECK_EMPTY) < 3) {         \
			return "DEVMODE_VERSION";        \
		}                                        \
		return OSN_VERSION;                      \
	}()

#ifdef __APPLE__
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <limits.h>
#include <stdlib.h>
#include <mach-o/dyld.h>
#include <string>
#endif

#define BUFFSIZE 512

struct ServerData {
	std::mutex mtx;
	std::chrono::high_resolution_clock::time_point last_connect, last_disconnect;
	size_t count_connected = 0;
};

#if defined(__linux__) || defined(__FreeBSD__)
static std::atomic<bool> shutdown_signal_received{false};
static_assert(std::atomic<bool>::is_always_lock_free, "signal flag must be lock-free");

void handleShutdownSignal(int)
{
	shutdown_signal_received.store(true, std::memory_order_relaxed);
}
#endif

bool ServerConnectHandler(void *data, int64_t)
{
	ServerData *sd = reinterpret_cast<ServerData *>(data);
	std::unique_lock<std::mutex> ulock(sd->mtx);
	sd->last_connect = std::chrono::high_resolution_clock::now();
	sd->count_connected++;
	return true;
}

void ServerDisconnectHandler(void *data, int64_t)
{
	ServerData *sd = reinterpret_cast<ServerData *>(data);
	std::unique_lock<std::mutex> ulock(sd->mtx);
	sd->last_disconnect = std::chrono::high_resolution_clock::now();
	sd->count_connected--;
}

namespace System {
static void Shutdown(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	bool *shutdown = (bool *)data;
	*shutdown = true;
#ifdef __APPLE__
	g_util_osx->stopApplication();
#endif
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
	return;
}
} // namespace System

#ifdef __APPLE__
static bool HasAppBundleAncestor(const std::string &path)
{
	size_t start = 0;
	while (start < path.size()) {
		size_t end = path.find('/', start);
		if (end == std::string::npos)
			end = path.size();
		std::string_view component(path.data() + start, end - start);
		if (component.size() > 4 && component.substr(component.size() - 4) == ".app")
			return true;
		start = end + 1;
	}
	return false;
}

static void SetCefMainBundlePath(const char *argv0)
{
	uint32_t size = 0;
	_NSGetExecutablePath(nullptr, &size);
	std::string exePath(size, '\0');
	if (_NSGetExecutablePath(exePath.data(), &size) != 0)
		return;

	char realExe[PATH_MAX];
	if (!realpath(exePath.c_str(), realExe))
		return;
	std::string exeDir(realExe);
	if (HasAppBundleAncestor(exeDir))
		return;
	exeDir.erase(exeDir.rfind('/'));

	char realHelper[PATH_MAX];
	std::string helperPath = exeDir + "/../Frameworks/obs64 Helper.app";
	if (!realpath(helperPath.c_str(), realHelper))
		return;
	struct stat sb;
	if (stat(realHelper, &sb) != 0 || !S_ISDIR(sb.st_mode))
		return;

	// CEF children rendezvous only if they resolve the same outer bundle as obs64.
	std::string bundleArg = std::string("--main-bundle-path=") + realHelper;
	const char *args[] = {argv0, bundleArg.c_str()};
	obs_set_cmdline_args(2, args);
}
#endif

int main(int argc, char *argv[])
{
#ifdef _WIN32
	if (const auto cef_exit_code = osn::cef::DispatchSubprocessIfNeeded(argc, argv))
		return *cef_exit_code;

	// Refuse to load known-bad third-party DLLs (same list as OBS Studio),
	// before any plugin or DirectShow filter can be loaded.
	install_dll_blocklist_hook();
#endif
#ifdef __APPLE__
	std::string_view slobsStdOutPath("/tmp/slobs-stdout");
	std::string_view slobsStdErrPath("/tmp/slobs-stderr");
	// Reuse file discriptors 1 and 2 in case they not open at launch so output to stdout and stderr not redirected to unexpected file
	struct stat sb;
	bool override_std_fd = false;
	int out_pid = -1;
	int out_err = -1;
	if (fstat(1, &sb) != 0) {
		override_std_fd = true;
		int out_pid = open(slobsStdOutPath.data(), O_WRONLY | O_CREAT | O_DSYNC);
		int out_err = open(slobsStdErrPath.data(), O_WRONLY | O_CREAT | O_DSYNC);
	}

	SetCefMainBundlePath(argv[0]);

	g_util_osx = new UtilInt();
	g_util_osx->init();
#endif
	std::string socketPath = "";
	std::string receivedVersion = "";
#if defined(__APPLE__) || defined(__linux__) || defined(__FreeBSD__)
	socketPath = "/tmp/";
#endif
#ifdef __APPLE__
	if (argc != 4) {
#else
	if (argc != 3 && argc != 4) {
#endif
		std::cerr << "Version mismatch. Expected <socketpath> <version> params" << std::endl;
		std::cerr << "argc: " << argc << std::endl;
		for (int nArg = 0; nArg < argc; nArg++) {
			std::cerr << "argv[" << nArg << "]: " << argv[nArg] << std::endl;
		}
		return ipc::ProcessInfo::ExitCode::VERSION_MISMATCH;
	}

	socketPath += argv[1];
	receivedVersion = argv[2];

	std::string myVersion = GET_OSN_VERSION;

#ifdef __APPLE__
	std::cerr << "Version recv: " << receivedVersion << std::endl;
	std::cerr << "Version compiled " << myVersion << std::endl;
#endif

	// Check versions
	if (receivedVersion != myVersion) {
		std::cerr << "Versions mismatch. Server version: " << myVersion << " but received client version: " << receivedVersion << std::endl;
		return ipc::ProcessInfo::ExitCode::VERSION_MISMATCH;
	}

	// Usage:
	// argv[0] = Path to this application. (Usually given by default if run via path-based command!)
	// argv[1] = Path to a named socket.
	// argv[2] = version from client ; must match the server version

	// Instance
	ipc::server myServer;
	bool doShutdown = false;
	ServerData sd;
	sd.last_disconnect = sd.last_connect = std::chrono::high_resolution_clock::now();
	sd.count_connected = 0;
	OBS_API::SetCrashHandlerPipe(std::wstring(socketPath.begin(), socketPath.end()));
	if (myVersion.find("preview") != std::string::npos)
		myServer.set_call_timeout(30);
	// Classes
	/// System
	{
		std::shared_ptr<ipc::collection> cls = std::make_shared<ipc::collection>("System");
		cls->register_function(std::make_shared<ipc::function>("Shutdown", std::vector<ipc::type>{}, System::Shutdown, &doShutdown));
		myServer.register_collection(cls);
	};

	/// OBS Studio Node
	osn::Global::Register(myServer);
	osn::Source::Register(myServer);
	osn::Input::Register(myServer);
	osn::Filter::Register(myServer);
	osn::Transition::Register(myServer);
	osn::Scene::Register(myServer);
	osn::SceneItem::Register(myServer);
	osn::Fader::Register(myServer);
	osn::Volmeter::Register(myServer);
	osn::Properties::Register(myServer);
	osn::Video::Register(myServer);
	osn::Module::Register(myServer);
	CallbackManager::Register(myServer);
	OBS_API::Register(myServer);
	OBS_content::Register(myServer);
	OBS_service::Register(myServer);
	OBS_settings::Register(myServer);
	OBS_settings::Register(myServer);
	autoOptimizer::Register(myServer);
	osn::VideoEncoder::Register(myServer);
	osn::Service::Register(myServer);
	osn::Audio::Register(myServer);
	osn::ISimpleStreaming::Register(myServer);
	osn::IAdvancedStreaming::Register(myServer);
	osn::IDelay::Register(myServer);
	osn::IReconnect::Register(myServer);
	osn::INetwork::Register(myServer);
	osn::IAudioTrack::Register(myServer);
	osn::ISimpleRecording::Register(myServer);
	osn::AudioEncoder::Register(myServer);
	osn::IAdvancedRecording::Register(myServer);
	osn::ISimpleReplayBuffer::Register(myServer);
	osn::IAdvancedReplayBuffer::Register(myServer);
	osn::IFileOutput::Register(myServer);
	osn::IEnhancedBroadcastingSimpleStreaming::Register(myServer);
	osn::IEnhancedBroadcastingAdvancedStreaming::Register(myServer);

	OBS_API::CreateCrashHandlerExitPipe();

	// Register Connect/Disconnect Handlers
	myServer.set_connect_handler(ServerConnectHandler, &sd);
	myServer.set_disconnect_handler(ServerDisconnectHandler, &sd);

	// Initialize Server
	try {
		myServer.initialize(socketPath.c_str());
	} catch (std::exception &e) {
		std::cerr << "Initialization failed with error " << e.what() << "." << std::endl;
		return ipc::ProcessInfo::ExitCode::OTHER_ERROR;
	} catch (...) {
		std::cerr << "Failed to initialize server" << std::endl;
		return ipc::ProcessInfo::ExitCode::OTHER_ERROR;
	}

	// Reset Connect/Disconnect time.
	sd.last_disconnect = sd.last_connect = std::chrono::high_resolution_clock::now();

#ifdef __APPLE__
	// WARNING: Blocking function -> this won't return until the application
	// receives a stop or terminate event
	g_util_osx->runApplication();
#endif
#if defined(WIN32) || defined(__linux__) || defined(__FreeBSD__)
#if defined(__linux__) || defined(__FreeBSD__)
	std::signal(SIGTERM, handleShutdownSignal);
	std::signal(SIGINT, handleShutdownSignal);
#endif
	bool waitBeforeClosing = false;
	while (!doShutdown) {
#if defined(__linux__) || defined(__FreeBSD__)
		if (shutdown_signal_received.load(std::memory_order_relaxed)) {
			blog(LOG_INFO, "Received termination signal, shutting down");
			break;
		}
#endif
#ifdef WIN32
		OBS_API::PublishOutputState();
#endif
		if (sd.count_connected == 0) {
			auto tp = std::chrono::high_resolution_clock::now();
			auto delta = tp - sd.last_disconnect;
			if (std::chrono::duration_cast<std::chrono::milliseconds>(delta).count() > 5000) {
				doShutdown = true;
				waitBeforeClosing = true;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	// Wait for crash handler listening thread to finish.
	// flag waitBeforeClosing: server process expect to receive the exit message from the crash-handler
	// before going further with shutdown. It needed for usecase where obs64 process stay alive and
	// continue streaming till user confirms exit in crash-handler. Without live outputs, or once the
	// crash-handler is gone, it does not wait.
	OBS_API::WaitCrashHandlerClose(waitBeforeClosing);
	osn::ShutdownWatchdog::Instance().Arm("Prepare", osn::shutdown_budget::Prepare);
#endif
	osn::Source::finalize_global_signals();

	// First, be sure there are no connected clients
	myServer.finalize();

	// Then, shutdown OBS
	OBS_API::destroyOBS_API();
#ifdef WIN32
	// Skips exit-time work (DLL detach, static destructors) that can hang.
	TerminateProcess(GetCurrentProcess(), 0);
#endif
#ifdef __APPLE__
	util::CrashManager::DeleteBriefCrashInfoFile();
	if (override_std_fd) {
		close(out_pid);
		close(out_err);
		unlink(slobsStdOutPath.data());
		unlink(slobsStdErrPath.data());
	}
#endif
	return 0;
}
