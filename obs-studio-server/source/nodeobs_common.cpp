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

#include <condition_variable>
#include <iomanip>
#include <map>
#include "nodeobs_content.h"

/* For sceneitem transform modifications.
 * We should consider moving this to another module */
#include <graphics/matrix4.h>

#include "osn-error.hpp"
#include "shared.hpp"
#include "osn-video.hpp"
#include "osn-common.hpp"
#include "osn-screenshot.hpp"

#include <obs.hpp>
#include <cmath>
#include <cstring>
#include <thread>

std::map<std::string, OBS::Display *> displays;
std::recursive_mutex displaysMutex;
static std::condition_variable_any displaysCondition;
static bool videoContextRemovalInProgress = false;
static bool displayDetachInProgress = false;
static bool displaysShuttingDown = false;

static bool RejectDisplayCallDuringShutdown(std::vector<ipc::value> &rval)
{
	if (!displaysShuttingDown)
		return false;
	rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
	rval.push_back(ipc::value("Display is shutting down."));
	return true;
}
std::string sourceSelected;
bool firstDisplayCreation = true;

std::thread *windowMessage = NULL;
ipc::server *g_srv;
bool displayCreated = false;

/* A lot of the sceneitem functionality is a lazy copy-pasta from the Qt UI. */
// https://github.com/jp9000/obs-studio/blob/master/UI/window-basic-main.cpp#L4888
static void GetItemBox(obs_sceneitem_t *item, vec3 &tl, vec3 &br)
{
	matrix4 boxTransform;
	obs_sceneitem_get_box_transform(item, &boxTransform);

	vec3_set(&tl, M_INFINITE, M_INFINITE, 0.0f);
	vec3_set(&br, -M_INFINITE, -M_INFINITE, 0.0f);

	auto GetMinPos = [&](float x, float y) {
		vec3 pos;
		vec3_set(&pos, x, y, 0.0f);
		vec3_transform(&pos, &pos, &boxTransform);
		vec3_min(&tl, &tl, &pos);
		vec3_max(&br, &br, &pos);
	};

	GetMinPos(0.0f, 0.0f);
	GetMinPos(1.0f, 0.0f);
	GetMinPos(0.0f, 1.0f);
	GetMinPos(1.0f, 1.0f);
}

static vec3 GetItemTL(obs_sceneitem_t *item)
{
	vec3 tl, br;
	GetItemBox(item, tl, br);
	return tl;
}

static void SetItemTL(obs_sceneitem_t *item, const vec3 &tl)
{
	vec3 newTL;
	vec2 pos;

	obs_sceneitem_get_pos(item, &pos);
	newTL = GetItemTL(item);
	pos.x += tl.x - newTL.x;
	pos.y += tl.y - newTL.y;
	obs_sceneitem_set_pos(item, &pos);
}

static bool CenterAlignSelectedItems(obs_scene_t *scene, obs_sceneitem_t *item, void *param)
{
	obs_bounds_type boundsType = *reinterpret_cast<obs_bounds_type *>(param);

	if (!obs_sceneitem_selected(item))
		return true;

	obs_video_info ovi = {0};
	obs_get_video_info_scene_item(item, &ovi);

	obs_transform_info itemInfo;
	vec2_set(&itemInfo.pos, 0.0f, 0.0f);
	vec2_set(&itemInfo.scale, 1.0f, 1.0f);
	itemInfo.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
	itemInfo.rot = 0.0f;

	vec2_set(&itemInfo.bounds, float(ovi.base_width), float(ovi.base_height));
	itemInfo.bounds_type = boundsType;
	itemInfo.bounds_alignment = OBS_ALIGN_CENTER;

	obs_sceneitem_set_info2(item, &itemInfo);

	UNUSED_PARAMETER(scene);
	return true;
}

