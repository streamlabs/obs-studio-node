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

#include "controller.hpp"
#include "nodeobs_auto_optimizer.hpp"
#include <codecvt>
#include <fstream>
#include <sstream>
#include <locale>
#include <sstream>
#include <string>
#include <thread>
#include "shared.hpp"
#include "utility.hpp"

static std::string serverBinaryPath = "";
static std::string serverWorkingPath = "";
std::wstring utfWorkingDir = L"";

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

#ifdef _WIN32
#include <direct.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <wchar.h>
#include <windows.h>
#else
#include <signal.h>
#ifdef __APPLE__
#include <libproc.h>
#endif
#include <iostream>
#include <spawn.h>
#if defined(__linux__)
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
extern char **environ;
#endif

using namespace ipc;

#ifdef _WIN32
ProcessInfo spawn(const std::string &program, const std::string &commandLine, const std::string &workingDirectory)
{
	PROCESS_INFORMATION m_win32_processInformation = {0};
	STARTUPINFOW m_win32_startupInfo = {0};

	const std::wstring utfProgram(from_utf8_to_utf16_wide(program.c_str()));

	std::wstring utfCommandLine(from_utf8_to_utf16_wide(commandLine.c_str()));

	utfWorkingDir = std::wstring(from_utf8_to_utf16_wide(workingDirectory.c_str()));

	BOOL success = CreateProcessW(utfProgram.c_str(),
				      /* Note that C++11 says this is fine since an
		 * std::string is guaranteed to be null-terminated. */
				      &utfCommandLine[0], NULL, NULL, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, NULL,
				      utfWorkingDir.empty() ? NULL : utfWorkingDir.c_str(), &m_win32_startupInfo, &m_win32_processInformation);

	if (!success)
		return {};

	return ProcessInfo(reinterpret_cast<uint64_t>(m_win32_processInformation.hProcess), static_cast<uint64_t>(m_win32_processInformation.dwProcessId));
}

ProcessInfo open_process(uint64_t handle, DWORD &error)
{
	ProcessInfo pi;
	DWORD flags = PROCESS_QUERY_INFORMATION | PROCESS_TERMINATE | PROCESS_VM_READ | SYNCHRONIZE;

	pi.handle = (uint64_t)OpenProcess(flags, false, (DWORD)handle);
	if (pi.handle == 0) {
		error = GetLastError();
		// ERROR_INVALID_PARAMETER means the PID is gone, which is the normal case.
		if (error != ERROR_INVALID_PARAMETER)
			std::cerr << "Could not open previous server process " << handle << " with error code: " << error
				  << (error == ERROR_ACCESS_DENIED ? " (the leftover server likely runs at a different elevation)" : "") << std::endl;
	}
	return pi;
}

bool close_process(ProcessInfo pi)
{
	return !!CloseHandle((HANDLE)pi.handle);
}

/* Credit to this dude: https://stackoverflow.com/a/28056007/2255625 */
/* Basically Win32 doesn't provide a way to fetch the length of the
 * name of a module because it's a C-string */
std::string get_process_name(ProcessInfo pi)
{
	LPWSTR lpBuffer = NULL;
	DWORD dwBufferLength = 256;
	HANDLE hProcess = (HANDLE)pi.handle;
	HMODULE hModule;
	DWORD unused1;
	BOOL bSuccess;

	/* We rely on undocumented behavior here where
	 * enumerating a process' modules will provide
	 * the process HMODULE first every time. */
	bSuccess = EnumProcessModules(hProcess, &hModule, sizeof(hModule), &unused1);

	if (!bSuccess)
		return {};

	while (32768 >= dwBufferLength) {
		std::wstring lpBuffer(dwBufferLength, wchar_t());

		DWORD dwReturnLength = GetModuleFileNameExW(hProcess, hModule, &lpBuffer[0], dwBufferLength);

		if (!dwReturnLength)
			return {};

		if (dwBufferLength <= dwReturnLength) {
			/* Increased buffer exponentially.
			 * Notice this will eventually match
			 * a perfect 32768 which is the max
			 * length of an NTFS file path. */
			dwBufferLength <<= 1;
			continue;
		}

		/* Notice that these are expensive
		 * but they do shrink the buffer to
		 * match the string */
		return from_utf16_wide_to_utf8(lpBuffer.data());
	}

	/* Path too long */
	return {};
}

