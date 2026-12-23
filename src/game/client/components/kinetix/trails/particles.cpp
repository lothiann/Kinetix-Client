#include "trails.h"

#include <engine/shared/config.h>

#include <game/collision.h>

#include <algorithm>
#include <cmath>

using namespace KxTrails;

float CTrack::Random(float Low, float High)
{
	// Visuals never advance the game world's random sequence.
	m_Random = m_Random * 1664525u + 1013904223u;
	return Low + (High - Low) * ((m_Random >> 8) / 16777216.0f);
}

namespace
{
	constexpr float STEP = 0.005f;
	constexpr float TAU = pi * 2.0f;
	constexpr float SCALE = 0.82f;
	constexpr float s_aRates[] = {10, 64, 22, 91, 42, 26, 28, 111, 37, 107, 28, 25, 61};
	static_assert(std::size(s_aRates) == STARFALL + 1);

	SParticle Emit(CTrack &Track, int Mode, vec2 Pos, vec2 Vel)
	{
		auto Rand = [&](float A, float B) { return Track.Random(A, B); };
		const float Side = Vel.x < 0 ? -1.0f : 1.0f;
		SParticle P;
		P.m_Pos = Pos + vec2(Side * Rand(-6, 1), Rand(-7, 7));
		P.m_Seed = Rand(0, 1);
		P.m_Hue = Rand(0, 1);
		P.m_Angle = P.m_Seed * TAU;
		P.m_Spin = Rand(-6, 6);
		float Drag = 1;
		float X = Side * Vel.x * 0.11f - Rand(0, 110);
		float Y = Vel.y * 0.21f + Rand(-101, 61);
		switch(Mode)
		{
		case FIREWORKS:
			P.m_Radius = Rand(1.7f, 3.65f);
			P.m_Life = Rand(0.14f, 0.53f);
			P.m_Gravity = 180;
			Drag = 0.56f;
			X = Rand(-155, 38);
			Y = Vel.y * 0.15f + Rand(-137, 69);
			P.m_Hue = (Track.m_Serial % 5) / 5.0f;
			break;
		case CONSTELLATION:
			P.m_Radius = 1 + 4.4f * P.m_Seed * P.m_Seed * P.m_Seed;
			P.m_Life = Rand(1.32f, 2.45f);
			Drag = 1.46f;
			X += Rand(-42, 41);
			Y += Rand(-65, 87);
			P.m_Spin = Rand(-1, 1);
			break;
		case WISPS:
			P.m_Radius = Rand(7, 15.3f);
			P.m_Life = Rand(1.55f, 2.29f);
			Drag = 1.8f;
			X = Rand(-102, 26);
			Y += Rand(-75, 85);
			P.m_Gravity = -39;
			P.m_Spin = Rand(6, 11);
			break;
		case FIREFLIES:
			P.m_Radius = Rand(1.25f, 3.9f);
			P.m_Life = Rand(1.2f, 2.25f);
			Drag = 1.9f;
			Y += Rand(-68, 84);
			P.m_Spin = Rand(5, 10);
			break;
		case MAPLE:
			P.m_Radius = Rand(6, 15);
			P.m_Life = Rand(1.65f, 2.47f);
			Drag = 1.77f;
			P.m_Gravity = Rand(82, 214);
			Y += Rand(-84, 23);
			break;
		case MORPHO:
			P.m_Radius = Rand(8, 17.8f);
			P.m_Life = Rand(1.34f, 2.43f);
			Drag = 1.48f;
			X -= 26;
			Y += Rand(-103, 92);
			P.m_Spin = Rand(13, 22);
			break;
		case FEATHERS:
			P.m_Radius = Rand(7, 21);
			P.m_Life = Rand(1.8f, 2.54f);
			Drag = 1.35f;
			P.m_Gravity = Rand(68, 122);
			Y += Rand(-68, 32);
			P.m_Spin = Rand(-2.4f, 2.4f);
			break;
		case SPLASH:
			P.m_Radius = 1.7f + P.m_Seed * P.m_Seed * 4.7f;
			P.m_Life = 1.67f;
			Drag = 0.4f;
			P.m_Gravity = Rand(545, 820);
			X = Side * Vel.x * 0.22f + Rand(-224, 9);
			Y = Vel.y * 0.32f + Rand(-236, 68);
			break;
		case MAGMA:
			P.m_Radius = 3 + 10.5f * std::pow(P.m_Hue, 1.8f);
			P.m_Life = 2.13f;
			Drag = 0.48f;
			P.m_Gravity = Rand(426, 689);
			X += Rand(-95, 7);
			Y += Rand(-138, 23);
			P.m_Bounce = 0.32f;
			P.m_Grip = 0.73f;
			break;
		case SPARKS:
		{
			const bool Fast = Rand(0, 1) > 0.46f;
			X = Side * Vel.x * 0.13f + (Fast ? Rand(-295, 60) : Rand(-62, 5));
			Y = Vel.y * 0.24f + (Fast ? Rand(-345, 110) : Rand(-130, 46));
			P.m_Gravity = Fast ? Rand(420, 770) : Rand(135, 376);
			Drag = Rand(0.25f, 0.94f);
			P.m_Radius = Rand(0.75f, 2.35f);
			P.m_Life = Rand(0.75f, 1.92f);
			P.m_Bounce = Rand(0.5f, 0.81f);
			break;
		}
		case FROST:
			X = Side * Vel.x * 0.17f + Rand(-163, 3);
			Y = Vel.y * 0.19f + Rand(-201, 58);
			P.m_Gravity = Rand(241, 434);
			Drag = 0.63f;
			P.m_Radius = Rand(3.7f, 12.1f);
			P.m_Life = Rand(1.25f, 2.07f);
			P.m_Bounce = Rand(0.35f, 0.65f);
			P.m_Spin *= 1.65f;
			break;
		case SAKURA:
			X = Side * Vel.x * 0.13f + Rand(-157, 18);
			Y = Vel.y * 0.26f + Rand(-208, 92);
			Drag = Rand(1.6f, 2.8f);
			P.m_Gravity = Rand(48, 185);
			P.m_Radius = Rand(3.1f, 10.6f);
			P.m_Life = Rand(1.23f, 2.32f);
			P.m_Bounce = 0.05f;
			break;
		case STARFALL:
			X = Side * Vel.x * 0.11f + Rand(-113, 26);
			Y = Vel.y * 0.17f + Rand(-151, 157);
			Drag = 1.84f;
			P.m_Gravity = Rand(-18, 21);
			P.m_Radius = Rand(0, 1) > 0.87f ? Rand(4, 12) : Rand(0.61f, 2.36f);
			P.m_Life = Rand(0.84f, 2.19f);
			break;
		}
		P.m_Vel = vec2(Side * X, Y) * SCALE;
		P.m_Radius *= SCALE;
		P.m_Life *= g_Config.m_KxTrailLength * 0.01f;
		P.m_Damping = std::exp(-Drag * STEP);
		return P;
	}