static bool MultiplySelectedItemScale(obs_scene_t *scene, obs_sceneitem_t *item, void *param)
{
	vec2 &mul = *reinterpret_cast<vec2 *>(param);

	if (!obs_sceneitem_selected(item))
		return true;

	vec3 tl = GetItemTL(item);

	vec2 scale;
	obs_sceneitem_get_scale(item, &scale);
	vec2_mul(&scale, &scale, &mul);
	obs_sceneitem_set_scale(item, &scale);

	SetItemTL(item, tl);

	UNUSED_PARAMETER(scene);
	return true;
}

#ifdef _WIN32

static void OnDeviceLost(void *data)
{
	// Do nothing
	UNUSED_PARAMETER(data);
}

static void OnDeviceRebuilt(void *device, void *data)
{
	std::scoped_lock lock(displaysMutex);
	if (displaysShuttingDown)
		return;

	for (const auto &p : displays) {
		if (auto display = p.second) {
			// After device is rebuilt, there are can be problems with incorrect size of display
			// In order to fix this, need to update the display by adjusting it's size
			// TODO: find a better way to fix this
			const auto size = display->GetSize();
			display->SetSize(size.first, size.second);
		}
	}
}
#endif

void OBS_content::Register(ipc::server &srv)
{
	std::shared_ptr<ipc::collection> cls = std::make_shared<ipc::collection>("Display");

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setDayTheme", std::vector<ipc::type>{ipc::type::UInt32}, OBS_content_setDayTheme));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_createDisplay",
							       std::vector<ipc::type>{ipc::type::UInt64, ipc::type::String, ipc::type::Int32, ipc::type::Int32,
										      ipc::type::UInt64},
							       OBS_content_createDisplay));

	cls->register_function(
		std::make_shared<ipc::function>("OBS_content_destroyDisplay", std::vector<ipc::type>{ipc::type::String}, OBS_content_destroyDisplay));
	cls->register_function(std::make_shared<ipc::function>("OBS_content_detachDisplays", std::vector<ipc::type>{}, OBS_content_detachDisplaysIPC));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_getDisplayPreviewOffset", std::vector<ipc::type>{ipc::type::String},
							       OBS_content_getDisplayPreviewOffset));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_getDisplayPreviewSize", std::vector<ipc::type>{ipc::type::String},
							       OBS_content_getDisplayPreviewSize));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_createSourcePreviewDisplay",
							       std::vector<ipc::type>{ipc::type::UInt64, ipc::type::String, ipc::type::String,
										      ipc::type::UInt32, ipc::type::UInt64},
							       OBS_content_createSourcePreviewDisplay));

	cls->register_function(std::make_shared<ipc::function>(
		"OBS_content_resizeDisplay", std::vector<ipc::type>{ipc::type::String, ipc::type::UInt32, ipc::type::UInt32}, OBS_content_resizeDisplay));

	cls->register_function(std::make_shared<ipc::function>(
		"OBS_content_moveDisplay", std::vector<ipc::type>{ipc::type::String, ipc::type::UInt32, ipc::type::UInt32}, OBS_content_moveDisplay));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setPaddingSize", std::vector<ipc::type>{ipc::type::String, ipc::type::UInt32},
							       OBS_content_setPaddingSize));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setPaddingColor",
							       std::vector<ipc::type>{ipc::type::String, ipc::type::UInt32, ipc::type::UInt32,
										      ipc::type::UInt32, ipc::type::UInt32},
							       OBS_content_setPaddingColor));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setBackgroundColor",
							       std::vector<ipc::type>{ipc::type::String, ipc::type::UInt32, ipc::type::UInt32,
										      ipc::type::UInt32, ipc::type::UInt32},
							       OBS_content_setBackgroundColor));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setOutlineColor",
							       std::vector<ipc::type>{ipc::type::String, ipc::type::UInt32, ipc::type::UInt32,
										      ipc::type::UInt32, ipc::type::UInt32},
							       OBS_content_setOutlineColor));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setCropOutlineColor",
							       std::vector<ipc::type>{ipc::type::String, ipc::type::UInt32, ipc::type::UInt32,
										      ipc::type::UInt32, ipc::type::UInt32},
							       OBS_content_setCropOutlineColor));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setShouldDrawUI", std::vector<ipc::type>{ipc::type::String, ipc::type::Int32},
							       OBS_content_setShouldDrawUI));

	cls->register_function(std::make_shared<ipc::function>("GetSceneItemBounds", std::vector<ipc::type>{ipc::type::String}, GetSceneItemBounds));
	cls->register_function(
		std::make_shared<ipc::function>("SetSnapGuides", std::vector<ipc::type>{ipc::type::String, ipc::type::Float, ipc::type::Float}, SetSnapGuides));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setDrawGuideLines", std::vector<ipc::type>{ipc::type::String, ipc::type::Int32},
							       OBS_content_setDrawGuideLines));

	cls->register_function(std::make_shared<ipc::function>("OBS_content_setDrawRotationHandle", std::vector<ipc::type>{ipc::type::String, ipc::type::Int32},
							       OBS_content_setDrawRotationHandle));

	cls->register_function(
		std::make_shared<ipc::function>("OBS_content_createIOSurface", std::vector<ipc::type>{ipc::type::String}, OBS_content_createIOSurface));

	cls->register_function(std::make_shared<ipc::function>(
		"OBS_content_takeScreenshot", std::vector<ipc::type>{ipc::type::Binary, ipc::type::String, ipc::type::String, ipc::type::UInt32},
		OBS_content_takeScreenshot));

	cls->register_function(
		std::make_shared<ipc::function>("OBS_content_getScreenshotResult", std::vector<ipc::type>{ipc::type::UInt64}, OBS_content_getScreenshotResult));

	srv.register_collection(cls);
	g_srv = &srv;
}

