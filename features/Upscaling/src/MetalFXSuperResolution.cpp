#include "MetalFXSuperResolution.h"

#include <algorithm>
#include <atomic>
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

		std::atomic<bool> g_acceptsReactiveMask{ false };

		[[nodiscard]] bool FeatureSupported(IMTLD3D11ContextExt* a_extension, MTL_FEATURE a_feature) noexcept
		{
			winrt::com_ptr<IMTLD3D11ContextExt1> extension1;
			if (!a_extension ||
				FAILED(a_extension->QueryInterface(__uuidof(IMTLD3D11ContextExt1), extension1.put_void())) ||
				!extension1) {
				return false;
			}
			BOOL supported = FALSE;
			return SUCCEEDED(extension1->CheckFeatureSupport(a_feature, &supported, sizeof(supported))) &&
			       supported != FALSE;
		}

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
		const auto extension = QueryExtension(a_device);
		return extension && FeatureSupported(extension.get(), MTL_FEATURE_METALFX_TEMPORAL_SCALER);
	}

	bool MetalFXSuperResolution::AcceptsReactiveMask() noexcept
	{
		return g_acceptsReactiveMask.load(std::memory_order_acquire);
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
		_extension2 = nullptr;
		g_acceptsReactiveMask.store(false, std::memory_order_release);
		if (!_extension) {
			return render::temporal::ProviderResult::Fail(
				"MetalFX is unavailable: the D3D11 runtime is not DXMT (no IMTLD3D11ContextExt).",
				render::temporal::FailureDomain::kSuperResolution);
		}
		// As DXMT's own NGX layer does: the Metal device must have a temporal scaler.
		if (!FeatureSupported(_extension.get(), MTL_FEATURE_METALFX_TEMPORAL_SCALER)) {
			_extension = nullptr;
			return render::temporal::ProviderResult::Fail(
				"MetalFX is unavailable: DXMT reports no MetalFX temporal scaler on this GPU.",
				render::temporal::FailureDomain::kSuperResolution);
		}
		if (FeatureSupported(_extension.get(), MTL_FEATURE_METALFX_TEMPORAL_REACTIVE_MASK)) {
			_extension->QueryInterface(__uuidof(IMTLD3D11ContextExt2), _extension2.put_void());
		}
		g_acceptsReactiveMask.store(static_cast<bool>(_extension2), std::memory_order_release);
		_tuning = ReadTuning();
		_recorded = 0;
		_loggedFirst = false;
		L->info(
			"MetalFX temporal super resolution ready through DXMT (motion scale x{} y{}, jitter sign {}, depth {}, "
			"auto exposure {}, reactive mask {})",
			_tuning.motionScaleX, _tuning.motionScaleY, _tuning.jitterSign,
			_tuning.depthReversed ? "reversed" : "forward",
			_tuning.autoExposure ? (*_tuning.autoExposure ? "forced on" : "forced off") : "from the renderer",
			_extension2 ? "yes" : "not offered by this DXMT");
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

		ID3D11Resource* const reactive = _extension2 ? ResourceOf(a_request.reactiveMask) : nullptr;
		// The renderer states how its color is exposed: automatic means MetalFX measures each frame;
		// explicit means a known exposure, which DXMT can only take as a texture, so it is folded
		// into pre-exposure (MetalFX divides the input by it) and auto exposure stays off.
		const auto& contract = a_request.color;
		const bool autoExposure = _tuning.autoExposure.value_or(
			contract.exposure != render::temporal::ExposureMode::kExplicit);
		float preExposure = contract.preExposure > 0.0f ? contract.preExposure : 1.0f;
		if (!autoExposure && contract.exposure == render::temporal::ExposureMode::kExplicit &&
			contract.exposureValue > 0.0f) {
			preExposure /= contract.exposureValue;
		}
		const MTL_TEMPORAL_UPSCALE_D3D11_DESC desc{
			.InputContentWidth = a_request.renderWidth,
			.InputContentHeight = a_request.renderHeight,
			.AutoExposure = autoExposure ? TRUE : FALSE,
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
			.PreExposure = preExposure,
			.ExposureTexture = nullptr,
			.JitterOffsetX = _tuning.jitterSign * a_request.jitterX,
			.JitterOffsetY = _tuning.jitterSign * a_request.jitterY
		};
		if (reactive) {
			const MTL_TEMPORAL_UPSCALE_D3D11_DESC1 desc1{ .Base = desc, .ReactiveMask = reactive };
			_extension2->TemporalUpscale1(&desc1);
		} else {
			_extension->TemporalUpscale(&desc);
		}
		++_recorded;

		if (!_loggedFirst) {
			_loggedFirst = true;
			L->info("MetalFX first frame: render {}x{} -> output {}x{}, jitter ({:.3f}, {:.3f}), motion scale ({}, {}), "
					"reactive mask {}",
				a_request.renderWidth, a_request.renderHeight, a_request.outputWidth, a_request.outputHeight,
				desc.JitterOffsetX, desc.JitterOffsetY, desc.MotionVectorScaleX, desc.MotionVectorScaleY,
				reactive ? "on" : "off");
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
		_extension2 = nullptr;
		_extension = nullptr;
		g_acceptsReactiveMask.store(false, std::memory_order_release);
		return render::temporal::ProviderResult::Ok();
	}
}
