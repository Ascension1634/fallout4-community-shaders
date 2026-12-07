#pragma once

#include "Render/TemporalProvider.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <optional>

// Apple MetalFX temporal super resolution through DXMT's Direct3D 11 extension.
//
// DXMT (the Direct3D 11 on Metal runtime that BCD and other Wine builds for Apple hardware use)
// exposes the MetalFX temporal scaler on its immediate context as IMTLD3D11ContextExt. The call is
// recorded in order on the D3D11 context like any other command, so this provider needs no D3D12
// device, shared textures or fences: it reads the D3D11 request the renderer builds for every
// upscaler and returns its output already ordered before the publication copy.

// The interface and parameter block as DXMT declares them (src/d3d11/d3d11_interfaces.hpp).
struct MTL_TEMPORAL_UPSCALE_D3D11_DESC
{
	UINT InputContentWidth;   // 0 means the full input width
	UINT InputContentHeight;  // 0 means the full input height
	BOOL AutoExposure;
	BOOL InReset;
	BOOL DepthReversed;
	BOOL MotionVectorInDisplayRes;
	ID3D11Resource* Color;
	ID3D11Resource* Depth;
	ID3D11Resource* MotionVector;
	ID3D11Resource* Output;
	FLOAT MotionVectorScaleX;
	FLOAT MotionVectorScaleY;
	FLOAT PreExposure;
	ID3D11Resource* ExposureTexture;
	FLOAT JitterOffsetX;
	FLOAT JitterOffsetY;
};

MIDL_INTERFACE("43ace3ce-1956-448b-a4eb-aee68bdeb283")
IMTLD3D11ContextExt : public IUnknown
{
	virtual void STDMETHODCALLTYPE TemporalUpscale(const MTL_TEMPORAL_UPSCALE_D3D11_DESC* pDesc) = 0;
	virtual void STDMETHODCALLTYPE BeginUAVOverlap() = 0;
	virtual void STDMETHODCALLTYPE EndUAVOverlap() = 0;
};

enum MTL_FEATURE
{
	MTL_FEATURE_METALFX_TEMPORAL_SCALER = 0,
	// DXMT with IMTLD3D11ContextExt2: the temporal scaler takes a reactive mask (BCD extension).
	MTL_FEATURE_METALFX_TEMPORAL_REACTIVE_MASK = 1,
};

MIDL_INTERFACE("19a8e35a-38be-418f-94e3-9f7323936870")
IMTLD3D11ContextExt1 : public IMTLD3D11ContextExt
{
	virtual HRESULT STDMETHODCALLTYPE CheckFeatureSupport(
		MTL_FEATURE Feature, void* pFeatureSupportData, UINT FeatureSupportDataSize) = 0;
};

// The temporal parameters plus MetalFX's reactive mask: R8 values in [0, 1], 1 meaning "ignore the
// history for this pixel" (alpha-blended effects whose motion vectors are wrong).
struct MTL_TEMPORAL_UPSCALE_D3D11_DESC1
{
	MTL_TEMPORAL_UPSCALE_D3D11_DESC Base;
	ID3D11Resource* ReactiveMask;  // may be null
};

MIDL_INTERFACE("d0dc36ac-9336-40ba-8b82-68d4d9d53744")
IMTLD3D11ContextExt2 : public IMTLD3D11ContextExt1
{
	virtual void STDMETHODCALLTYPE TemporalUpscale1(const MTL_TEMPORAL_UPSCALE_D3D11_DESC1* pDesc) = 0;
};

namespace cs::features
{
	// outputFence value meaning "recorded in order on the D3D11 immediate context": nothing to wait for.
	inline constexpr std::uint64_t kInOrderD3D11OutputFence = ~0ull;

	class MetalFXSuperResolution final :
		public render::temporal::ISuperResolutionProvider
	{
	public:
		[[nodiscard]] const char* Name() const noexcept override;
		[[nodiscard]] render::temporal::ProviderResult Initialize(
			const render::temporal::SuperResolutionInitContext& a_context) override;
		[[nodiscard]] render::temporal::SuperResolutionSizeResult QueryRenderSize(
			const render::temporal::SuperResolutionSizeRequest& a_request) override;
		[[nodiscard]] render::temporal::ProviderResult Record(
			const render::temporal::SuperResolutionRequest& a_request) override;
		[[nodiscard]] render::temporal::ProviderResult DestroyAfterDrain() noexcept override;

		// True when the D3D11 device's immediate context offers DXMT's MetalFX extension.
		[[nodiscard]] static bool IsAvailable(ID3D11Device* a_device) noexcept;

		// True while an initialized MetalFX session can take a reactive mask; the renderer only
		// builds the mask (a scene copy and a compute pass) when it will be used.
		[[nodiscard]] static bool AcceptsReactiveMask() noexcept;

	private:
		struct Tuning
		{
			float motionScaleX = 1.0f;  // multiplies the render width
			float motionScaleY = 1.0f;  // multiplies the render height
			float jitterSign = -1.0f;   // Streamline/NGX convention: the negated projection jitter
			bool depthReversed = false;
			std::optional<bool> autoExposure;  // unset: follow the request's color exposure contract
		};
		[[nodiscard]] static Tuning ReadTuning();

		winrt::com_ptr<IMTLD3D11ContextExt> _extension;
		winrt::com_ptr<IMTLD3D11ContextExt2> _extension2;  // reactive mask; null on DXMT without it
		Tuning _tuning;
		std::uint64_t _recorded = 0;
		bool _loggedFirst = false;
	};
}