OBS_content::VideoContextRemovalResult OBS_content::BeginVideoContextRemoval(uint64_t canvasId, obs_video_info *&canvas)
{
	std::unique_lock lock(displaysMutex);
	displaysCondition.wait(lock, [] { return !videoContextRemovalInProgress && !displayDetachInProgress; });

	canvas = osn::Video::Manager::GetInstance().find(canvasId);
	if (!canvas)
		return VideoContextRemovalResult::InvalidCanvas;

	for (const auto &entry : displays) {
		if (entry.second->Canvas() == canvas)
			return VideoContextRemovalResult::DisplayInUse;
	}

	videoContextRemovalInProgress = true;
	return VideoContextRemovalResult::Ready;
}

void OBS_content::EndVideoContextRemoval()
{
	{
		std::scoped_lock lock(displaysMutex);
		videoContextRemovalInProgress = false;
	}
	displaysCondition.notify_all();
}

void popupAeroDisabledWindow(void)
{
#ifdef WIN32
	MessageBox(NULL,
		   TEXT("Streamlabs Desktop needs Aero enabled to run properly on Windows 7.  "
			"If you've disabled Aero for performance reasons, "
			"you may still use the app, but you will need to keep the window maximized.\n\n\n\n\n"
			"This is a workaround to keep Streamlabs Desktop running and not the preferred route. "
			"We recommend upgrading to Windows 10 or enabling Aero."),
		   TEXT("Aero is disabled"), MB_OK);
#endif
}

