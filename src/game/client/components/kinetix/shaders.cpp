#include "shaders.h"

#include <base/color.h>
#include <base/time.h>

#include <engine/client.h>
#include <engine/shared/config.h>

#include <game/client/gameclient.h>

#include <algorithm>
#include <cmath>
#include <iterator>

namespace
{
	// Post-processing branches in shader/screen.frag. A draw without textures
	// uses the separate procedural program instead.
	enum EPass
	{
		COPY,
		HIGHLIGHTS,
		GAUSSIAN,
		BLOOM,
		MOTION,
		MENU_BLUR,
		PEAKS_COMPOSITE,
	};

	// Saved mode indices, in the same order as the ClickGUI dropdown.
	enum EBackground
	{
		LIQUID,
		FLUID,
		AURORA,
		CONTOURS,
		PAPER_CUT,
		SILK,
		NEBULA,
		PEAKS,
	};

	IGraphics::SScreenEffectParams Pass(EPass Mode, float Value = 0.0f, vec2 Step = {})
	{
		IGraphics::SScreenEffectParams Params;
		Params.m_aData[0] = vec4((float)Mode, Value, 0.0f, 0.0f);
		Params.m_aData[1] = vec4(Step.x, Step.y, 0.0f, 0.0f);
		return Params;
	}

	vec4 PaletteColor(unsigned Packed)
	{
		const ColorRGBA Color = color_cast<ColorRGBA>(ColorHSLA(Packed));
		return vec4(Color.r, Color.g, Color.b, 0.0f);
	}

	vec2 BlurSize(IGraphics *pGraphics, float Radius)
	{
		const float Sigma = std::min(pGraphics->ScreenWidth(), pGraphics->ScreenHeight()) * 0.013f * (Radius / 100.0f);
		return vec2(Sigma / pGraphics->ScreenWidth(), Sigma / pGraphics->ScreenHeight());
	}

	void Blur(IGraphics *pGraphics, IGraphics::CFrameBufferHandle Source, IGraphics::CFrameBufferHandle Tmp, IGraphics::CFrameBufferHandle Output, vec2 Size)
	{
		// Switch directly between targets. Each triangle overwrites the entire
		// attachment, so there is no clear or intermediate trip through the screen.
		pGraphics->FrameBufferBegin(Tmp, {}, false);
		pGraphics->ScreenEffect(Pass(GAUSSIAN, 0.0f, vec2(Size.x, 0.0f)), Source);
		pGraphics->FrameBufferBegin(Output, {}, false);
		pGraphics->ScreenEffect(Pass(GAUSSIAN, 0.0f, vec2(0.0f, Size.y)), Tmp);
		pGraphics->FrameBufferEnd();
	}
} // namespace

bool CShaders::CTarget::Ensure(IGraphics *pGraphics, int Width, int Height)
{
	if(m_Handle.IsValid() && m_Width == Width && m_Height == Height)
		return true;
	Release(pGraphics);
	m_Handle = pGraphics->CreateFrameBuffer(Width, Height);
	m_Width = Width;
	m_Height = Height;
	return m_Handle.IsValid();
}

void CShaders::CTarget::Release(IGraphics *pGraphics)
{
	if(m_Handle.IsValid())
		pGraphics->DestroyFrameBuffer(m_Handle);
	m_Width = m_Height = 0;
}

bool CShaders::CPostTargets::Capture(IGraphics *pGraphics, int Divisor)
{
	const int Width = pGraphics->ScreenWidth();
	const int Height = pGraphics->ScreenHeight();
	if(Width <= 0 || Height <= 0 || !m_Scene.Ensure(pGraphics, Width, Height))
		return false;
	if(Divisor > 0)
	{
		const int W = (Width + Divisor - 1) / Divisor;
		const int H = (Height + Divisor - 1) / Divisor;
		if(!m_Tmp.Ensure(pGraphics, W, H) || !m_Blurred.Ensure(pGraphics, W, H))
			return false;
	}
	pGraphics->CopyScreenToFrameBuffer(m_Scene.m_Handle);
	return true;
}

