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

#include "osn-recording.hpp"
#include "osn-video-encoder.hpp"
#include "osn-audio-encoder.hpp"
#include "osn-error.hpp"
#include "shared.hpp"
#include "osn-encoders.hpp"
#include <algorithm>
#include <chrono>
#include <thread>

extern char *osn_generate_formatted_filename(const char *extension, bool space, const char *format, obs_video_info *ovi);

osn::Recording::~Recording()
{
	DeleteOutput();
}

void osn::IRecording::GetVideoEncoder(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	blog(LOG_WARNING, "Function %s is deprecated", __func__);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IRecording::SetVideoEncoder(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Simple recording reference is not valid.");
	}

	if (args[1].value_union.ui64 == UINT64_MAX) {
		recording->videoEncoder = nullptr;
		rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
		AUTO_DEBUG;
		return;
	}

	obs_encoder_t *encoder = osn::VideoEncoder::Manager::GetInstance().find(args[1].value_union.ui64);
	if (!encoder) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Encoder reference is not valid.");
	}

	//verify the encoder is compatible before setting it - need config ID for simple mode in order to find correct settings
	const char *encID = obs_encoder_get_id(encoder);
	if (recording->simple) {
		const char *quality = utility::GetSafeString(config_get_string(ConfigManager::getInstance().getBasic(), "SimpleOutput", "RecQuality"));
		if (strcmp(quality, "Stream") == 0)
			encID = utility::GetSafeString(config_get_string(ConfigManager::getInstance().getBasic(), "SimpleOutput", "StreamEncoder"));
		else
			encID = utility::GetSafeString(config_get_string(ConfigManager::getInstance().getBasic(), "SimpleOutput", "RecEncoder"));
	}
	if (!osn::EncoderUtils::isEncoderCompatibleRecording(encID, recording->format, recording->simple)) {
		PRETTY_ERROR_RETURN(ErrorCode::CriticalError, "The specified video encoder is not valid for recording.");
	}

	recording->videoEncoder = encoder;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IRecording::Query(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	auto signalOpt = recording->PopReceivedSignal();
	if (!signalOpt.has_value()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
		AUTO_DEBUG;
		return;
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value("recording"));
	rval.push_back(ipc::value(signalOpt.value().signal));
	rval.push_back(ipc::value(signalOpt.value().code));
	rval.push_back(ipc::value(signalOpt.value().errorMessage));

	AUTO_DEBUG;
}

// Mirrors the replay buffer's prefix/suffix handling. Only the caller-supplied parts are stripped
// of reserved characters; fileFormat is left exactly as configured.
static void remove_reserved_file_characters(std::string &s)
{
	std::replace(s.begin(), s.end(), '/', '_');
	std::replace(s.begin(), s.end(), '\\', '_');
	std::replace(s.begin(), s.end(), '*', '_');
	std::replace(s.begin(), s.end(), '?', '_');
	std::replace(s.begin(), s.end(), '"', '_');
	std::replace(s.begin(), s.end(), '|', '_');
	std::replace(s.begin(), s.end(), ':', '_');
	std::replace(s.begin(), s.end(), '>', '_');
	std::replace(s.begin(), s.end(), '<', '_');
}

std::string osn::Recording::DecoratedFileFormat() const
{
	std::string decorated;

	if (prefix.size()) {
		std::string p = prefix;
		remove_reserved_file_characters(p);
		decorated += p;
		if (decorated.size() && decorated.back() != ' ')
			decorated += " ";
	}

	decorated += fileFormat;

	if (suffix.size()) {
		std::string s = suffix;
		remove_reserved_file_characters(s);
		if (s.front() != ' ')
			decorated += " ";
		decorated += s;
	}

	return decorated;
}

void osn::IRecording::GetPrefix(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(recording->prefix));
	AUTO_DEBUG;
}

void osn::IRecording::SetPrefix(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	recording->prefix = args[1].value_str;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IRecording::GetSuffix(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(recording->suffix));
	AUTO_DEBUG;
}