void OBS_content::OBS_content_setDayTheme(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	OBS::Display::SetDayTheme((bool)args[0].value_union.ui32);

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_createDisplay(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::unique_lock lock(displaysMutex);
	displaysCondition.wait(lock, [] { return !videoContextRemovalInProgress; });
	if (displaysShuttingDown) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Cannot create a display during shutdown."));
		return;
	}

	uint64_t windowHandle = args[0].value_union.ui64;
	auto found = displays.find(args[1].value_str);

	/* If found, do nothing since it would
	be a memory leak otherwise. */
	if (found != displays.end()) {
		std::cerr << "Duplicate key provided to createDisplay: " << args[1].value_str << std::endl;
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Duplicate key provided to createDisplay: " + args[1].value_str));
		return;
	}

	enum obs_video_rendering_mode mode = OBS_MAIN_VIDEO_RENDERING;
	switch (args[2].value_union.i32) {
	case 0:
		mode = OBS_MAIN_VIDEO_RENDERING;
		break;
	case 1:
		mode = OBS_STREAMING_VIDEO_RENDERING;
		break;
	case 2:
		mode = OBS_RECORDING_VIDEO_RENDERING;
		break;
	}

	const uint64_t canvasId = args[4].value_union.ui64;
	obs_video_info *canvas = osn::Video::Manager::GetInstance().find(canvasId);
	if (!canvas && canvasId != osn::common::INVALID_ID) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Invalid video context for display."));
		return;
	}
	try {
#ifdef WIN32
		displays.insert_or_assign(args[1].value_str, new OBS::Display(windowHandle, mode, args[3].value_union.ui32, canvas));
		if (!IsWindows8OrGreater()) {
			BOOL enabled = FALSE;
			DwmIsCompositionEnabled(&enabled);
			if (!enabled && firstDisplayCreation) {
				windowMessage = new std::thread(popupAeroDisabledWindow);
			}
		}
#else
		OBS::Display *display = new OBS::Display(windowHandle, mode, args[3].value_union.i32, canvas);
		displays.insert_or_assign(args[1].value_str, display);
#endif

		// device rebuild functionality available only with D3D
#ifdef _WIN32
		if (firstDisplayCreation) {
			obs_enter_graphics();

			gs_device_loss callbacks;
			callbacks.device_loss_release = &OnDeviceLost;
			callbacks.device_loss_rebuild = &OnDeviceRebuilt;
			callbacks.data = nullptr;

			gs_register_loss_callbacks(&callbacks);
			obs_leave_graphics();
		}
#endif
	} catch (const std::exception &e) {
		std::string message(std::string("Display creation failed: ") + e.what());
		std::cerr << message << std::endl;
		blog(LOG_ERROR, "%s", message.data());
	}

	firstDisplayCreation = false;
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_destroyDisplay(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (displaysShuttingDown) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
		return;
	}

	auto found = displays.find(args[0].value_str);

	if (found == displays.end()) {
		std::cerr << "Failed to find key for destruction: " << args[0].value_str << std::endl;
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Failed to find key for destruction: " + args[0].value_str));
		return;
	}

	if (windowMessage != NULL && windowMessage->joinable())
		windowMessage->join();

	delete found->second;
	displays.erase(found);

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_detachDisplays()
{
	std::vector<OBS::Display *> activeDisplays;
	{
		std::unique_lock lock(displaysMutex);
		displaysCondition.wait(lock, [] { return !videoContextRemovalInProgress && !displayDetachInProgress; });
		if (displaysShuttingDown)
			return;

		activeDisplays.reserve(displays.size());
		for (const auto &entry : displays)
			activeDisplays.push_back(entry.second);
		displaysShuttingDown = true;
		displayDetachInProgress = true;
	}

	for (auto *display : activeDisplays)
		display->DetachCanvas();

	{
		std::scoped_lock lock(displaysMutex);
		displayDetachInProgress = false;
	}
	displaysCondition.notify_all();
}

void OBS_content::OBS_content_detachDisplaysIPC(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	OBS_content_detachDisplays();
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
}

void OBS_content::OBS_content_shutdownDisplays()
{
	std::map<std::string, OBS::Display *> doomed;
	{
		std::unique_lock lock(displaysMutex);
		displaysCondition.wait(lock, [] { return !videoContextRemovalInProgress && !displayDetachInProgress; });
		displaysShuttingDown = true;
		displayDetachInProgress = true;
		doomed.swap(displays);
	}

	blog(LOG_DEBUG, "Displays remaining till shutdown %d", doomed.size());
	for (const auto &entry : doomed)
		delete entry.second;

	{
		std::scoped_lock lock(displaysMutex);
		displayDetachInProgress = false;
	}
	displaysCondition.notify_all();
}