bool is_process_alive(ProcessInfo &pinfo)
{
	DWORD status;

	if (GetExitCodeProcess(reinterpret_cast<HANDLE>(pinfo.handle), &status)) {
		if (status == static_cast<uint64_t>(ProcessInfo::ExitCode::STILL_RUNNING)) {
			return true;
		}
		pinfo.exit_code = status;
		return false;
	}
	//could not get exit code status, so assign a generic one
	pinfo.exit_code = ProcessInfo::ExitCode::OTHER_ERROR;
	return false;
}

bool kill(ProcessInfo pinfo, uint32_t code, uint32_t &exitcode)
{
	return TerminateProcess(reinterpret_cast<HANDLE>(pinfo.handle), code);
}

std::string get_working_directory()
{
	DWORD dwRequiredSize = GetCurrentDirectoryW(0, NULL);
	std::wstring lpBuffer(dwRequiredSize, wchar_t());

	GetCurrentDirectoryW(dwRequiredSize, &lpBuffer[0]);

	return from_utf16_wide_to_utf8(lpBuffer.data());
}

std::string get_temp_directory()
{
	constexpr DWORD tmp_size = MAX_PATH + 1;
	std::wstring tmp(tmp_size, wchar_t());
	GetTempPathW(tmp_size, &tmp[0]);

	/* Here we resize an in-use string and then re-use it.
	 * Note this is only okay because the long path name
	 * will always be equal to or larger than the short
	 * path name */
	DWORD tmp_len = GetLongPathNameW(&tmp[0], NULL, 0);
	tmp.resize(tmp_len);

	/* Note that this isn't a hack to use the same buffer,
	 * it's explicitly meant to be used this way per MSDN. */
	GetLongPathNameW(&tmp[0], &tmp[0], tmp_len);

	return from_utf16_wide_to_utf8(tmp.data());
}

std::fstream open_file(std::string &file_path, std::fstream::openmode mode)
{
	return std::fstream(from_utf8_to_utf16_wide(file_path.c_str()), mode);
}

static std::wstring normalize_image_path(const std::wstring &path)
{
	std::wstring full(32768, wchar_t());
	DWORD len = GetFullPathNameW(path.c_str(), (DWORD)full.size(), &full[0], nullptr);
	if (len == 0 || len >= full.size())
		return path;
	full.resize(len);
	return full;
}

static bool is_server_image(DWORD pid, const std::wstring &server_path)
{
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process)
		return false;

	std::wstring image(32768, wchar_t());
	DWORD len = (DWORD)image.size();
	bool match = false;
	if (QueryFullProcessImageNameW(process, 0, &image[0], &len)) {
		image.resize(len);
		match = CompareStringOrdinal(image.c_str(), -1, server_path.c_str(), -1, TRUE) == CSTR_EQUAL;
	}

	CloseHandle(process);
	return match;
}

// A leftover server at a higher integrity level can't be opened for termination, so report it instead.
static uint64_t find_unkillable_server()
{
	const std::wstring server_path = normalize_image_path(from_utf8_to_utf16_wide(serverBinaryPath.c_str()));
	const DWORD self = GetCurrentProcessId();

	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE)
		return 0;

	uint64_t found = 0;
	PROCESSENTRY32W entry = {};
	entry.dwSize = sizeof(entry);
	for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
		if (entry.th32ProcessID == self || !is_server_image(entry.th32ProcessID, server_path))
			continue;

		DWORD open_error = 0;
		ProcessInfo pi = open_process(entry.th32ProcessID, open_error);
		if (pi.handle != 0) {
			close_process(pi);
			continue;
		}
		if (open_error == ERROR_ACCESS_DENIED) {
			found = entry.th32ProcessID;
			std::cerr << "Previous server process " << found << " cannot be terminated, it runs at a higher elevation" << std::endl;
			break;
		}
	}

	CloseHandle(snapshot);
	return found;
}
static void check_pid_file(std::string &pid_path)
{
	std::fstream::openmode mode = std::fstream::in | std::fstream::binary;

	std::fstream pid_file(open_file(pid_path, mode));

	union {
		uint64_t pid;
		char pid_char[sizeof(uint64_t)];
	};

	if (!pid_file)
		return;

	pid_file.read(&pid_char[0], 8);

	DWORD open_error = 0;
	ProcessInfo pi = open_process(pid, open_error);

	if (pi.handle == 0)
		return;

	std::string name = get_process_name(pi);

	/* FIXME TODO I don't like globals */
	if (name == serverBinaryPath) {
		uint32_t dontcare = 0;
		if (kill(pi, -1, dontcare)) {
			// TerminateProcess is async; the old server may still hold the CEF cache lock.
			constexpr DWORD exit_timeout_ms = 5000;
			if (WaitForSingleObject((HANDLE)pi.handle, exit_timeout_ms) != WAIT_OBJECT_0)
				std::cerr << "Previous server process " << pid << " did not exit within " << exit_timeout_ms << " ms" << std::endl;
		}
	}

	close_process(pi);
}