	void Burst(CTrack &Track, SParticle Parent, vec2 Normal, int Limit)
	{
		// Parent is a copy: adding the first child can reallocate the track.
		auto Rand = [&](float A, float B) { return Track.Random(A, B); };
		const int Mode = g_Config.m_KxTrailMode;
		const vec2 Tangent(-Normal.y, Normal.x);
		const float R = Parent.m_Radius;
		const float Impact = 0.5f + 0.66f * std::min(1.0f, std::abs(dot(Parent.m_Vel, Normal)) / 380.0f);
		const int Count = Mode == FIREWORKS ? (int)Rand(14, 28) : (Mode == SPLASH ? 1 + (int)(R * 0.83f) : 3 + (int)(R * 0.73f));
		const float Speed = Rand(113, 204) * g_Config.m_KxTrailBurst * 0.01f;
		for(int i = -1; i < Count && (int)Track.m_vParticles.size() < Limit; ++i)
		{
			SParticle P;
			P.m_Pos = Parent.m_Pos;
			P.m_Hue = Parent.m_Hue;
			P.m_Seed = Rand(0, 1);
			if(i == -1)
			{
				P.m_Kind = Mode == FIREWORKS ? EKind::NOVA : (Mode == SPLASH ? EKind::RIPPLE : EKind::FLASH);
				P.m_Radius = Mode == FIREWORKS ? Rand(10, 17) : (Mode == SPLASH ? (R + 1) * Impact : R);
				P.m_Life = Mode == FIREWORKS ? 0.24f : (Mode == SPLASH ? Rand(0.27f, 0.44f) : 0.21f);
				P.m_Rest = true;
				P.m_Angle = angle(Tangent);
				if(Mode != FIREWORKS)
					P.m_Pos -= Normal * (std::min(R, 8.0f) - 1);
			}
			else if(Mode == FIREWORKS)
			{
				P.m_Kind = EKind::STREAK;
				const float A = TAU * (i / (float)Count + Rand(0, 0.016f) + Parent.m_Seed);
				const float V = Speed * (i % 3 == 0 ? 0.57f : Rand(0.89f, 1.15f));
				P.m_Vel = direction(A) * (V * SCALE) + Parent.m_Vel * 0.15f;
				P.m_Gravity = 125;
				P.m_Damping = std::exp(-1.65f * STEP);
				P.m_Radius = Rand(0.8f, 1.8f);
				P.m_Life = Rand(0.61f, 1.1f) * g_Config.m_KxTrailLength * 0.01f;
				P.m_Bounce = 0.44f;
			}
			else if(Mode == SPLASH)
			{
				P.m_Kind = EKind::DROPLET;
				P.m_Vel = Tangent * (Rand(29, 191) * Impact * (i % 2 ? -1 : 1) + dot(Parent.m_Vel, Tangent) * 0.18f) + Normal * (Rand(38, 199) * Impact);
				P.m_Radius = Rand(0.74f, 2.24f);
				P.m_Life = Rand(0.27f, 0.61f);
				P.m_Gravity = 656;
				P.m_Damping = std::exp(-0.98f * STEP);
				P.m_Bounce = 0.2f;
			}
			else
			{
				P.m_Kind = i < 2 ? EKind::ROCK : EKind::EMBER;
				P.m_Vel = Tangent * (Rand(-206, 206) + dot(Parent.m_Vel, Tangent) * 0.38f) + Normal * Rand(43, 222);
				P.m_Radius = i < 2 ? R * Rand(0.18f, 0.42f) : Rand(0.53f, 1.48f);
				P.m_Life = Rand(0.27f, 0.84f);
				P.m_Spin = Rand(-8, 8);
				P.m_Gravity = i < 2 ? 596 : 315;
				P.m_Damping = std::exp(-0.83f * STEP);
				P.m_Bounce = 0.42f;
			}
			Track.m_vParticles.push_back(P);
		}
	}