void OBS_content::OBS_content_resetDisplayShutdownState()
{
	std::unique_lock lock(displaysMutex);
	displaysCondition.wait(lock, [] { return !videoContextRemovalInProgress && !displayDetachInProgress; });
	// Detachment alone leaves displays in the registry; only a full teardown
	// makes it safe to accept new displays for the next OBS instance.
	if (displays.empty())
		displaysShuttingDown = false;
}

void OBS_content::OBS_content_createSourcePreviewDisplay(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::unique_lock lock(displaysMutex);
	displaysCondition.wait(lock, [] { return !videoContextRemovalInProgress; });
	if (displaysShuttingDown) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Cannot create a display during shutdown."));
		return;
	}

	uint64_t windowHandle = args[0].value_union.ui64;

	auto found = displays.find(args[2].value_str);

	/* If found, do nothing since it would
	be a memory leak otherwise. */
	if (found != displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Duplicate key provided to createDisplay!"));
		return;
	}

	const uint64_t canvasId = args[4].value_union.ui64;
	obs_video_info *canvas = osn::Video::Manager::GetInstance().find(canvasId);
	if (!canvas && canvasId != osn::common::INVALID_ID) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Invalid video context for source preview display."));
		return;
	}
	try {
		OBS::Display *display = new OBS::Display(windowHandle, OBS_MAIN_VIDEO_RENDERING, args[1].value_str, args[3].value_union.ui32, canvas);
		displays.insert_or_assign(args[2].value_str, display);
	} catch (const std::exception &e) {
		std::string message(std::string("Source preview display creation failed: ") + e.what());
		std::cerr << message << std::endl;
		blog(LOG_ERROR, "%s", message.data());
	}

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_resizeDisplay(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	auto value = displays.find(args[0].value_str);
	if (value == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Invalid key provided to resizeDisplay: " + args[0].value_str));
		return;
	}

	OBS::Display *display = value->second;

	blog(LOG_INFO, ">> OBS_content::OBS_content_resizeDisplay() width: %u; height: %u", args[1].value_union.ui32, args[2].value_union.ui32);

	display->m_gsInitData.cx = args[1].value_union.ui32;
	display->m_gsInitData.cy = args[2].value_union.ui32;

#ifdef WIN32
	display->SetSize(display->m_gsInitData.cx, display->m_gsInitData.cy);
#else
	// Resize Display
	obs_display_resize(display->m_display, display->m_gsInitData.cx, display->m_gsInitData.cy);

	// Store new size.
	display->UpdatePreviewArea();
#endif
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_moveDisplay(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	auto value = displays.find(args[0].value_str);
	if (value == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Invalid key provided to moveDisplay: " + args[0].value_str));
		return;
	}

	OBS::Display *display = value->second;

	int x = args[1].value_union.ui32;
	int y = args[2].value_union.ui32;

	display->m_position.first = x;
	display->m_position.second = y;

	display->SetPosition(x, y);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_setPaddingSize(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}

	it->second->SetPaddingSize(args[1].value_union.ui32);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
	return;
}

void OBS_content::OBS_content_setPaddingColor(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	union {
		uint32_t rgba;
		uint8_t c[4];
	} color;

	// Assign Color
	color.c[0] = (uint8_t)(args[1].value_union.ui32);
	color.c[1] = (uint8_t)(args[2].value_union.ui32);
	color.c[2] = (uint8_t)(args[3].value_union.ui32);
	if (args[4].value_union.ui32 != NULL)
		color.c[3] = (uint8_t)(args[4].value_union.ui32 * 255.0);

	else
		color.c[3] = 255;

	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}

	it->second->SetPaddingColor(color.c[0], color.c[1], color.c[2], color.c[3]);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
	return;
}