void CShaders::CPostTargets::Release(IGraphics *pGraphics)
{
	m_Scene.Release(pGraphics);
	m_Tmp.Release(pGraphics);
	m_Blurred.Release(pGraphics);
}

void CShaders::OnReset()
{
	m_Background.Release(Graphics());
	m_Game.Release(Graphics());
	m_Menu.Release(Graphics());
	m_LastFrame = m_NextUpdate = m_LastMotion = 0;
	m_Phase = 0.0;
	m_CameraSpeed = vec2(0.0f, 0.0f);
}

bool CShaders::BackgroundEnabled() const
{
	return g_Config.m_KxShaderBackground && Graphics()->HasScreenEffectSupport() && Graphics()->ScreenWidth() > 0 && Graphics()->ScreenHeight() > 0;
}

bool CShaders::RenderBackground()
{
	if(!BackgroundEnabled())
		return false;

	const int64_t Now = time_get();
	const int Fps = g_Config.m_KxShaderFps;
	const int Speed = g_Config.m_KxShaderSpeed;
	const int Resolution = g_Config.m_KxShaderResolution;
	if(m_LastFrame != 0)
		m_Phase += (double)(Now - m_LastFrame) / time_freq() * (Speed * 0.0035);
	m_LastFrame = Now;

	const int Mode = g_Config.m_KxShaderBackgroundMode;
	const float Parallax = g_Config.m_KxShaderParallax / 100.0f;
	const float Aspect = Graphics()->ScreenAspect();
	const float Scale = g_Config.m_KxShaderScale / 100.0f;
	vec2 Center{};
	float Zoom = 1.0f;
	if(Parallax > 0.0f)
	{
		// MapScreenToWorld with equal X, Y and zoom parallax, in units of
		// the unzoomed viewport. Keep the center separate at high magnification.
		const auto &Camera = GameClient()->m_Camera;
		vec2 World;
		Graphics()->CalcScreenParams(Aspect, 1.0f, &World.x, &World.y);
		Center = Camera.m_Center * Parallax / World;
		Zoom += (Camera.m_Zoom - 1.0f) * Parallax;
	}
	IGraphics::SScreenEffectParams Params;
	Params.m_aData[0] = vec4((float)Mode, (float)Speed, Aspect / Scale, 1.0f / Scale);
	auto SetStyle = [&](int Strength, int Detail, unsigned Color1, unsigned Color2, unsigned Color3) {
		Params.m_aData[1] = vec4(g_Config.m_KxShaderBrightness / 100.0f, Strength / 100.0f, Detail / 100.0f, (float)Fps);
		Params.m_aData[2] = PaletteColor(Color1);
		Params.m_aData[3] = PaletteColor(Color2);
		Params.m_aData[4] = PaletteColor(Color3);
	};
	switch(Mode)
	{
	case LIQUID:
		SetStyle(g_Config.m_KxShaderLiquidWaves, 0, g_Config.m_KxShaderLiquidColor1, g_Config.m_KxShaderLiquidColor2, g_Config.m_KxShaderLiquidColor3);
		break;
	case FLUID:
		SetStyle(g_Config.m_KxShaderFluidSwirl, 0, g_Config.m_KxShaderFluidColor1, g_Config.m_KxShaderFluidColor2, g_Config.m_KxShaderFluidColor3);
		break;
	case AURORA:
		SetStyle(g_Config.m_KxShaderAuroraGlow, g_Config.m_KxShaderAuroraStars, g_Config.m_KxShaderAuroraColor1, g_Config.m_KxShaderAuroraColor2, g_Config.m_KxShaderAuroraColor3);
		break;
	case CONTOURS:
		SetStyle(g_Config.m_KxShaderContoursFrequency, g_Config.m_KxShaderContoursThickness, g_Config.m_KxShaderContoursColor1, g_Config.m_KxShaderContoursColor2, 0);
		break;
	case PAPER_CUT:
		SetStyle(g_Config.m_KxShaderPaperCutShadows, 0, g_Config.m_KxShaderPaperCutColor1, g_Config.m_KxShaderPaperCutColor2, g_Config.m_KxShaderPaperCutColor3);
		break;
	case SILK:
		SetStyle(g_Config.m_KxShaderSilkGlow, g_Config.m_KxShaderSilkWidth, g_Config.m_KxShaderSilkColor1, g_Config.m_KxShaderSilkColor2, g_Config.m_KxShaderSilkColor3);
		break;
	case NEBULA:
		SetStyle(g_Config.m_KxShaderNebulaDensity, g_Config.m_KxShaderNebulaStars, g_Config.m_KxShaderNebulaColor1, g_Config.m_KxShaderNebulaColor2, g_Config.m_KxShaderNebulaColor3);
		break;
	case PEAKS:
		SetStyle(g_Config.m_KxShaderPeaksHeight, g_Config.m_KxShaderPeaksSun, g_Config.m_KxShaderPeaksColor1, g_Config.m_KxShaderPeaksColor2, g_Config.m_KxShaderPeaksColor3);
		// Keep the distant horizon in view even on tall maps.
		Center.y = 0.21f * std::tanh(Center.y);
		break;
	default:
		return false;
	}

	auto DrawBackground = [&](vec2 Origin, float Span, float Phase, int CacheHeight) {
		Params.m_aData[0].y = Phase;
		Params.m_aData[1].w = (float)CacheHeight;
		Params.m_aData[2].w = Origin.x;
		Params.m_aData[3].w = Origin.y;
		Params.m_aData[4].w = Span;
		Graphics()->ScreenEffect(Params);
	};
	if(Resolution == 100 && Fps == 0 && Speed > 0)
	{
		// No reuse at full resolution and unlimited FPS.
		m_Background.Release(Graphics());
		DrawBackground(Center, Zoom, (float)m_Phase, 0);
		return true;
	}

	// Keep a little extra world around the view when reusing frames. Camera
	// motion inside this area costs only a change of the display coordinates.
	const bool Overscan = Parallax > 0.0f && (Fps > 0 || Speed == 0);
	Params.m_aData[4].w = Overscan ? 1.2f : 1.0f;
	const int Width = std::max(1, Graphics()->ScreenWidth() * Resolution / 100);
	const int Height = std::max(1, Graphics()->ScreenHeight() * Resolution / 100);
	// Peaks stores one row of heights per mountain range above the sky.
	const int CacheHeight = Height + (Mode == PEAKS ? 5 : 0);
	const bool Changed = !m_Background.m_Handle.IsValid() || Width != m_Background.m_Width || CacheHeight != m_Background.m_Height ||
			     !std::equal(std::begin(Params.m_aData), std::end(Params.m_aData), std::begin(m_BackgroundSettings.m_aData));
	const vec2 Delta = Center - m_BackgroundCenter;
	const bool Outside = Zoom + 2.0f * std::max(std::abs(Delta.x), std::abs(Delta.y)) > m_BackgroundZoom;
	const bool Update = Changed || (Speed > 0 && Now >= m_NextUpdate);
	if(Update || Outside || Zoom < m_BackgroundZoom * 0.7f)
	{
		if(!m_Background.Ensure(Graphics(), Width, CacheHeight))
			return false;
		m_BackgroundSettings = Params;
		m_BackgroundCenter = Center;
		m_BackgroundZoom = Zoom * Params.m_aData[4].w;
		if(Overscan && Width >= 16 && Height >= 16)
		{
			// Keep the same 2x2 fragment groups for fwidth when recentering.
			// In Peaks each layer moves by a multiple of 1/5 of the camera delta.
			// Only snap the cache, the displayed crop still moves continuously.
			const float Columns = Mode == PEAKS && Width >= 32 ? 5.0f : 2.0f;
			const vec2 Step(Columns * m_BackgroundZoom / Width, 2.0f * m_BackgroundZoom / Height);
			m_BackgroundCenter = vec2(std::round(Center.x / Step.x), std::round(Center.y / Step.y)) * Step;
		}
		if(Update)
		{
			m_BackgroundPhase = (float)m_Phase;
			const int64_t Interval = Fps > 0 ? time_freq() / Fps : 0;
			// Carry the fractional frame over so a 30 Hz limit also works at 144 Hz.
			m_NextUpdate = (Changed || Now - m_NextUpdate >= Interval ? Now : m_NextUpdate) + Interval;
		}
		Graphics()->FrameBufferBegin(m_Background.m_Handle, {}, false);
		DrawBackground(m_BackgroundCenter, m_BackgroundZoom, m_BackgroundPhase, CacheHeight);
		Graphics()->FrameBufferEnd();
	}
	const float Size = Zoom / m_BackgroundZoom;
	if(Mode == PEAKS)
	{
		// Reproject each range independently at display FPS, including while paused.
		auto Layers = m_BackgroundSettings;
		Layers.m_aData[0].x = (float)PEAKS_COMPOSITE;
		Layers.m_aData[0].y = Size;
		Layers.m_aData[1].y = Layers.m_aData[1].z; // Sun size
		Layers.m_aData[1].z = m_BackgroundCenter.x;
		Layers.m_aData[1].w = m_BackgroundCenter.y;
		Layers.m_aData[2].w = Center.x;
		Layers.m_aData[3].w = Center.y;
		Layers.m_aData[4].w = m_BackgroundZoom;
		Graphics()->ScreenEffect(Layers, m_Background.m_Handle);
		return true;
	}
	const float Inset = 0.5f * (1.0f - Size);
	const vec2 Origin = (Center - m_BackgroundCenter) / m_BackgroundZoom + vec2(Inset, Inset);
	Graphics()->ScreenEffect(Pass(COPY, Size, Origin), m_Background.m_Handle);
	return true;
}

