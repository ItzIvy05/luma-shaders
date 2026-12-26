#include "ENBEffectPrePass.h"

#include "../EffectManager.h"
#include "../TextureManager.h"
#include "Deferred.h"
#include "Features/SkySync.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

namespace
{
	bool CreateColorTexture(const D3D11_TEXTURE2D_DESC& a_desc, DXGI_FORMAT a_viewFormat, const char* a_name, TextureManager::Texture& a_texture)
	{
		auto device = globals::d3d::device;
		if (FAILED(device->CreateTexture2D(&a_desc, nullptr, a_texture.texture.put())))
			return false;

		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = a_viewFormat;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		if (FAILED(device->CreateRenderTargetView(a_texture.texture.get(), &rtvDesc, a_texture.rtv.put())))
			return false;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = a_viewFormat;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		if (FAILED(device->CreateShaderResourceView(a_texture.texture.get(), &srvDesc, a_texture.srv.put())))
			return false;

		Util::SetResourceName(a_texture.texture.get(), "%s", a_name);
		Util::SetResourceName(a_texture.rtv.get(), "%s RTV", a_name);
		Util::SetResourceName(a_texture.srv.get(), "%s SRV", a_name);
		return true;
	}
}

void ENBEffectPrePass::Execute()
{
	if (renderResolution) {
		if (!RenderGBufferTexture() || !RenderDepthTexture())
			return;

		auto [executed, inOutput, inTemp] = ExecuteTechniqueSequence(GetSelectedTechnique(), renderColor.srv.get(), renderTemp, renderTemp2);
		if (executed && (inOutput || inTemp))
			renderResult = inOutput ? &renderTemp : &renderTemp2;
		return;
	}

	auto& textureManager = TextureManager::GetSingleton();

	auto& textureMain = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (!textureMain.texture || !textureMain.SRV)
		return;

	auto* textureHDRTemp = textureManager.GetCommonTexture("TextureHDRTemp");
	auto* textureHDRTemp2 = textureManager.GetCommonTexture("TextureHDRTemp2");
	if (!textureHDRTemp || !textureHDRTemp2)
		return;

	if (!RenderGBufferTexture())
		return;

	auto [executed, inOutput, inTemp] = ExecuteTechniqueSequence(GetSelectedTechnique(), REX::W32::AsReal(textureMain.SRV), *textureHDRTemp, *textureHDRTemp2);
	if (executed && (inOutput || inTemp))
		EffectManager::GetSingleton().CopyToMain(inOutput ? *textureHDRTemp : *textureHDRTemp2);
}

void ENBEffectPrePass::UpdateEffectVariables()
{
	if (renderResolution) {
		SetShaderResourceVariable("TextureOriginal", renderColor.srv.get());
		SetShaderResourceVariable("TextureNormal", renderGBuffer.srv.get());
		SetShaderResourceVariable("TextureMask", renderGBuffer.srv.get());
		if (renderDepth.srv)
			SetShaderResourceVariable("TextureDepth", renderDepth.srv.get());
	} else {
		SetShaderResourceVariable("TextureOriginal", REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].SRV));
		SetShaderResourceVariable("TextureNormal", textureGBuffer.srv.get());
		SetShaderResourceVariable("TextureMask", textureGBuffer.srv.get());
	}

	float4 sunDirection{ 0.0f, 0.0f, 1.0f, 0.0f };
	float4 sunColor{};
	auto sky = globals::game::sky;
	if (sky && sky->sun && sky->sun->light) {
		const float visibility = Util::GetSunVisibility(sky->sun);
		const auto direction = globals::features::skySync.GetCelestialDirection(sky, SkySync::Caster::Sun);
		const auto view = globals::game::GetWorldFrameBuffer().GetCameraView().Transpose();
		const auto viewDirection = DirectX::SimpleMath::Vector4::Transform(DirectX::SimpleMath::Vector4(direction.x, direction.y, direction.z, 0.0f), view);
		sunDirection = { viewDirection.x, viewDirection.y, viewDirection.z, visibility };
		const auto& diffuse = sky->sun->light->GetLightRuntimeData().diffuse;
		sunColor = { diffuse.red, diffuse.green, diffuse.blue, visibility };
	}
	SetVectorVariable("SunDirection", &sunDirection, sizeof(sunDirection));
	SetVectorVariable("SunColor", &sunColor, sizeof(sunColor));
}

