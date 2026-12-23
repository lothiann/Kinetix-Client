#ifndef GAME_CLIENT_COMPONENTS_KINETIX_SHADERS_H
#define GAME_CLIENT_COMPONENTS_KINETIX_SHADERS_H

#include <engine/graphics.h>

#include <game/client/component.h>

#include <cstdint>

class CShaders : public CComponent
{
public:
	int Sizeof() const override { return sizeof(*this); }
	void OnReset() override;
	void OnShutdown() override { OnReset(); }
	void OnWindowResize() override { OnReset(); }
	void OnRender() override;

	bool BackgroundEnabled() const;
	bool RenderBackground();
	void RenderMenuBlur(float Radius);

private:
	struct CTarget
	{
		IGraphics::CFrameBufferHandle m_Handle;
		int m_Width = 0;
		int m_Height = 0;

		bool Ensure(IGraphics *pGraphics, int Width, int Height);
		void Release(IGraphics *pGraphics);
	};
	struct CPostTargets
	{
		CTarget m_Scene;
		CTarget m_Tmp;
		CTarget m_Blurred;

		bool Capture(IGraphics *pGraphics, int Divisor);
		void Release(IGraphics *pGraphics);
	};

	CTarget m_Background;
	IGraphics::SScreenEffectParams m_BackgroundSettings;
	vec2 m_BackgroundCenter{};
	float m_BackgroundZoom = 1.0f;
	float m_BackgroundPhase = 0.0f;
	int64_t m_LastFrame = 0;
	int64_t m_NextUpdate = 0;
	double m_Phase = 0.0;
	CPostTargets m_Game;
	CPostTargets m_Menu;
	vec2 m_LastCenter{};
	vec2 m_CameraSpeed{};
	float m_LastZoom = 0.0f;
	int64_t m_LastMotion = 0;

	void RenderBloom();
	void RenderMotion();
};

#endif // GAME_CLIENT_COMPONENTS_KINETIX_SHADERS_H