	void Drift(SParticle &P, int Mode, float Phase, const CCollision *pCollision)
	{
		const float T = P.m_Age;
		const float Seed = P.m_Seed * TAU;
		const float Wave = std::sin(Seed + 5.2f * T);
		const float Wind = std::sin(P.m_Pos.x * 0.022f - 2 * Phase);
		vec2 Force{};
		switch(Mode)
		{
		case FIREFLIES:
			Force = vec2(304 * Wave + 71 * Wind, 291 * std::cos(Seed + 6.9f * T));
			break;
		case MAPLE:
			Force = vec2(215 * std::cos(Seed + T * 5.3f) + 124 * Wind, 104 * std::sin(Seed + 8.1f * T));
			P.m_Spin += (4 * Wind - 1.12f * P.m_Spin) * STEP;
			break;
		case MORPHO:
			Force = vec2(291 * std::sin(T * 4.72f + Seed) + 136 * Wind, -26 + 292 * Wave + 198 * std::sin(Seed + P.m_Spin * T));
			break;
		case FEATHERS:
			Force = vec2(120 * Wind + 158 * Wave, 91 * std::cos(Seed + T * 6.68f));
			P.m_Spin -= STEP * (P.m_Spin + 1.8f * std::sin(P.m_Angle) * std::cos(Seed) + Wave * 5);
			break;
		case CONSTELLATION:
			Force = vec2(63 * Wind + 51 * Wave, 60 * std::cos(T * 5.2f - Seed));
			break;
		case WISPS:
			Force = vec2(172 * Wave + 136 * Wind, 251 * std::cos(Seed + 6.12f * T));
			break;
		case SAKURA:
		case STARFALL:
			Force = vec2(Mode == SAKURA ? 172 : 60, Mode == SAKURA ? 123 : 47) * vec2(std::sin(Phase * 3 + P.m_Pos.y * 0.022f + Seed), std::cos(Seed + T * 5.3f));
			P.m_Spin += Wave * STEP * 3.3f;
			break;
		}
		if(pCollision && (Mode == MORPHO || Mode == FIREFLIES || Mode == WISPS || Mode == CONSTELLATION) && pCollision->CheckPoint(P.m_Pos + vec2(0, 26)))
			Force.y -= 275;
		P.m_Vel += Force * (STEP * SCALE);
	}