void ENBEffectPrePass::CreateEffectTextures()
{
	auto wantsVariable = [&](const char* a_name) {
		auto* variable = GetCachedVariable(a_name);
		return variable && variable->IsValid();
	};
	textureGBuffer = {};
	if (wantsVariable("TextureNormal") || wantsVariable("TextureMask"))
		textureGBuffer = CreateTexture(globals::game::graphicsState->screenWidth, globals::game::graphicsState->screenHeight, DXGI_FORMAT_R8G8B8A8_UNORM, "ENBEffectPrePass::TextureGBuffer");
	wantsDepth = wantsVariable("TextureDepth");
	renderWidth = 0;
}

bool ENBEffectPrePass::CreateRenderResolutionTextures(const D3D11_TEXTURE2D_DESC& a_mainDesc, DXGI_FORMAT a_viewFormat, uint32_t a_width, uint32_t a_height)
{
	if (renderColorUAV && renderWidth == a_width && renderHeight == a_height && renderFormat == a_mainDesc.Format)
		return true;

	renderWidth = 0;
	renderColor = {};
	renderColorUAV = nullptr;
	renderTemp = {};
	renderTemp2 = {};
	renderGBuffer = {};
	renderDepth = {};

	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = a_width;
	desc.Height = a_height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = a_mainDesc.Format;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	if (!CreateColorTexture(desc, a_viewFormat, "ENBEffectPrePass::RenderColor", renderColor))
		return false;

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = a_viewFormat;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	if (FAILED(globals::d3d::device->CreateUnorderedAccessView(renderColor.texture.get(), &uavDesc, renderColorUAV.put())))
		return false;
	Util::SetResourceName(renderColorUAV.get(), "ENBEffectPrePass::RenderColor UAV");

	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	if (!CreateColorTexture(desc, a_viewFormat, "ENBEffectPrePass::RenderTemp", renderTemp) || !CreateColorTexture(desc, a_viewFormat, "ENBEffectPrePass::RenderTemp2", renderTemp2)) {
		renderColorUAV = nullptr;
		return false;
	}

	if (textureGBuffer.rtv)
		renderGBuffer = CreateTexture(a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "ENBEffectPrePass::RenderGBuffer");
	if (wantsDepth)
		renderDepth = CreateTexture(a_width, a_height, DXGI_FORMAT_R32_FLOAT, "ENBEffectPrePass::RenderDepth");

	renderWidth = a_width;
	renderHeight = a_height;
	renderFormat = a_mainDesc.Format;
	return true;
}

bool ENBEffectPrePass::BeginRenderResolution(uint32_t a_width, uint32_t a_height)
{
	auto& textureMain = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (!textureMain.texture || !textureMain.SRV || a_width == 0 || a_height == 0)
		return false;

	D3D11_TEXTURE2D_DESC mainDesc{};
	REX::W32::AsReal(textureMain.texture)->GetDesc(&mainDesc);
	if (a_width > mainDesc.Width || a_height > mainDesc.Height)
		return false;

	D3D11_SHADER_RESOURCE_VIEW_DESC mainSRVDesc{};
	REX::W32::AsReal(textureMain.SRV)->GetDesc(&mainSRVDesc);
	if (!CreateRenderResolutionTextures(mainDesc, mainSRVDesc.Format, a_width, a_height))
		return false;

	auto& effectManager = EffectManager::GetSingleton();
	if (!effectManager.colorCorrectionInverseComputeShader)
		return false;
	if (!effectManager.ApplyColorCorrection(renderColorUAV.get(), REX::W32::AsReal(textureMain.SRV))) {
		D3D11_BOX box{ 0, 0, 0, a_width, a_height, 1 };
		globals::d3d::context->CopySubresourceRegion(renderColor.texture.get(), 0, 0, 0, 0, REX::W32::AsReal(textureMain.texture), 0, &box);
		if (!effectManager.ApplyColorCorrection(renderColorUAV.get()))
			return false;
	}

	renderResult = &renderColor;
	renderResolution = true;
	return true;
}

void ENBEffectPrePass::FinishRenderResolution()
{
	if (!renderResolution)
		return;
	renderResolution = false;

	auto& textureMain = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (renderResult && renderResult->texture && textureMain.texture) {
		auto context = globals::d3d::context;
		if (renderResult != &renderColor)
			context->CopyResource(renderColor.texture.get(), renderResult->texture.get());
		if (EffectManager::GetSingleton().ApplyColorCorrection(renderColorUAV.get(), nullptr, true)) {
			D3D11_BOX box{ 0, 0, 0, renderWidth, renderHeight, 1 };
			context->CopySubresourceRegion(REX::W32::AsReal(textureMain.texture), 0, 0, 0, 0, renderColor.texture.get(), 0, &box);
		}
	}
	renderResult = nullptr;
}

