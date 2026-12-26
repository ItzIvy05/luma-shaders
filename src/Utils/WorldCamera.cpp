#include "WorldCamera.h"

#include "Globals.h"

namespace Util
{
	namespace
	{
		RE::BSGraphics::CameraStateData* FindWorldCameraEntry()
		{
			auto* graphicsState = globals::game::graphicsState;
			if (!RE::Main::WorldRootNode() || !graphicsState)
				return nullptr;
			const auto* camera = RE::Main::WorldRootCamera();
			if (!camera)
				return nullptr;

			auto* entry = graphicsState->FindCameraDataCache(camera, true);
			return entry ? entry : graphicsState->FindCameraDataCache(camera, false);
		}
	}

	bool GetWorldCameraData(WorldCameraData& a_out)
	{
		auto* entry = FindWorldCameraEntry();
		const auto* view = entry ? entry->GetViewData() : nullptr;
		const auto* posAdjust = entry ? entry->GetPosAdjust() : nullptr;
		if (!view || !posAdjust)
			return false;

		a_out.posAdjust = *posAdjust;
		a_out.viewProj = view->viewProjMat.Transpose();
		return true;
	}

	WorldCameraTransforms GetWorldCameraTransforms()
	{
		WorldCameraTransforms out;
		auto* entry = FindWorldCameraEntry();
		const auto* view = entry ? entry->GetViewData() : nullptr;
		const auto* posAdjust = entry ? entry->GetPosAdjust() : nullptr;
		if (view && posAdjust) {
			// The table is row-vector: viewProj = view * proj, so proj = view^-1 * viewProj.
			out.viewInverse = view->viewMat.Invert();
			out.projectionUnjittered = out.viewInverse * view->viewProjMatrixUnjittered;
			out.posAdjust = *posAdjust;
			return out;
		}

		const auto& frameBuffer = globals::game::GetWorldFrameBuffer();
		out.viewInverse = frameBuffer.GetCameraViewInverse().Transpose();
		out.projectionUnjittered = frameBuffer.GetCameraProjUnjittered().Transpose();
		const auto& eye = frameBuffer.GetCameraPosAdjust();
		out.posAdjust = { eye.x, eye.y, eye.z };
		return out;
	}
}