	// No step is long enough to skip a 32-unit solid. Test the leading edge
	// on each axis to recover a surface normal for impact effects.
	vec2 Advance(SParticle &P, const CCollision *pCollision)
	{
		const vec2 Next = P.m_Pos + P.m_Vel * STEP;
		if(!pCollision)
		{
			P.m_Pos = Next;
			return {};
		}
		const float R = std::min(P.m_Radius, 8.0f);
		const vec2 Sign(std::copysign(1.0f, P.m_Vel.x), std::copysign(1.0f, P.m_Vel.y));
		vec2 Normal{};
		if(pCollision->CheckPoint(Next.x + Sign.x * R, P.m_Pos.y))
			Normal.x = -Sign.x;
		else
			P.m_Pos.x = Next.x;
		if(pCollision->CheckPoint(P.m_Pos.x, Next.y + Sign.y * R))
			Normal.y = -Sign.y;
		else
			P.m_Pos.y = Next.y;
		return Normal.x && Normal.y ? Normal * 0.70710678f : Normal;
	}

	void Step(CTrack &Track, SParticle &P, const CCollision *pCollision, int Mode, float Phase, int Limit)
	{
		P.m_Age += STEP;
		P.m_Flash = std::max(0.0f, P.m_Flash - 7 * STEP);
		const bool Primary = P.m_Kind == EKind::PRIMARY;
		if(P.m_Age >= P.m_Life)
		{
			if(Primary && Mode == FIREWORKS)
				Burst(Track, P, vec2(0, -1), Limit);
			return;
		}
		if(P.m_Rest)
			return;
		if(Mode == FIREWORKS || Mode == FIREFLIES || Mode == SPLASH || P.m_Kind == EKind::EMBER)
		{
			const int Interval = P.m_Kind == EKind::STREAK ? 6 : (Mode == FIREFLIES ? 4 : 2);
			if(round_to_int(P.m_Age / STEP) % Interval == 1)
				P.m_aTail[P.m_Samples++ % std::size(P.m_aTail)] = P.m_Pos;
		}
		if(Primary && ((Mode >= CONSTELLATION && Mode <= FEATHERS) || Mode == SAKURA || Mode == STARFALL))
			Drift(P, Mode, Phase, pCollision);
		P.m_Vel.y += P.m_Gravity * (STEP * SCALE);
		P.m_Vel *= P.m_Damping;
		P.m_Angle += P.m_Spin * STEP;
		const vec2 Normal = Advance(P, pCollision);
		if(Normal == vec2(0, 0))
			return;
		const float Impact = -dot(P.m_Vel, Normal);
		P.m_Flash = std::min(1.0f, Impact / 165.0f);
		if(Primary && (Mode == FIREWORKS || Mode == SPLASH || (Mode == MAGMA && P.m_Radius > 3.8f)))
		{
			P.m_Life = 0;
			Burst(Track, P, Normal, Limit);
			return;
		}
		const vec2 Tangential = P.m_Vel + Normal * Impact;
		if(Mode == FIREFLIES || Mode == MORPHO || Mode == CONSTELLATION || Mode == WISPS || Mode == STARFALL)
		{
			P.m_Vel = Tangential + Normal * (0.65f * Impact + 37);
			return;
		}
		P.m_Spin = -P.m_Spin * 0.52f + 0.034f * Tangential.x;
		P.m_Vel = Tangential * P.m_Grip + Normal * (Impact * P.m_Bounce);
		if(Normal.y < -0.5f && (Impact * P.m_Bounce < 14 || Mode == MAPLE || Mode == FEATHERS))
		{
			P.m_Rest = true;
			P.m_Vel = {};
			if(Mode == MAPLE || Mode == FEATHERS)
				P.m_Angle = Mode == MAPLE ? 1.41f : 0.06f;
		}
	}
} // namespace