bool ENBEffectPrePass::RenderGBufferTexture()
{
	auto& target = renderResolution ? renderGBuffer : textureGBuffer;
	if (!target.rtv)
		return true;

	if (!gbufferPS && !gbufferPSFailed) {
		gbufferPS = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Effects11\\PrepassGBufferPS.hlsl", {}, "ps_5_0"));
		if (!gbufferPS) {
			logger::error("[EFFECTS11] Failed to compile PrepassGBufferPS.hlsl; enbeffectprepass.fx is skipped");
			gbufferPSFailed = true;
		}
	}
	if (!gbufferPS)
		return false;

	auto& renderTargets = globals::game::renderer->GetRuntimeData().renderTargets;
	ID3D11ShaderResourceView* srvs[] = { REX::W32::AsReal(renderTargets[NORMALROUGHNESS].SRV), REX::W32::AsReal(renderTargets[MASKS].SRV) };
	if (!srvs[0] || !srvs[1])
		return false;

	if (!gbufferCB)
		gbufferCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<GBufferCB>(), "ENBEffectPrePass::GBufferCB");

	gbufferCB->Update(GBufferCB{ .ResolutionScale = renderResolution ? float2{ 1.0f, 1.0f } : globals::features::upscaling.resolutionScale });
	ID3D11Buffer* constantBuffer = gbufferCB->CB();

	auto context = globals::d3d::context;
	auto& effectManager = EffectManager::GetSingleton();

	D3D11_VIEWPORT viewport{};
	viewport.Width = static_cast<float>(renderResolution ? renderWidth : globals::game::graphicsState->screenWidth);
	viewport.Height = static_cast<float>(renderResolution ? renderHeight : globals::game::graphicsState->screenHeight);
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);

	ID3D11RenderTargetView* rtv = target.rtv.get();
	context->OMSetRenderTargets(1, &rtv, nullptr);
	context->OMSetDepthStencilState(nullptr, 0);
	context->RSSetState(effectManager.rasterizerState.get());
	context->OMSetBlendState(effectManager.blendState.get(), nullptr, 0xFFFFFFFF);
	context->VSSetShader(effectManager.copyVertexShader.get(), nullptr, 0);
	context->PSSetShader(gbufferPS, nullptr, 0);
	context->PSSetShaderResources(0, 2, srvs);
	context->PSSetConstantBuffers(0, 1, &constantBuffer);
	context->Draw(4, 0);

	ID3D11ShaderResourceView* nullSRVs[2]{};
	context->PSSetShaderResources(0, 2, nullSRVs);
	ID3D11RenderTargetView* nullRTV = nullptr;
	context->OMSetRenderTargets(1, &nullRTV, nullptr);
	return true;
}

bool ENBEffectPrePass::RenderDepthTexture()
{
	if (!renderDepth.rtv)
		return true;

	if (!depthCropPS && !depthCropPSFailed) {
		depthCropPS = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Effects11\\PrepassDepthCropPS.hlsl", {}, "ps_5_0"));
		if (!depthCropPS) {
			logger::error("[EFFECTS11] Failed to compile PrepassDepthCropPS.hlsl; enbeffectprepass.fx is skipped before upscaling");
			depthCropPSFailed = true;
		}
	}
	if (!depthCropPS)
		return false;

	ID3D11ShaderResourceView* depthSRV = REX::W32::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
	if (!depthSRV)
		return false;

	auto context = globals::d3d::context;
	auto& effectManager = EffectManager::GetSingleton();

	D3D11_VIEWPORT viewport{};
	viewport.Width = static_cast<float>(renderWidth);
	viewport.Height = static_cast<float>(renderHeight);
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);

	ID3D11RenderTargetView* rtv = renderDepth.rtv.get();
	context->OMSetRenderTargets(1, &rtv, nullptr);
	context->OMSetDepthStencilState(nullptr, 0);
	context->RSSetState(effectManager.rasterizerState.get());
	context->OMSetBlendState(effectManager.blendState.get(), nullptr, 0xFFFFFFFF);
	context->VSSetShader(effectManager.copyVertexShader.get(), nullptr, 0);
	context->PSSetShader(depthCropPS, nullptr, 0);
	context->PSSetShaderResources(0, 1, &depthSRV);
	context->Draw(4, 0);

	ID3D11ShaderResourceView* nullSRV = nullptr;
	context->PSSetShaderResources(0, 1, &nullSRV);
	ID3D11RenderTargetView* nullRTV = nullptr;
	context->OMSetRenderTargets(1, &nullRTV, nullptr);
	return true;
}

void ENBEffectPrePass::ClearShaderCache()
{
	if (gbufferPS) {
		gbufferPS->Release();
		gbufferPS = nullptr;
	}
	gbufferPSFailed = false;
	if (depthCropPS) {
		depthCropPS->Release();
		depthCropPS = nullptr;
	}
	depthCropPSFailed = false;
}