void OBS_content::OBS_content_setBackgroundColor(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	union {
		uint32_t rgba;
		uint8_t c[4];
	} color;

	// Assign Color
	color.c[0] = (uint8_t)(args[1].value_union.ui32);
	color.c[1] = (uint8_t)(args[2].value_union.ui32);
	color.c[2] = (uint8_t)(args[3].value_union.ui32);
	if (args[4].value_union.ui32 != NULL)
		color.c[3] = (uint8_t)(args[4].value_union.ui32 * 255.0);

	else
		color.c[3] = 255;

	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}

	it->second->SetBackgroundColor(color.c[0], color.c[1], color.c[2], color.c[3]);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
	return;
}

void OBS_content::OBS_content_setOutlineColor(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	union {
		uint32_t rgba;
		uint8_t c[4];
	} color;

	// Assign Color
	color.c[0] = (uint8_t)(args[1].value_union.ui32);
	color.c[1] = (uint8_t)(args[2].value_union.ui32);
	color.c[2] = (uint8_t)(args[3].value_union.ui32);
	if (args[4].value_union.ui32 != NULL)
		color.c[3] = (uint8_t)(args[4].value_union.ui32 * 255.0);

	else
		color.c[3] = 255;

	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		/*isolate->ThrowException(
		      v8::Exception::SyntaxError(
		            v8::String::NewFromUtf8(isolate, "{displayKey} is not valid!")
		      )
		);*/
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}

	it->second->SetOutlineColor(color.c[0], color.c[1], color.c[2], color.c[3]);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
	return;
}

void OBS_content::OBS_content_setCropOutlineColor(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	union {
		uint32_t rgba;
		uint8_t c[4];
	} color;

	// Assign Color
	color.c[0] = (uint8_t)(args[1].value_union.ui32);
	color.c[1] = (uint8_t)(args[2].value_union.ui32);
	color.c[2] = (uint8_t)(args[3].value_union.ui32);
	if (args[4].value_union.ui32 != NULL) {
		color.c[3] = (uint8_t)(args[4].value_union.ui32);
	} else
		color.c[3] = 255;

	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}

	it->second->SetCropOutlineColor(color.c[0], color.c[1], color.c[2], color.c[3]);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
	return;
}

void OBS_content::OBS_content_setShouldDrawUI(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}

	it->second->SetDrawUI((bool)args[1].value_union.i32);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_getDisplayPreviewOffset(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	auto value = displays.find(args[0].value_str);
	if (value == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Invalid key provided to moveDisplay: " + args[0].value_str));
		return;
	}

	OBS::Display *display = value->second;

	auto offset = display->GetPreviewOffset();

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((int32_t)offset.first));
	rval.push_back(ipc::value((int32_t)offset.second));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_getDisplayPreviewSize(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	auto value = displays.find(args[0].value_str);
	if (value == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Invalid key provided to moveDisplay: " + args[0].value_str));
		return;
	}

	OBS::Display *display = value->second;

	auto size = display->GetPreviewSize();

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((int32_t)size.first));
	rval.push_back(ipc::value((int32_t)size.second));
	AUTO_DEBUG;
}

void OBS_content::GetSceneItemBounds(void *, int64_t, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	OBSSourceAutoRelease source = obs_get_source_by_name(args[0].value_str.c_str());
	obs_scene_t *scene = obs_scene_from_source(source);
	if (!scene) {
		PRETTY_ERROR_RETURN(ErrorCode::InvalidReference, "Scene does not exist.");
	}
	rval.emplace_back((uint64_t)ErrorCode::Ok);
	obs_scene_enum_items(
		scene,
		[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
			if (!(obs_source_get_output_flags(obs_sceneitem_get_source(item)) & OBS_SOURCE_VIDEO))
				return true;
			obs_sceneitem_force_update_transform(item);
			vec3 tl, br;
			GetItemBox(item, tl, br);
			if (!std::isfinite(tl.x) || !std::isfinite(tl.y) || !std::isfinite(br.x) || !std::isfinite(br.y) || br.x <= tl.x || br.y <= tl.y)
				return true;
			auto &result = *static_cast<std::vector<ipc::value> *>(param);
			result.emplace_back(obs_sceneitem_get_id(item));
			result.emplace_back(tl.x);
			result.emplace_back(tl.y);
			result.emplace_back(br.x - tl.x);
			result.emplace_back(br.y - tl.y);
			result.emplace_back((uint32_t)obs_sceneitem_visible(item));
			return true;
		},
		&rval);
}