void CShaders::RenderBloom()
{
	if(!m_Game.Capture(Graphics(), 4))
		return;
	const vec2 Pixel(1.0f / Graphics()->ScreenWidth(), 1.0f / Graphics()->ScreenHeight());
	const vec2 Size = BlurSize(Graphics(), g_Config.m_KxShaderBloomRadius);
	Graphics()->FrameBufferBegin(m_Game.m_Blurred.m_Handle, {}, false);
	Graphics()->ScreenEffect(Pass(HIGHLIGHTS, g_Config.m_KxShaderBloomThreshold / 100.0f, Pixel), m_Game.m_Scene.m_Handle);
	Blur(Graphics(), m_Game.m_Blurred.m_Handle, m_Game.m_Tmp.m_Handle, m_Game.m_Blurred.m_Handle, Size);
	auto Params = Pass(BLOOM, g_Config.m_KxShaderBloomIntensity / 100.0f, Size);
	Params.m_aData[2] = PaletteColor(g_Config.m_KxShaderBloomColor);
	Graphics()->ScreenEffect(Params, m_Game.m_Scene.m_Handle, m_Game.m_Blurred.m_Handle);
}

void CShaders::RenderMotion()
{
	const auto &Camera = GameClient()->m_Camera;
	const int64_t Now = time_get();
	const float Dt = (float)(Now - m_LastMotion) / time_freq();
	const vec2 Delta = Camera.m_Center - m_LastCenter;
	const bool Reset = !m_LastMotion || Dt <= 0.0f || Dt > 0.1f || Camera.m_Zoom <= 0.0f || std::abs(m_LastZoom - Camera.m_Zoom) > 0.1f * Camera.m_Zoom;
	m_LastMotion = Now;
	m_LastCenter = Camera.m_Center;
	m_LastZoom = Camera.m_Zoom;

	vec2 World;
	Graphics()->CalcScreenParams(Graphics()->ScreenAspect(), Camera.m_Zoom, &World.x, &World.y);
	if(Reset || length(Delta) > World.y * 0.18f)
	{
		// Teleports and camera switches must not smear the next frame.
		m_CameraSpeed = vec2(0.0f, 0.0f);
		return;
	}
	// Filter sub-tick camera jitter, using a shutter in seconds instead of frames.
	m_CameraSpeed += (Delta / Dt - m_CameraSpeed) * (1.0f - std::exp(-Dt * 65.0f));
	vec2 Travel = m_CameraSpeed * (g_Config.m_KxShaderMotionShutter * g_Config.m_KxShaderMotionIntensity * 0.00001f);
	const float Distance = length(Travel);
	if(Distance * Graphics()->ScreenHeight() < 0.5f * World.y)
		return;
	Travel = Travel * std::min(1.0f, 0.12f * World.y / Distance) / World;
	if(!m_Game.Capture(Graphics(), 0))
		return;
	const auto &Snap = GameClient()->m_Snap;
	const int FocusId = Snap.m_SpecInfo.m_Active ? Snap.m_SpecInfo.m_SpectatorId : Snap.m_LocalClientId;
	vec2 Center(0.5f, 0.5f);
	if(FocusId >= 0 && FocusId < MAX_CLIENTS && Snap.m_aCharacters[FocusId].m_Active)
		Center += (GameClient()->m_aClients[FocusId].m_RenderPos - Camera.m_Center) / World;
	auto Params = Pass(MOTION, g_Config.m_KxShaderMotionSamples, Travel);
	Params.m_aData[0].z = Graphics()->ScreenAspect();
	Params.m_aData[0].w = g_Config.m_KxShaderMotionFocus / 100.0f;
	Params.m_aData[1].z = Center.x;
	Params.m_aData[1].w = Center.y;
	Graphics()->ScreenEffect(Params, m_Game.m_Scene.m_Handle);
}

