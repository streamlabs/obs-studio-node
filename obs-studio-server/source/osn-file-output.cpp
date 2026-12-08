/******************************************************************************
    Copyright (C) 2016-2022 by Streamlabs (General Workings Inc)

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

#include "osn-file-output.hpp"
#include "osn-error.hpp"
#include "shared.hpp"
#include <osn-video.hpp>
#include <obs.hpp>
#include <util/platform.h>
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <mutex>
#include <set>
#include <unordered_map>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include "util-osx.hpp"
#include <sys/stat.h>
#include <unistd.h>
#endif

const char *osn::RecordingOutputId(const std::string &format)
{
	if (format == "hybrid_mp4")
		return "mp4_output";
	if (format == "hybrid_mov")
		return "mov_output";
	return "ffmpeg_muxer";
}

static bool supportsCompletedRecordingFile(const char *type)
{
	OBSOutputAutoRelease probe = obs_output_create(type, "hybrid-recording-capability", nullptr, nullptr);
	calldata_t data = {};
	const bool supported = probe && proc_handler_call(obs_output_get_proc_handler(probe), "get_last_file", &data);
	calldata_free(&data);
	return supported;
}

bool osn::RecordingOutputAvailable(const char *type)
{
	const bool mp4 = strcmp(type, "mp4_output") == 0;
	if (!mp4 && strcmp(type, "mov_output") != 0)
		return true;
	if (!obs_initialized() || !obs_get_output_flags(type))
		return false;

	// Older obs-outputs registers both IDs but lacks the completed-file path and wrote signal.
	if (mp4) {
		static const bool supported = supportsCompletedRecordingFile("mp4_output");
		return supported;
	}
	static const bool supported = supportsCompletedRecordingFile("mov_output");
	return supported;
}

std::string osn::RecordingExtension(const std::string &format)
{
	if (format == "hybrid_mp4" || format == "fragmented_mp4")
		return "mp4";
	if (format == "hybrid_mov" || format == "fragmented_mov")
		return "mov";
	if (format == "hls")
		return "m3u8";
	if (format == "mpegts")
		return "ts";
	return format;
}

namespace fs = std::filesystem;

struct RecordingPathKey {
	fs::path path;
	bool caseSensitive;

	bool operator<(const RecordingPathKey &other) const
	{
		if (caseSensitive != other.caseSensitive)
			return caseSensitive < other.caseSensitive;
#ifdef _WIN32
		return CompareStringOrdinal(path.c_str(), -1, other.path.c_str(), -1, !caseSensitive) == CSTR_LESS_THAN;
#else
		return path < other.path;
#endif
	}
};

static fs::path recording_path(const std::string &utf8)
{
#ifdef _WIN32
	std::wstring wide(utf8.size() + 1, L'\0');
	wide.resize(os_utf8_to_wcs(utf8.c_str(), utf8.size(), wide.data(), wide.size()));
	return wide;
#else
	return utf8;
#endif
}

struct RecordingDirectory {
	fs::path identity;
	bool caseSensitive;

	RecordingPathKey fileKey(const std::string &name) const
	{
#ifdef __APPLE__
		return {identity / recordingFilenameKey(name, caseSensitive), caseSensitive};
#else
		return {identity / recording_path(name), caseSensitive};
#endif
	}
};

// The file may not exist until after the callback returns. Its directory already exists,
// so directory aliases can be identified without opening or creating the recording.
static RecordingDirectory recording_directory(const std::string &path)
{
	fs::path directory = recording_path(path.empty() ? "." : path);
	if (!directory.has_filename() && directory != directory.root_path())
		directory = directory.parent_path();
#ifdef _WIN32
	HANDLE handle = CreateFileW(directory.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
				    FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle != INVALID_HANDLE_VALUE) {
		BY_HANDLE_FILE_INFORMATION info{};
		FILE_CASE_SENSITIVE_INFO sensitivity{};
		const bool sensitive = GetFileInformationByHandleEx(handle, FileCaseSensitiveInfo, &sensitivity, sizeof(sensitivity)) &&
				       (sensitivity.Flags & FILE_CS_FLAG_CASE_SENSITIVE_DIR);
		const bool identified = GetFileInformationByHandle(handle, &info) && (info.nFileIndexHigh || info.nFileIndexLow);
		CloseHandle(handle);
		if (identified)
			return {std::to_string(info.dwVolumeSerialNumber) + ":" + std::to_string(info.nFileIndexHigh) + ":" +
					std::to_string(info.nFileIndexLow),
				sensitive};
	}
	const bool caseSensitive = false;
#elif defined(__APPLE__)
	const bool caseSensitive = pathconf(directory.c_str(), _PC_CASE_SENSITIVE) > 0;
	struct stat info;
	if (stat(directory.c_str(), &info) == 0)
		return {std::to_string(info.st_dev) + ":" + std::to_string(info.st_ino), caseSensitive};
#else
	const bool caseSensitive = true;
#endif
	std::error_code error;
	auto absolute = fs::absolute(directory, error);
	return {error ? directory : absolute.lexically_normal(), caseSensitive};
}

struct RecordingFiles {
	bool noSpace;
	std::set<RecordingPathKey> paths;
};

// Both the legacy recording API and the factories reserve paths here. A native writer owns
// every segment until its terminal stop, even if an OSN wrapper is replaced during finalization.
static std::mutex s_filenameClaimMutex;
static std::unordered_map<obs_output_t *, RecordingFiles> s_recordingFiles;

static bool path_is_claimed(const RecordingPathKey &key)
{
	return std::any_of(s_recordingFiles.begin(), s_recordingFiles.end(), [&](const auto &entry) { return entry.second.paths.contains(key); });
}

// Called under s_filenameClaimMutex by the IPC start path and the muxer's pre-open split signal.
static std::string reserve_filename(const std::string &strPath, RecordingFiles &files, bool allowOverwrite)
{
	// Insert before the extension, or at the very end when there is none. Only the final component
	// counts: a dot in a directory name is not an extension. An extensionless name is reachable --
	// osn_generate_formatted_filename() appends the extension and then truncates the whole thing to
	// 255 bytes -- and giving up there would hand two live outputs the same path.
#ifdef _WIN32
	const size_t sep = strPath.find_last_of("/\\");
#else
	const size_t sep = strPath.find_last_of('/');
#endif
	const size_t nameStart = (sep == std::string::npos) ? 0 : sep + 1;
	const auto directory = recording_directory(strPath.substr(0, nameStart));
	const size_t dot = strPath.find_last_of('.');
	const size_t insertAt = (dot != std::string::npos && dot > nameStart) ? dot : strPath.size();

	std::string candidate = strPath;
	int num = 2;
	bool blockedByLiveOutput = false;

	for (;;) {
		const bool onDisk = !allowOverwrite && os_file_exists(candidate.c_str());
		auto key = directory.fileKey(candidate.substr(nameStart));
		const bool claimed = path_is_claimed(key);

		if (!onDisk && !claimed) {
			files.paths.insert(std::move(key));
			break;
		}
		if (claimed && !files.paths.contains(key))
			blockedByLiveOutput = true;

		std::string numStr = files.noSpace ? "_" : " (";
		numStr += std::to_string(num++);
		if (!files.noSpace)
			numStr += ")";

		candidate = strPath;
		candidate.insert(insertAt, numStr);
	}

	if (blockedByLiveOutput)
		blog(LOG_WARNING, "Recording path '%s' is already reserved, writing to '%s' instead.", strPath.c_str(), candidate.c_str());

	return candidate;
}

static void recording_stopped(void *owner, calldata_t *)
{
	osn::IFileOutput::ReleaseFilenames(static_cast<obs_output_t *>(owner));
}

static void resolve_recording_split(void *owner, const char *signal, calldata_t *params)
{
	if (strcmp(signal, "resolve_split_file") != 0)
		return;
	const char *proposed = calldata_string(params, "proposed_file");
	if (!proposed || !*proposed)
		return;
	std::lock_guard<std::mutex> lock(s_filenameClaimMutex);
	auto recording = s_recordingFiles.find(static_cast<obs_output_t *>(owner));
	if (recording == s_recordingFiles.end())
		return;
	const std::string path = reserve_filename(proposed, recording->second, calldata_bool(params, "allow_overwrite"));
	calldata_set_string(params, "resolved_file", path.c_str());
}

bool osn::IFileOutput::FindBestFilename(std::string &strPath, bool noSpace, obs_output_t *owner, bool allowOverwrite)
{
	if (!owner)
		return false;
	auto *handler = obs_output_get_signal_handler(owner);
	signal_handler_connect(handler, "stop", recording_stopped, owner);
	// The split signal is optional in older obs-outputs. Its listener must not reference
	// the OSN wrapper, which can go away before the native output finishes stopping.
	signal_handler_connect_global(handler, resolve_recording_split, owner);

	std::lock_guard<std::mutex> lock(s_filenameClaimMutex);
	auto [recording, inserted] = s_recordingFiles.try_emplace(owner, RecordingFiles{noSpace, {}});
	if (!inserted)
		return false;
	strPath = reserve_filename(strPath, recording->second, allowOverwrite);
	return true;
}

void osn::IFileOutput::ReleaseFilenames(obs_output_t *owner)
{
	std::lock_guard<std::mutex> lock(s_filenameClaimMutex);
	s_recordingFiles.erase(owner);
}

std::string osn::IFileOutput::CheckOutputDirectory(const std::string &path)
{
	int error = os_check_path_safe(path.c_str());
#ifdef __APPLE__
	// OBS 33.0.1test11 only checks for an empty path on macOS. Remove this fallback once libobs includes OBS #807.
	if (!error) {
		struct stat info;
		if (stat(path.c_str(), &info) != 0) {
			const int reason = errno;
			error = (reason == ENOENT || reason == ENOTDIR || reason == EACCES) ? reason : EINVAL;
		} else if (!S_ISDIR(info.st_mode)) {
			error = ENOTDIR;
		}
	}
#endif
	switch (error) {
	case 0:
		return "";
	case ELOOP:
		return "Recording folder " + path +
		       " is or is inside a symbolic link, junction, or mounted folder, which is not allowed. Choose a regular folder.";
	case ENOENT:
		return "Recording folder does not exist: " + path;
	case ENOTDIR:
		return "Recording path is not a folder: " + path;
	case EACCES:
		return "Access denied to recording folder: " + path;
	default:
		return "Recording path is not a valid folder path: " + path;
	}
}

void osn::FileOutput::OnStartFailed()
{
	IFileOutput::ReleaseFilenames(GetOutput());
}

void osn::IFileOutput::Register(ipc::server &srv)
{
	std::shared_ptr<ipc::collection> cls = std::make_shared<ipc::collection>("FileOutput");
	cls->register_function(std::make_shared<ipc::function>("GetPath", std::vector<ipc::type>{ipc::type::UInt64}, GetPath));
	cls->register_function(std::make_shared<ipc::function>("SetPath", std::vector<ipc::type>{ipc::type::UInt64, ipc::type::String}, SetPath));
	cls->register_function(std::make_shared<ipc::function>("GetFormat", std::vector<ipc::type>{ipc::type::UInt64}, GetFormat));
	cls->register_function(std::make_shared<ipc::function>("SetFormat", std::vector<ipc::type>{ipc::type::UInt64, ipc::type::String}, SetFormat));
	cls->register_function(std::make_shared<ipc::function>("GetMuxerSettings", std::vector<ipc::type>{ipc::type::UInt64}, GetMuxerSettings));
	cls->register_function(
		std::make_shared<ipc::function>("SetMuxerSettings", std::vector<ipc::type>{ipc::type::UInt64, ipc::type::String}, SetMuxerSettings));
	cls->register_function(std::make_shared<ipc::function>("GetFileFormat", std::vector<ipc::type>{ipc::type::UInt64}, GetFileFormat));
	cls->register_function(std::make_shared<ipc::function>("SetFileFormat", std::vector<ipc::type>{ipc::type::UInt64, ipc::type::UInt32}, SetFileFormat));
	cls->register_function(std::make_shared<ipc::function>("GetOverwrite", std::vector<ipc::type>{ipc::type::UInt64}, GetOverwrite));
	cls->register_function(std::make_shared<ipc::function>("SetOverwrite", std::vector<ipc::type>{ipc::type::UInt64, ipc::type::UInt32}, SetOverwrite));
	cls->register_function(std::make_shared<ipc::function>("GetNoSpace", std::vector<ipc::type>{ipc::type::UInt64}, GetNoSpace));
	cls->register_function(std::make_shared<ipc::function>("SetNoSpace", std::vector<ipc::type>{ipc::type::UInt64, ipc::type::UInt32}, SetNoSpace));
	cls->register_function(std::make_shared<ipc::function>("GetLastFile", std::vector<ipc::type>{ipc::type::UInt64, ipc::type::UInt32}, GetLastFile));
	cls->register_function(std::make_shared<ipc::function>("GetVideoCanvas", std::vector<ipc::type>{ipc::type::UInt64}, GetVideoCanvas));
	cls->register_function(std::make_shared<ipc::function>("SetVideoCanvas", std::vector<ipc::type>{ipc::type::UInt64, ipc::type::UInt64}, SetVideoCanvas));
	srv.register_collection(cls);
}

void osn::IFileOutput::GetPath(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(fileOutput->path));
	AUTO_DEBUG;
}

void osn::IFileOutput::SetPath(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	fileOutput->path = args[1].value_str;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IFileOutput::GetVideoCanvas(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	uint64_t uid = osn::Video::Manager::GetInstance().find(fileOutput->GetCanvas());

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(uid));
	AUTO_DEBUG;
}

void osn::IFileOutput::SetVideoCanvas(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	obs_video_info *canvas = osn::Video::Manager::GetInstance().find(args[1].value_union.ui64);
	if (!canvas) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Canvas reference is not valid.");
	}

	fileOutput->SetCanvas(canvas);

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IFileOutput::GetFormat(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(fileOutput->format));
	AUTO_DEBUG;
}

void osn::IFileOutput::SetFormat(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	fileOutput->format = args[1].value_str;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IFileOutput::GetMuxerSettings(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(fileOutput->muxerSettings));
	AUTO_DEBUG;
}

void osn::IFileOutput::SetMuxerSettings(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	fileOutput->muxerSettings = args[1].value_str;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IFileOutput::GetFileFormat(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "ReplayBuffer reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(fileOutput->fileFormat));
	AUTO_DEBUG;
}

void osn::IFileOutput::SetFileFormat(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "ReplayBuffer reference is not valid.");
	}

	fileOutput->fileFormat = args[1].value_str;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IFileOutput::GetOverwrite(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "ReplayBuffer reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(fileOutput->overwrite));
	AUTO_DEBUG;
}

void osn::IFileOutput::SetOverwrite(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "ReplayBuffer reference is not valid.");
	}

	fileOutput->overwrite = args[1].value_union.ui32;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IFileOutput::GetNoSpace(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "ReplayBuffer reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(fileOutput->noSpace));
	AUTO_DEBUG;
}

void osn::IFileOutput::SetNoSpace(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "ReplayBuffer reference is not valid.");
	}

	fileOutput->noSpace = args[1].value_union.ui32;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IFileOutput::GetLastFile(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	FileOutput *fileOutput = osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64);
	if (!fileOutput) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "File output reference is not valid.");
	}

	calldata_t cd = {0};
	proc_handler_t *ph = obs_output_get_proc_handler(fileOutput->GetOutput());
	proc_handler_call(ph, "get_last_file", &cd);
	const char *path = calldata_string(&cd, "path");
	path = path ? path : "";

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(path));
	calldata_free(&cd);
	AUTO_DEBUG;
}

osn::IFileOutput::Manager &osn::IFileOutput::Manager::GetInstance()
{
	static osn::IFileOutput::Manager _inst;
	return _inst;
}
