#include <catch2/catch_test_macros.hpp>

#include <obs.hpp>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "obs-setup.hpp"
#include "osn-advanced-streaming.hpp"
#include "osn-audio-track.hpp"
#include "osn-encoders.hpp"
#include "osn-error.hpp"
#include "osn-simple-streaming.hpp"
#include "scoped-helpers.hpp"

namespace {

template<typename Stream, typename API> struct RetainedStream {
	std::unique_ptr<obs_video_info, decltype(&obs_remove_video_info)> canvas{obs_create_video_info(), obs_remove_video_info};
	OBSEncoderAutoRelease video = obs_video_encoder_create(ADVANCED_ENCODER_X264, "stream-video", nullptr, nullptr);
	OBSServiceAutoRelease rtmp = obs_service_create("rtmp_custom", "rtmp", nullptr, nullptr);
	OBSServiceAutoRelease whip = obs_service_create("whip_custom", "whip", nullptr, nullptr);
	Stream stream;
	const uint64_t id = osn::IStreaming::Manager::GetInstance().allocate(&stream);

	~RetainedStream()
	{
		osn::IStreaming::Manager::GetInstance().free(&stream);
		delete stream.delay;
		delete stream.network;
		delete stream.reconnect;
	}

	void initialize()
	{
		REQUIRE(canvas);
		canvas->base_width = canvas->output_width = 320;
		canvas->base_height = canvas->output_height = 180;
		REQUIRE(obs_reset_video(canvas.get()) == OBS_VIDEO_SUCCESS);
		REQUIRE(video);
		stream.SetCanvas(canvas.get());
		stream.videoEncoder = video;
	}

	obs_encoder_t *startAndCheck(obs_service_t *service, const char *codec, size_t mixer, int bitrate)
	{
		REQUIRE(service);
		// Empty servers make libobs reject the connection synchronously after OSN attaches the encoders.
		REQUIRE_FALSE(obs_service_can_try_to_connect(service));
		stream.service = service;
		std::vector<ipc::value> response;
		API::Start(nullptr, 0, {ipc::value(id)}, response);
		REQUIRE(response.size() == 1);
		REQUIRE(static_cast<ErrorCode>(response[0].value_union.ui64) == ErrorCode::Ok);
		obs_output_t *output = stream.GetOutput();
		REQUIRE(output);
		CHECK(std::string(obs_output_get_id(output)) == (service == whip.Get() ? "whip_output" : "rtmp_output"));
		obs_encoder_t *audio = obs_output_get_audio_encoder(output, 0);
		REQUIRE(audio);
		REQUIRE(obs_encoder_get_codec(audio));
		CHECK(std::string(obs_encoder_get_codec(audio)) == codec);
		CHECK(obs_encoder_get_mixer_index(audio) == mixer);
		OBSDataAutoRelease settings = obs_encoder_get_settings(audio);
		CHECK(obs_data_get_int(settings, "bitrate") == bitrate);
		return audio;
	}
};

struct ScopedTrack {
	osn::AudioTrack track{192, "Track 3"};
	osn::AudioTrack *previous = std::exchange(osn::IAudioTrack::audioTrackConfigs[2], &track);
	~ScopedTrack() { osn::IAudioTrack::audioTrackConfigs[2] = previous; }
};

} // namespace

TEST_CASE("Simple streaming uses Opus only for WHIP and preserves the supplied AAC encoder", "[streaming][whip]")
{
	osn::tests::ObsSetup setup;
	osn::tests::ScopedConfigValue x264(ConfigManager::getInstance().getBasic(), "SimpleOutput", "StreamEncoder", SIMPLE_ENCODER_X264);
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "bitrate", 192);
	OBSEncoderAutoRelease aac = obs_audio_encoder_create(SIMPLE_AUDIO_ENCODER_AAC, "stream-audio", settings, 0, nullptr);
	REQUIRE(aac);
	RetainedStream<osn::SimpleStreaming, osn::ISimpleStreaming> test;
	test.initialize();
	test.stream.audioEncoder = aac;
	CHECK(test.startAndCheck(test.rtmp, "aac", 0, 192) == aac.Get());
	CHECK(test.startAndCheck(test.whip, "opus", 0, 192) != aac.Get());
	CHECK(test.stream.audioEncoder == aac.Get());
	obs_data_set_int(settings, "bitrate", 128);
	obs_encoder_update(aac, settings);
	test.startAndCheck(test.whip, "opus", 0, 128);
	CHECK(test.startAndCheck(test.rtmp, "aac", 0, 128) == aac.Get());
}

TEST_CASE("Advanced streaming switches codecs on the same selected track for WHIP and RTMP", "[streaming][whip]")
{
	osn::tests::ObsSetup setup;
	ScopedTrack selected;
	RetainedStream<osn::AdvancedStreaming, osn::IAdvancedStreaming> test;
	test.initialize();
	test.stream.audioTrack = 3;
	test.startAndCheck(test.rtmp, "aac", 2, 192);
	test.startAndCheck(test.whip, "opus", 2, 192);
	selected.track.bitrate = 128;
	test.startAndCheck(test.whip, "opus", 2, 128);
	test.startAndCheck(test.rtmp, "aac", 2, 128);
}
