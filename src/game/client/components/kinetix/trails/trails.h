#ifndef GAME_CLIENT_COMPONENTS_KINETIX_TRAILS_TRAILS_H
#define GAME_CLIENT_COMPONENTS_KINETIX_TRAILS_TRAILS_H

#include <engine/graphics.h>
#include <engine/shared/protocol.h>

#include <game/client/component.h>

#include <cstdint>
#include <vector>

class CCollision;

namespace KxTrails
{
	// Saved mode indices. Starfall uses both the ribbon and particle passes.
	enum EMode
	{
		FIREWORKS,
		CONSTELLATION,
		WISPS,
		FIREFLIES,
		MAPLE,
		MORPHO,
		FEATHERS,
		SPLASH,
		MAGMA,
		SPARKS,
		FROST,
		SAKURA,
		STARFALL,
		SILK,
		MOSAIC,
		HALFTONE,
		NUM_MODES,
	};

	enum class EKind
	{
		PRIMARY,
		NOVA,
		STREAK,
		RIPPLE,
		DROPLET,
		MIST,
		FLASH,
		ROCK,
		EMBER,
		ASH,
	};

	struct SParticle
	{
		EKind m_Kind = EKind::PRIMARY;
		vec2 m_Pos{}, m_Vel{};
		float m_Age = 0, m_Life = 1;
		float m_Radius = 1, m_Seed = 0, m_Hue = 0;
		float m_Gravity = 0, m_Damping = 1, m_Spin = 0, m_Angle = 0;
		float m_Bounce = 0, m_Grip = 0.65f, m_Flash = 0;
		bool m_Rest = false;
		int m_Samples = 0;
		vec2 m_aTail[7]{};
	};

	struct SPoint
	{
		vec2 m_Pos;
		float m_Age;
	};

	struct CTrack
	{
		float m_Alpha = 0;
		vec2 m_Pos{}, m_StepPos{};
		float m_Remainder = 0, m_Emission = 0;
		uint32_t m_Random = 1;
		int m_Serial = 0;
		std::vector<SParticle> m_vParticles;
		std::vector<SPoint> m_vPath;

		void Clear();
		void UpdatePath(vec2 Pos, float Dt);
		void Simulate(const CCollision *pCollision, vec2 Pos, float Dt, float Phase, int Limit, float RateScale);
		float Random(float Low, float High);
	};
} // namespace KxTrails

class CTrails : public CComponent
{
public:
	int Sizeof() const override { return sizeof(*this); }
	void OnInit() override;
	void OnReset() override;
	void OnShutdown() override;
	void OnWindowResize() override;
	void PrepareRibbons();
	void OnRender() override;

private:
	KxTrails::CTrack m_aTracks[MAX_CLIENTS];
	int m_Mode = -1;
	int m_LastTick = -1;
	bool m_Playground = false;
	float m_Phase = 0;
	IGraphics::CTextureHandle m_Atlas;
	IGraphics::CFrameBufferHandle m_Buffer;
	float m_RibbonPhase = -1;

	struct SCell
	{
		float m_Strength;
		float m_Age;
		float m_Alpha;
	};
	std::vector<SCell> m_vCells;
	std::vector<int> m_vUsed;

	void RenderParticles();
	void RenderRibbons();
	void RenderGrid(int Current, float Share);
};

#endif // GAME_CLIENT_COMPONENTS_KINETIX_TRAILS_TRAILS_H