void osn::IRecording::SetSuffix(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	recording->suffix = args[1].value_str;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

std::string osn::IRecording::GenerateSpecifiedFilename(const std::string &extension, bool noSpace, const std::string &format, obs_video_info *ovi)
{
	char *filename = osn_generate_formatted_filename(extension.c_str(), !noSpace, format.c_str(), ovi);
	if (filename == nullptr) {
		throw "Invalid filename";
	}

	std::string result(filename);

	bfree(filename);

	return result;
}

obs_encoder_t *osn::IRecording::duplicate_encoder(obs_encoder_t *src, uint64_t trackIndex)
{
	if (!src)
		return nullptr;

	obs_encoder_t *dst = nullptr;
	std::string name = obs_encoder_get_name(src);
	name += "-duplicate";

	if (obs_encoder_get_type(src) == OBS_ENCODER_AUDIO) {
		dst = obs_audio_encoder_create(obs_encoder_get_id(src), name.c_str(), obs_encoder_get_settings(src), trackIndex, nullptr);
		//this allows shutdown code in nodeobs_api to release the object
		osn::AudioEncoder::Manager::GetInstance().allocate(dst);
	} else if (obs_encoder_get_type(src) == OBS_ENCODER_VIDEO) {
		dst = obs_video_encoder_create(obs_encoder_get_id(src), name.c_str(), obs_encoder_get_settings(src), nullptr);
		//this allows shutdown code in nodeobs_api to release the object
		osn::VideoEncoder::Manager::GetInstance().allocate(dst);
	}

	return dst;
}

void osn::IRecording::SplitFile(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording || !recording->GetOutput()) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	calldata_t cd = {0};

	proc_handler_t *ph = obs_output_get_proc_handler(recording->GetOutput());
	proc_handler_call(ph, "split_file", &cd);
	calldata_free(&cd);

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IRecording::GetEnableFileSplit(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((uint32_t)recording->enableFileSplit));
	AUTO_DEBUG;
}

void osn::IRecording::SetEnableFileSplit(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	recording->enableFileSplit = args[1].value_union.ui32;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IRecording::GetSplitType(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((uint32_t)recording->splitType));
	AUTO_DEBUG;
}

void osn::IRecording::SetSplitType(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	recording->splitType = (enum SplitFileType)args[1].value_union.ui32;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IRecording::GetSplitTime(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((uint32_t)recording->splitTime));
	AUTO_DEBUG;
}

void osn::IRecording::SetSplitTime(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	recording->splitTime = args[1].value_union.ui32;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IRecording::GetSplitSize(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((uint32_t)recording->splitSize));
	AUTO_DEBUG;
}

void osn::IRecording::SetSplitSize(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	recording->splitSize = args[1].value_union.ui32;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void osn::IRecording::GetFileResetTimestamps(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((uint32_t)recording->fileResetTimestamps));
	AUTO_DEBUG;
}

void osn::IRecording::SetFileResetTimestamps(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	Recording *recording = static_cast<Recording *>(osn::IFileOutput::Manager::GetInstance().find(args[0].value_union.ui64));
	if (!recording) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Recording reference is not valid.");
	}

	recording->fileResetTimestamps = args[1].value_union.ui32;

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

const char *osn::Recording::PrepareOutput(const char *type)
{
	if (auto *output = GetOutput(); output && obs_output_active(output)) {
		if (!HasReceivedStop())
			return "Recording is already active.";

		// libobs can emit stop and wrote while its encoder shutdown thread is still running.
		// Even deactivate fires before the active flag clears and encoder changes are safe.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		while (obs_output_active(output)) {
			if (std::chrono::steady_clock::now() >= deadline)
				return "The previous recording is still stopping. Try again.";
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
	if (!RecordingOutputAvailable(type))
		return "The installed OBS build does not support Hybrid recording in Streamlabs.";
	if (!GetOutput() || strcmp(obs_output_get_id(GetOutput()), type) != 0)
		CreateOutput(type, "recording");
	return GetOutput() ? nullptr : "Error while creating the recording output.";
}

void osn::Recording::ConfigureRecFileSplitting(obs_data_t *settings) const
{
	obs_data_set_bool(settings, "split_file", enableFileSplit);
	if (!enableFileSplit)
		return;

	obs_data_set_int(settings, "max_time_sec", splitType == SplitFileType::TIME ? splitTime : 0);
	obs_data_set_int(settings, "max_size_mb", splitType == SplitFileType::SIZE ? splitSize : 0);

	obs_data_set_string(settings, "directory", path.c_str());
	obs_data_set_string(settings, "format", DecoratedFileFormat().c_str());
	obs_data_set_string(settings, "extension", RecordingExtension(format).c_str());
	obs_data_set_bool(settings, "allow_spaces", !noSpace);
	obs_data_set_bool(settings, "allow_overwrite", overwrite);
	obs_data_set_bool(settings, "reset_timestamps", fileResetTimestamps);
}