static void write_pid_file(std::string &pid_path, uint64_t pid)
{
	std::fstream::openmode mode = std::fstream::out | std::fstream::binary | std::fstream::trunc;

	std::fstream pid_file(open_file(pid_path, mode));

	if (!pid_file)
		return;

	pid_file.write(reinterpret_cast<char *>(&pid), sizeof(pid));
}

#endif

Controller::Controller() {}

Controller::~Controller() {}

#if defined(__linux__)
static uint64_t stable_path_hash(const std::string &value)
{
	uint64_t hash = 14695981039346656037ull;
	for (unsigned char c : value) {
		hash ^= c;
		hash *= 1099511628211ull;
	}
	return hash;
}

static std::string server_pid_path(const std::string &uri)
{
	return "/tmp/obs-studio-node-" + std::to_string((unsigned long long)getuid()) + "-" + std::to_string(stable_path_hash(uri)) + ".pid";
}

static std::string canonical_process_path(const std::filesystem::path &path)
{
	std::error_code ec;
	const auto canonical = std::filesystem::weakly_canonical(path, ec);
	return ec ? path.string() : canonical.string();
}

static bool is_expected_server_process(uint64_t pid)
{
	if (!pid)
		return false;
	std::error_code ec;
	const auto exe = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec);
	if (ec)
		return false;
	return canonical_process_path(exe) == canonical_process_path(serverBinaryPath);
}

static bool read_server_pid_file(const std::string &uri, uint64_t &pid)
{
	const std::string path = server_pid_path(uri);
	int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
	if (fd < 0)
		return false;

	struct stat pid_stat {};
	char contents[64] = {};
	const ssize_t size = ::read(fd, contents, sizeof(contents) - 1);
	const bool valid = fstat(fd, &pid_stat) == 0 && S_ISREG(pid_stat.st_mode) && pid_stat.st_uid == getuid() &&
		(pid_stat.st_mode & (S_IWGRP | S_IWOTH)) == 0 && size > 0;
	close(fd);
	if (!valid)
		return false;

	char *end = nullptr;
	errno = 0;
	const unsigned long long parsed = strtoull(contents, &end, 10);
	if (errno != 0 || end == contents)
		return false;
	pid = parsed;
	return true;
}

