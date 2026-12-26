#include "ShadowLightRoomListFix.h"

void ShadowLightRoomListFix::Install()
{
	stl::detour_thunk<EnableLight>(REL::RelocationID(99708, 106342));
}

void ShadowLightRoomListFix::EnableLight::thunk(RE::ShadowSceneNode* shadowSceneNode, RE::BSLight* light)
{
	if (!light->IsShadowLight()) {
		func(shadowSceneNode, light);
		return;
	}

	auto& rooms = static_cast<RE::BSShadowLight*>(light)->GetRuntimeData().sceneAccumArray;
	auto previousRooms = std::move(rooms);
	func(shadowSceneNode, light);

	// A hidden or faded light adds nothing and must keep its list: an empty one makes the light draw the whole scene.
	if (rooms.empty())
		rooms = std::move(previousRooms);
}