void OBS_content::SetSnapGuides(void *, int64_t, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	auto it = displays.find(args[0].value_str);
	if (it != displays.end())
		it->second->SetSnapGuides(args[1].value_union.fp32, args[2].value_union.fp32);
	rval.emplace_back((uint64_t)ErrorCode::Ok);
}

void OBS_content::OBS_content_setDrawGuideLines(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}
	it->second->SetDrawGuideLines((bool)args[1].value_union.i32);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_setDrawRotationHandle(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}
	it->second->SetDrawRotationHandle((bool)args[1].value_union.ui32);
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_createIOSurface(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	std::scoped_lock lock(displaysMutex);
	if (RejectDisplayCallDuringShutdown(rval))
		return;
#ifdef __APPLE__
	// Find Display
	auto it = displays.find(args[0].value_str);
	if (it == displays.end()) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("Display key is not valid!"));
		return;
	}
	if (it->second->m_display == nullptr) {
		return;
	}

	uint32_t surfaceID = obs_display_create_iosurface(it->second->m_display, it->second->GetSize().first, it->second->GetSize().second);

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((uint32_t)surfaceID));
#elif WIN32
	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
#endif
	AUTO_DEBUG;
}

void OBS_content::OBS_content_takeScreenshot(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	if (args.size() < 4 || args[0].value_bin.empty() || (args[0].value_bin.size() % sizeof(uint64_t)) != 0) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("takeScreenshot expects (canvasIds, directory, filenameFormat, noSpace)."));
		return;
	}

	std::vector<uint64_t> canvasIds(args[0].value_bin.size() / sizeof(uint64_t));
	memcpy(canvasIds.data(), args[0].value_bin.data(), args[0].value_bin.size());

	const std::string directory = args[1].value_str;
	const std::string format = args[2].value_str;
	const bool noSpace = args[3].value_union.ui32 != 0;

	std::vector<uint64_t> jobIds;
	std::string error;
	if (!ScreenshotManager::GetInstance().Submit(canvasIds, directory, format, noSpace, jobIds, error)) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value(error));
		return;
	}

	std::vector<char> jobIdBytes(jobIds.size() * sizeof(uint64_t));
	memcpy(jobIdBytes.data(), jobIds.data(), jobIdBytes.size());

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value(jobIdBytes));
	AUTO_DEBUG;
}

void OBS_content::OBS_content_getScreenshotResult(void *data, const int64_t id, const std::vector<ipc::value> &args, std::vector<ipc::value> &rval)
{
	if (args.size() < 1) {
		rval.push_back(ipc::value((uint64_t)ErrorCode::Error));
		rval.push_back(ipc::value("getScreenshotResult expects (jobId)."));
		return;
	}

	ScreenshotManager::Result result = ScreenshotManager::GetInstance().Query(args[0].value_union.ui64);

	rval.push_back(ipc::value((uint64_t)ErrorCode::Ok));
	rval.push_back(ipc::value((uint32_t)result.state));
	rval.push_back(ipc::value(result.path));
	rval.push_back(ipc::value((uint32_t)result.width));
	rval.push_back(ipc::value((uint32_t)result.height));
	rval.push_back(ipc::value(result.error));
	AUTO_DEBUG;
}
