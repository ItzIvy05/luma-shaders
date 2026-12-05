#pragma once

namespace Util
{
	// world camera entry of BSGraphics::State::cameraDataCacheA, as SetCameraData uploads it to PerFrame
	struct WorldCameraData
	{
		RE::NiPoint3 posAdjust;
		DirectX::SimpleMath::Matrix viewProj;  // transposed like PerFrame CameraViewProj
	};

	// jittered entry first, else unjittered, false without a world camera or entry
	bool GetWorldCameraData(WorldCameraData& a_out);
}
