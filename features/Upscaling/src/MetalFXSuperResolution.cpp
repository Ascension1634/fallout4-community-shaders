#include "MetalFXSuperResolution.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <variant>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.upscaling.metalfx");

		// Render scale per quality mode: 0 Native AA, 1 Quality, 2 Balanced, 3 Performance,
		// 4 Ultra Performance. DXMT builds its scalers for content scales of 1x to 3x.
		[[nodiscard]] float RenderScale(std::uint32_t a_qualityMode) noexcept
		{
			switch (a_qualityMode) {
			case 0:
				return 1.0f;
			case 1:
				return 1.5f;
			case 2:
				return 1.7f;
			case 3:
				return 2.0f;
			default:
				return 3.0f;
			}
		}

		// Optional per-session tuning from the process environment (BCD: env.<NAME> in the game's
		// settings), so the motion vector and jitter conventions can be checked without a rebuild.
		[[nodiscard]] std::optional<float> EnvFloat(const char* a_name) noexcept
		{
			char value[64]{};
			const DWORD length = GetEnvironmentVariableA(a_name, value, sizeof(value));
			if (length == 0 || length >= sizeof(value)) {
				return std::nullopt;
			}
			char* end = nullptr;
			const float parsed = std::strtof(value, &end);
			if (end == value || !std::isfinite(parsed)) {
				return std::nullopt;
			}
			return parsed;
		}

		[[nodiscard]] ID3D11Resource* ResourceOf(const render::temporal::GpuView& a_view) noexcept
		{
			const auto* view = std::get_if<render::temporal::D3D11GpuView>(&a_view);
			return view ? view->resource : nullptr;
		}

		[[nodiscard]] winrt::com_ptr<IMTLD3D11ContextExt> QueryExtension(ID3D11Device* a_device) noexcept
		{
			winrt::com_ptr<IMTLD3D11ContextExt> extension;
			if (!a_device) {
				return extension;
			}
			winrt::com_ptr<ID3D11DeviceContext> context;
			a_device->GetImmediateContext(context.put());
			if (context) {
				context->QueryInterface(__uuidof(IMTLD3D11ContextExt), extension.put_void());
			}
			return extension;
		}
	}

	const char* MetalFXSuperResolution::Name() const noexcept
	{
		return "MetalFX Temporal Super Resolution (DXMT)";
	}

	bool MetalFXSuperResolution::IsAvailable(ID3D11Device* a_device) noexcept
	{
		return static_cast<bool>(QueryExtension(a_device));
	}

	MetalFXSuperResolution::Tuning MetalFXSuperResolution::ReadTuning()
	{
		Tuning tuning;
		if (const auto v = EnvFloat("CS_METALFX_MV_SCALE_X"))
			tuning.motionScaleX = *v;
		if (const auto v = EnvFloat("CS_METALFX_MV_SCALE_Y"))
			tuning.motionScaleY = *v;
		if (const auto v = EnvFloat("CS_METALFX_JITTER_SIGN"))
			tuning.jitterSign = *v;
		if (const auto v = EnvFloat("CS_METALFX_DEPTH_REVERSED"))
			tuning.depthReversed = *v != 0.0f;
		if (const auto v = EnvFloat("CS_METALFX_AUTO_EXPOSURE"))
			tuning.autoExposure = *v != 0.0f;
		return tuning;
	}

	render::temporal::ProviderResult MetalFXSuperResolution::Initialize(
		const render::temporal::SuperResolutionInitContext& a_context)
	{
		const auto* device11 = std::get_if<ID3D11Device*>(&a_context.device);
		if (!device11 || !*device11) {
			return render::temporal::ProviderResult::Fail(
				"MetalFX needs the game's D3D11 device.",
				render::temporal::FailureDomain::kSuperResolution);
		}
		_extension = QueryExtension(*device11);
		if (!_extension) {
			return render::temporal::ProviderResult::Fail(
				"MetalFX is unavailable: the D3D11 runtime is not DXMT (no IMTLD3D11ContextExt).",
				render::temporal::FailureDomain::kSuperResolution);
		}
		_tuning = ReadTuning();
		_recorded = 0;
		_loggedFirst = false;
		L->info(
			"MetalFX temporal super resolution ready through DXMT (motion scale x{} y{}, jitter sign {}, depth {}, "
			"auto exposure {})",
			_tuning.motionScaleX, _tuning.motionScaleY, _tuning.jitterSign,
			_tuning.depthReversed ? "reversed" : "forward", _tuning.autoExposure);
		return render::temporal::ProviderResult::Ok();
	}

	render::temporal::SuperResolutionSizeResult MetalFXSuperResolution::QueryRenderSize(
		const render::temporal::SuperResolutionSizeRequest& a_request)
	{
		if (!a_request.outputWidth || !a_request.outputHeight) {
			return { .result = render::temporal::ProviderResult::Fail(
						 "MetalFX was asked for a render size without an output size.",
						 render::temporal::FailureDomain::kSuperResolution) };
		}
		const float scale = RenderScale(a_request.qualityMode);
		const auto scaled = [scale](std::uint32_t a_output) {
			return std::max<std::uint32_t>(1u,
				static_cast<std::uint32_t>(std::lround(static_cast<double>(a_output) / scale)));
		};
		return { .result = render::temporal::ProviderResult::Ok(),
			.renderWidth = scaled(a_request.outputWidth),
			.renderHeight = scaled(a_request.outputHeight) };
	}

	render::temporal::ProviderResult MetalFXSuperResolution::Record(
		const render::temporal::SuperResolutionRequest& a_request)
	{
		if (!_extension) {
			return render::temporal::ProviderResult::Fail(
				"MetalFX was not initialized.", render::temporal::FailureDomain::kSuperResolution);
		}
		ID3D11Resource* const color = ResourceOf(a_request.colorInput);
		ID3D11Resource* const output = ResourceOf(a_request.privateOutput);
		ID3D11Resource* const depth = ResourceOf(a_request.depth);
		ID3D11Resource* const motion = ResourceOf(a_request.motionVectors);
		if (!color || !output || !depth || !motion || !a_request.renderWidth || !a_request.renderHeight) {
			return {
				.code = render::temporal::ProviderResultCode::kSkipped,
				.message = "MetalFX input or output textures are missing this frame."
			};
		}

		const MTL_TEMPORAL_UPSCALE_D3D11_DESC desc{
			.InputContentWidth = a_request.renderWidth,
			.InputContentHeight = a_request.renderHeight,
			.AutoExposure = _tuning.autoExposure ? TRUE : FALSE,
			.InReset = a_request.resetHistory ? TRUE : FALSE,
			.DepthReversed = _tuning.depthReversed ? TRUE : FALSE,
			// The motion vectors cover the render region of a texture the size of the output.
			.MotionVectorInDisplayRes = FALSE,
			.Color = color,
			.Depth = depth,
			.MotionVector = motion,
			.Output = output,
			// The engine's motion vectors are in UV units; MetalFX wants render pixels.
			.MotionVectorScaleX = _tuning.motionScaleX * static_cast<float>(a_request.renderWidth),
			.MotionVectorScaleY = _tuning.motionScaleY * static_cast<float>(a_request.renderHeight),
			.PreExposure = 1.0f,
			.ExposureTexture = nullptr,
			.JitterOffsetX = _tuning.jitterSign * a_request.jitterX,
			.JitterOffsetY = _tuning.jitterSign * a_request.jitterY
		};
		_extension->TemporalUpscale(&desc);
		++_recorded;

		if (!_loggedFirst) {
			_loggedFirst = true;
			L->info("MetalFX first frame: render {}x{} -> output {}x{}, jitter ({:.3f}, {:.3f}), motion scale ({}, {})",
				a_request.renderWidth, a_request.renderHeight, a_request.outputWidth, a_request.outputHeight,
				desc.JitterOffsetX, desc.JitterOffsetY, desc.MotionVectorScaleX, desc.MotionVectorScaleY);
		} else if (_recorded % 3600 == 0) {
			L->info("MetalFX frames recorded: {}", _recorded);
		}

		render::temporal::ProviderResult result = render::temporal::ProviderResult::Ok();
		result.workState = render::temporal::ProviderWorkState::kSubmitted;
		result.outputFence = kInOrderD3D11OutputFence;
		result.publicationOutputReady = false;
		return result;
	}

	render::temporal::ProviderResult MetalFXSuperResolution::DestroyAfterDrain() noexcept
	{
		_extension = nullptr;
		return render::temporal::ProviderResult::Ok();
	}
}