void CShaders::OnRender()
{
	if(m_LastFrame != 0 && !BackgroundEnabled())
	{
		m_Background.Release(Graphics());
		m_LastFrame = 0;
	}
	if(m_Menu.m_Scene.m_Handle.IsValid() && (!g_Config.m_KxUiBgBlur || !g_Config.m_KxUiSettingsOn || !g_Config.m_KxUiBgBlurRadius))
		m_Menu.Release(Graphics());

	const bool Motion = g_Config.m_KxShaderGameMode == 1;
	if(!g_Config.m_KxShaderGame || !(Motion ? g_Config.m_KxShaderMotionIntensity : g_Config.m_KxShaderBloomIntensity) ||
		(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK) ||
		!Graphics()->HasScreenEffectSupport() || Graphics()->ScreenWidth() <= 0 || Graphics()->ScreenHeight() <= 0)
	{
		if(m_Game.m_Scene.m_Handle.IsValid())
			m_Game.Release(Graphics());
		m_LastMotion = 0;
		return;
	}
	if(Motion)
	{
		if(m_Game.m_Tmp.m_Handle.IsValid())
		{
			m_Game.m_Tmp.Release(Graphics());
			m_Game.m_Blurred.Release(Graphics());
		}
		RenderMotion();
	}
	else
	{
		m_LastMotion = 0;
		RenderBloom();
	}
}

void CShaders::RenderMenuBlur(float Radius)
{
	if(!m_Menu.Capture(Graphics(), 2))
		return;
	const vec2 Size = BlurSize(Graphics(), Radius);
	Blur(Graphics(), m_Menu.m_Scene.m_Handle, m_Menu.m_Tmp.m_Handle, m_Menu.m_Blurred.m_Handle, Size);
	// Fade out the half-resolution footprint below one physical pixel of blur.
	const float Mix = std::min(1.0f, Size.y * Graphics()->ScreenHeight());
	Graphics()->ScreenEffect(Pass(MENU_BLUR, Mix), m_Menu.m_Scene.m_Handle, m_Menu.m_Blurred.m_Handle);
}