static void terminate_stale_server_posix(const std::string &uri)
{
	uint64_t pid = 0;
	if (!read_server_pid_file(uri, pid) || !is_expected_server_process(pid))
		return;

	::kill((pid_t)pid, SIGKILL);
	for (int i = 0; i < 50; ++i) {
		int status = 0;
		if (waitpid((pid_t)pid, &status, WNOHANG) == (pid_t)pid)
			break;
		if (::kill((pid_t)pid, 0) != 0 && errno == ESRCH)
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
}

static void write_server_pid_file(const std::string &uri, uint64_t pid)
{
	const std::string path = server_pid_path(uri);
	int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return;
	const std::string contents = std::to_string(pid) + "\n";
	(void)::write(fd, contents.data(), contents.size());
	close(fd);
}

static bool spawned_process_exited(ipc::ProcessInfo &procId)
{
	if (!procId.id)
		return false;
	int status = 0;
	const pid_t result = waitpid((pid_t)procId.id, &status, WNOHANG);
	if (result == (pid_t)procId.id) {
		if (WIFEXITED(status))
			procId.exit_code = WEXITSTATUS(status);
		else if (WIFSIGNALED(status))
			procId.exit_code = 128 + WTERMSIG(status);
		else
			procId.exit_code = ProcessInfo::ExitCode::OTHER_ERROR;
		return true;
	}
	return false;
}

static void reap_spawned_process_when_exited(uint64_t pid)
{
	if (!pid)
		return;
	std::thread([pid] {
		int status = 0;
		while (waitpid((pid_t)pid, &status, 0) < 0 && errno == EINTR) {
		}
	}).detach();
}
#endif

std::shared_ptr<ipc::client> Controller::host(const std::string &uri)
{
	if (m_isServer)
		return nullptr;

	const std::string version = GET_OSN_VERSION;

	std::stringstream commandLine;
	commandLine << "\"" << serverBinaryPath << "\"" << " " << uri << " " << version;

	std::string workingDirectory;

#ifdef WIN32
	if (serverWorkingPath.empty())
		workingDirectory = get_working_directory();
	else
#endif
		workingDirectory = serverWorkingPath;

#ifdef WIN32
	// Test for existing process.
	std::string pid_path(get_temp_directory());
	pid_path.append("server.pid");

	check_pid_file(pid_path);
	m_staleServerUnkillable = find_unkillable_server();

	procId = spawn(serverBinaryPath, commandLine.str(), workingDirectory);
	if (procId.id == 0) {
		return nullptr;
	}

	write_pid_file(pid_path, procId.id);

	// Connect
	std::shared_ptr<ipc::client> cl = connect(uri);
	if (!cl) { // Assume the server broke or was not allowed to run.
		disconnect();
		uint32_t exitcode;
		kill(procId, 0, exitcode);
		return nullptr;
	}
#else
#ifdef __APPLE__
	g_util_osx->setServerWorkingDirectoryPath(workingDirectory);
	pid_t pids[2048];
	int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids));
	int n_proc = bytes / sizeof(pids[0]);
	for (int i = 0; i < n_proc; i++) {
		struct proc_bsdinfo proc;
		int st = proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &proc, PROC_PIDTBSDINFO_SIZE);
		if (st == PROC_PIDTBSDINFO_SIZE) {
			if (strcmp("obs64", proc.pbi_name) == 0) {
				if (pids[i] != 0)
					kill(pids[i], SIGKILL);
			}
		}
	}
#elif defined(__linux__)
	terminate_stale_server_posix(uri);
#endif

	pid_t pid;
	std::vector<const char *> argv = {"obs64", uri.c_str(), version.c_str(), serverBinaryPath.c_str(), nullptr};

	posix_spawn_file_actions_t file_actions;
	posix_spawn_file_actions_t *file_actions_ptr = nullptr;
#if defined(__linux__)
	// A spawned server must never inherit closed standard descriptors. Otherwise
	// later FIFO or log-file opens can reuse fd 0/1/2, causing stdout/stderr or
	// library file IO to corrupt the IPC stream.
	posix_spawn_file_actions_init(&file_actions);
	posix_spawn_file_actions_addopen(&file_actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&file_actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&file_actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
	file_actions_ptr = &file_actions;
#endif

	char *const *spawn_env = environ;
#if defined(__linux__)
	std::vector<std::string> spawn_env_strings;
	std::vector<char *> spawn_env_ptrs;

	// Helper executables such as obs-ffmpeg-mux are launched after obs64 starts.
	// They do not have an install rpath in some libobs packages, so give the
	// server process a library path its helper children can inherit.
	const std::filesystem::path bundled_lib_dir = std::filesystem::path(serverBinaryPath).parent_path().parent_path() / "lib";
	std::error_code bundled_lib_ec;
	if (std::filesystem::is_directory(bundled_lib_dir, bundled_lib_ec)) {
		const std::filesystem::path canonical_lib_dir = std::filesystem::weakly_canonical(bundled_lib_dir, bundled_lib_ec);
		const std::string lib_dir = bundled_lib_ec ? bundled_lib_dir.lexically_normal().string() : canonical_lib_dir.string();
		const char *current_library_path = getenv("LD_LIBRARY_PATH");

		for (char **env_entry = environ; *env_entry; ++env_entry) {
			if (strncmp(*env_entry, "LD_LIBRARY_PATH=", 16) != 0)
				spawn_env_strings.emplace_back(*env_entry);
		}

		std::string library_path = "LD_LIBRARY_PATH=";
		if (current_library_path && *current_library_path)
			library_path += std::string(current_library_path) + ":";
		library_path += lib_dir;
		spawn_env_strings.push_back(library_path);

		spawn_env_ptrs.reserve(spawn_env_strings.size() + 1);
		for (std::string &entry : spawn_env_strings)
			spawn_env_ptrs.push_back(entry.data());
		spawn_env_ptrs.push_back(nullptr);
		spawn_env = spawn_env_ptrs.data();
	}
#endif

	int ret = posix_spawnp(&pid, serverBinaryPath.c_str(), file_actions_ptr, NULL, const_cast<char *const *>(argv.data()), spawn_env);
#if defined(__linux__)
	posix_spawn_file_actions_destroy(&file_actions);
#endif
	if (ret != 0) {
		std::cerr << "Could not spawn the server at " << serverBinaryPath.c_str() << " with error code: " << ret << std::endl;
		return nullptr;
	}
#if defined(__linux__)
	procId = ProcessInfo((uint64_t)pid, (uint64_t)pid);
	write_server_pid_file(uri, (uint64_t)pid);
#endif
	// Connect
	std::shared_ptr<ipc::client> cl = connect(uri);
	if (!cl) { // Assume the server broke or was not allowed to run.
		std::cerr << "Could not connect to ipc::server" << std::endl;
		disconnect();
		uint32_t exitcode;
		kill(pid, SIGKILL);
#if defined(__linux__)
		reap_spawned_process_when_exited(pid);
#endif
		return nullptr;
	}
#endif

	m_isServer = true;
	return GetConnection();
}

