#include "trails.h"

#include <engine/client.h>
#include <engine/shared/config.h>
#include <engine/storage.h>

#include <game/client/gameclient.h>

#include <algorithm>
#include <cmath>

using namespace KxTrails;

void CTrack::Clear()
{
	m_Alpha = m_Remainder = m_Emission = 0;
	m_Serial = 0;
	m_vParticles.clear();
	m_vPath.clear();
}

void CTrack::UpdatePath(vec2 Pos, float Dt)
{
	// The last point follows the tee between samples. Avoid recording one
	// vertex per rendered frame or refreshing the whole path when stopped.
	const float Lifetime = 1.8f * g_Config.m_KxTrailLength / 100.0f;
	for(auto &Point : m_vPath)
		Point.m_Age += Dt / Lifetime;
	if(Pos != m_Pos)
	{
		if(m_vPath.empty() || m_vPath.back().m_Age > (Dt + 0.05f) / Lifetime)
			m_vPath.push_back({m_Pos, Dt / Lifetime});
		else if(m_vPath.size() > 1 && distance(m_vPath[m_vPath.size() - 2].m_Pos, m_Pos) < 5.0f)
			m_vPath.pop_back();
		m_vPath.push_back({Pos, 0});
	}
	const auto First = std::find_if(m_vPath.begin(), m_vPath.end(), [](const SPoint &Point) { return Point.m_Age < 1; });
	m_vPath.erase(m_vPath.begin(), std::max(First, m_vPath.end() - std::min<size_t>(240, m_vPath.size())));
}

void CTrails::OnInit()
{
	m_Atlas = Graphics()->LoadTexture("trails.png", IStorage::TYPE_ALL);
}

void CTrails::OnWindowResize()
{
	// Only Mosaic tracks the viewport. The fixed-size ribbon texture also
	// holds the last displayed animation frame while a demo is paused.
	if(m_Mode == MOSAIC && m_Buffer.IsValid())
		Graphics()->DestroyFrameBuffer(m_Buffer);
}

void CTrails::OnReset()
{
	if(m_Buffer.IsValid())
		Graphics()->DestroyFrameBuffer(m_Buffer);
	m_RibbonPhase = -1;
	for(auto &Track : m_aTracks)
		Track.Clear();
	m_Mode = m_LastTick = -1;
	m_Phase = 0;
}

void CTrails::OnShutdown()
{
	OnReset();
	if(m_Atlas.IsValid())
		Graphics()->UnloadTexture(&m_Atlas);
}

void CTrails::OnRender()
{
	if(!g_Config.m_KxTrails || !g_Config.m_KxTrailOpacity || (Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK))
	{
		if(m_Mode != -1)
			OnReset();
		return;
	}
	if(Graphics()->ScreenWidth() <= 0 || Graphics()->ScreenHeight() <= 0)
		return;

	auto &Tas = GameClient()->m_Tas;
	const auto &Snap = GameClient()->m_Snap;
	const bool Playground = Tas.IsJoined();
	const int Tick = Playground ? Tas.PlaygroundTick() : Client()->GameTick(g_Config.m_ClDummy);
	const float Speed = Playground ? (Tas.Paused() ? 0.0f : Tas.Tps() / 50.0f) : GameClient()->GetAnimationPlaybackSpeed();
	const float Dt = std::clamp(Client()->RenderFrameTime() * Speed, 0.0f, 0.1f);
	if(m_Mode != g_Config.m_KxTrailMode || Playground != m_Playground || Tick < m_LastTick || (int64_t)Tick - m_LastTick > 10)
		OnReset();
	m_LastTick = Tick;
	m_Playground = Playground;
	m_Mode = g_Config.m_KxTrailMode;
	m_Phase = std::fmod(m_Phase + Dt * (2.0f * pi / 3.2f), 2.0f * pi);

	// Background layers can leave a parallax transform active. Use the exact
	// camera mapping and interpolated positions used by CPlayers.
	const CScreenRect OldScreen = Graphics()->GetScreen();
	const auto &Camera = GameClient()->m_Camera;
	Graphics()->MapScreenToInterface(Camera.m_Center.x, Camera.m_Center.y, Camera.m_Zoom);
	CScreenRect Screen = Graphics()->GetScreen();
	Screen.Expand(100.0f);
	const bool Following = Snap.m_SpecInfo.m_Active && Snap.m_SpecInfo.m_SpectatorId >= 0;
	const int Current = Playground ? Tas.PgActiveDummy() : (Following ? Snap.m_SpecInfo.m_SpectatorId : Snap.m_LocalClientId);
	vec2 aPositions[MAX_CLIENTS];
	int Visible = 0;
	int Others = 0;
	for(int i = 0; i < MAX_CLIENTS; ++i)
	{
		auto &Track = m_aTracks[i];
		const bool Show = i == Current || g_Config.m_KxTrailOthers;
		if(!Show || (Playground ? !Tas.PlaygroundCharacter(i) : !Snap.m_aCharacters[i].m_Active || !Snap.m_apPlayerInfos[i] || !Snap.m_apPrevPlayerInfos[i]))
		{
			if(Track.m_Alpha)
				Track.Clear();
			continue;
		}
		const vec2 Pos = Playground ? Tas.PlaygroundSlotRenderPos(i) : GameClient()->m_aClients[i].m_RenderPos;
		const bool OtherTeam = Playground ? i != 0 && Tas.PlaygroundSolo() : GameClient()->IsOtherTeam(i);
		const float Alpha = OtherTeam ? g_Config.m_ClShowOthersAlpha * 0.01f : 1.0f;
		if(Alpha <= 0 || !Screen.Inside(Pos))
		{
			Track.Clear();
			continue;
		}
		if(Track.m_Alpha <= 0 || distance(Track.m_Pos, Pos) > 64.0f + 2400.0f * Dt)
		{
			Track.Clear();
			Track.m_Pos = Track.m_StepPos = Pos;
			Track.m_Random = 0x3a354ffdu ^ ((i + 1) * 2654435761u);
			Track.m_Emission = Track.Random(0, 1);
		}
		Track.m_Alpha = Alpha * (g_Config.m_KxTrailOpacity / 100.0f);
		aPositions[i] = Pos;
		++Visible;
		if(i != Current)
			++Others;
	}

	// Share emission and path history between other tees on busy screens.
	// The followed tee always retains the configured length and detail.
	const float Share = std::min(1.0f, 9.0f / std::max(1, Others));
	for(int i = 0; i < MAX_CLIENTS; ++i)
	{
		auto &Track = m_aTracks[i];
		if(!Track.m_Alpha)
			continue;
		const vec2 Pos = aPositions[i];
		const float Rate = i == Current ? 1.0f : Share;
		if(m_Mode >= STARFALL)
			Track.UpdatePath(Pos, Dt / Rate);
		if(m_Mode <= STARFALL && Dt > 0)
		{
			const int Limit = i == Current ? 1024 : std::min(512, 2304 / Others);
			Track.Simulate(g_Config.m_KxTrailCollision ? Collision() : nullptr, Pos, Dt, m_Phase, Limit, Rate);
		}
		Track.m_Pos = Pos;
	}
	if(Visible)
	{
		Graphics()->WrapClamp();
		if(m_Mode == SILK || m_Mode == STARFALL)
			RenderRibbons();
		if(m_Mode <= STARFALL)
			RenderParticles();
		if(m_Mode == MOSAIC || m_Mode == HALFTONE)
			RenderGrid(Current, Share);
		Graphics()->BlendNormal();
		Graphics()->WrapNormal();
		Graphics()->TextureClear();
	}
	Graphics()->MapScreen(OldScreen);
}