void CTrack::Simulate(const CCollision *pCollision, vec2 Pos, float Dt, float Phase, int Limit, float RateScale)
{
	const int Mode = g_Config.m_KxTrailMode;
	if((int)m_vParticles.size() > Limit)
		m_vParticles.resize(Limit);
	const float Rate = s_aRates[Mode] * RateScale * g_Config.m_KxTrailDensity * 0.01f;
	m_Remainder += Dt;
	while(m_Remainder >= STEP)
	{
		m_Remainder -= STEP;
		const vec2 At = mix(m_Pos, Pos, 1 - m_Remainder / Dt);
		vec2 Velocity = (At - m_StepPos) / STEP;
		const float Speed = length(Velocity);
		if(Speed > 1200)
			Velocity *= 1200 / Speed;
		m_Emission += Rate * STEP * std::min(1.35f, Speed / 245.0f);
		while(m_Emission >= 1)
		{
			m_Emission -= 1;
			if((int)m_vParticles.size() >= Limit)
				continue;
			const auto P = Emit(*this, Mode, mix(m_StepPos, At, Random(0, 1)), Velocity);
			m_vParticles.push_back(P);
			if((int)m_vParticles.size() < Limit && (Mode == MAGMA || (Mode == SPLASH && m_Serial % 2 == 0)))
			{
				SParticle Mote;
				Mote.m_Pos = P.m_Pos;
				Mote.m_Kind = Mode == SPLASH ? EKind::MIST : EKind::ASH;
				Mote.m_Vel = vec2(Random(-90, 90), P.m_Vel.y * 0.21f + Random(-67, 96));
				Mote.m_Gravity = Mode == SPLASH ? 77 : -36;
				Mote.m_Damping = std::exp(-1.38f * STEP);
				Mote.m_Life = Random(0.87f, 2.01f) * g_Config.m_KxTrailLength * 0.01f;
				Mote.m_Radius = Random(0.65f, 2.48f);
				m_vParticles.push_back(Mote);
			}
			m_Serial = (m_Serial + 1) % 10;
		}
		m_StepPos = At;
		// Appended children start on the following step, including during catch-up.
		const size_t Count = m_vParticles.size();
		for(size_t i = 0; i < Count; ++i)
			Step(*this, m_vParticles[i], pCollision, Mode, Phase, Limit);
		m_vParticles.erase(std::remove_if(m_vParticles.begin(), m_vParticles.end(), [](const SParticle &P) { return P.m_Age >= P.m_Life; }), m_vParticles.end());
	}
}