std::shared_ptr<ipc::client> Controller::connect(const std::string &uri)
{
	procId.exit_code = 0;
	if (m_isServer)
		return nullptr;

	if (GetConnection())
		return nullptr;

	std::shared_ptr<ipc::client> cl;
	using std::chrono::high_resolution_clock;
	const auto connect_started = high_resolution_clock::now();
	while (!cl) {
		try {
			std::string path;
#ifdef WIN32
			path = uri;
#else
			path = "/tmp/" + uri;
#endif
			cl = ipc::client::create(path);
		} catch (...) {
			cl = nullptr;
		}
		if (cl)
			break;

		if (procId.handle != 0) {
#ifdef WIN32
			// We are the owner of the server, but m_isServer is false for now.
			if (!is_process_alive(procId)) {
				break;
			}
#elif defined(__linux__)
			if (spawned_process_exited(procId))
				break;
#endif
		}

#if defined(__linux__)
		if (high_resolution_clock::now() - connect_started >= std::chrono::seconds(10))
			break;
#endif
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	if (!cl) {
		return nullptr;
	}

	{
		std::lock_guard<std::mutex> lock(m_connectionMutex);
		m_connection = cl;
		// Note: this increment in the current implementation is not strictly required for the basic
		//       stale-after-reconnect case, but it is a useful safe guard for a possible future expansion.
		// Bump epoch on successful connect to invalidate stale native wrappers, if any.
		m_connectionEpoch.fetch_add(1, std::memory_order_relaxed);
	}
	return cl;
}

void Controller::disconnect()
{
	// Stop Auto Optimizer polling and release its callback before disconnecting
	// IPC so an active run cannot retain the renderer environment or add-on.
	autoOptimizer::Shutdown();

	if (m_isServer) {
		// Call outside the lock: the IPC call can block for a long time.
		auto conn = GetConnection();
		if (conn)
			conn->call_synchronous_helper("System", "Shutdown", {});
#if defined(__linux__)
		reap_spawned_process_when_exited(procId.id);
#endif
		m_isServer = false;
	}

	std::shared_ptr<ipc::client> released;
	{
		std::lock_guard<std::mutex> lock(m_connectionMutex);
		// Bump epoch before dropping the connection so finalizers skip IPC calls for old sessions.
		m_connectionEpoch.fetch_add(1, std::memory_order_relaxed);
		released = std::move(m_connection);
	}
	// `released` goes out of scope here, outside the lock. If it is the last reference,
	// ~client_win joins the IPC worker thread, which must not happen while holding the lock.
}

uint64_t Controller::GetUnkillableStaleServer() const
{
	return m_staleServerUnkillable;
}

DWORD Controller::GetExitCode()
{
	return procId.exit_code;
}

std::shared_ptr<ipc::client> Controller::GetConnection()
{
	std::lock_guard<std::mutex> lock(m_connectionMutex);
	return m_connection;
}

uint64_t Controller::GetConnectionEpoch() const
{
	return m_connectionEpoch.load(std::memory_order_relaxed);
}

Napi::Value js_setServerPath(const Napi::CallbackInfo &info)
{
	if (info.Length() == 0) {
		Napi::Error::New(info.Env(), "Too few arguments, usage: setServerPath(<string> binaryPath[, <string> workingDirectoryPath = "
					     "get_working_directory()]).")
			.ThrowAsJavaScriptException();
		return info.Env().Undefined();
	} else if (info.Length() > 2) {
		Napi::Error::New(info.Env(), "Too many arguments.").ThrowAsJavaScriptException();
		return info.Env().Undefined();
	}

	if (!info[0].IsString()) {
		Napi::Error::New(info.Env(), "Argument 'binaryPath' must be of type 'String'.").ThrowAsJavaScriptException();
		return info.Env().Undefined();
	}
	serverBinaryPath = info[0].ToString().Utf8Value();

	if (info.Length() == 2) {
		if (!info[1].IsString()) {
			Napi::Error::New(info.Env(), "Argument 'workingDirectoryPath' must be of type 'String'.").ThrowAsJavaScriptException();
			return info.Env().Undefined();
		}

		serverWorkingPath = info[1].ToString().Utf8Value();
	} else {
#ifdef WIN32
		serverWorkingPath = get_working_directory();
#endif
	}

	return info.Env().Undefined();
}

Napi::Value js_connect(const Napi::CallbackInfo &info)
{
	if (info.Length() == 0) {
		Napi::Error::New(info.Env(), "Too few arguments, usage: connect(<string> uri).").ThrowAsJavaScriptException();
		return info.Env().Undefined();
	} else if (info.Length() > 1) {
		Napi::Error::New(info.Env(), "Too many arguments.").ThrowAsJavaScriptException();
		return info.Env().Undefined();
	} else if (!info[0].IsString()) {
		Napi::Error::New(info.Env(), "Argument 'uri' must be of type 'String'.").ThrowAsJavaScriptException();
		return info.Env().Undefined();
	}

	std::string uri = info[0].ToString().Utf8Value();
	auto cl = Controller::GetInstance().connect(uri);
	DWORD exit_code = Controller::GetInstance().GetExitCode();

#ifdef WIN32
	if (exit_code == STATUS_DLL_NOT_FOUND)
		exit_code = ProcessInfo::MISSING_DEPENDENCY;
#endif
	if (exit_code == 0 && cl == nullptr) {
		exit_code = ProcessInfo::OTHER_ERROR; // Null ipc client which can be caused due to missing obs64
	}
	return Napi::Number::New(info.Env(), exit_code);
}

Napi::Value js_host(const Napi::CallbackInfo &info)
{
	if (info.Length() == 0) {
		Napi::Error::New(info.Env(), "Too few arguments, usage: host(uri).").ThrowAsJavaScriptException();
		return info.Env().Undefined();
	} else if (info.Length() > 1) {
		Napi::Error::New(info.Env(), "Too many arguments.").ThrowAsJavaScriptException();
		return info.Env().Undefined();
	} else if (!info[0].IsString()) {
		Napi::Error::New(info.Env(), "Argument 'uri' must be of type 'String'.").ThrowAsJavaScriptException();
		return info.Env().Undefined();
	}

	std::string uri = info[0].ToString().Utf8Value();
	auto cl = Controller::GetInstance().host(uri);
	DWORD exit_code = Controller::GetInstance().GetExitCode();

#ifdef WIN32
	if (exit_code == STATUS_DLL_NOT_FOUND)
		exit_code = ProcessInfo::MISSING_DEPENDENCY;
#endif

	if (exit_code == 0 && cl == nullptr) {
		exit_code = ProcessInfo::OTHER_ERROR; // Null ipc client which can be caused due to missing obs64
	}
	return Napi::Number::New(info.Env(), exit_code);
}

Napi::Value js_getUnkillableStaleServer(const Napi::CallbackInfo &info)
{
	return Napi::Number::New(info.Env(), (double)Controller::GetInstance().GetUnkillableStaleServer());
}

Napi::Value js_disconnect(const Napi::CallbackInfo &info)
{
	Controller::GetInstance().disconnect();
	return info.Env().Undefined();
}

void Controller::Init(Napi::Env env, Napi::Object exports)
{
	auto obj = Napi::Object::New(env);
	obj.Set(Napi::String::New(env, "setServerPath"), Napi::Function::New(env, js_setServerPath));
	obj.Set(Napi::String::New(env, "connect"), Napi::Function::New(env, js_connect));
	obj.Set(Napi::String::New(env, "host"), Napi::Function::New(env, js_host));
	obj.Set(Napi::String::New(env, "disconnect"), Napi::Function::New(env, js_disconnect));
	obj.Set(Napi::String::New(env, "getUnkillableStaleServer"), Napi::Function::New(env, js_getUnkillableStaleServer));
	exports.Set("IPC", obj);
}
