#include "trails.h"

#include <engine/shared/config.h>

#include <algorithm>
#include <cmath>

using namespace KxTrails;

namespace
{
	inline float Ease(float T)
	{
		T = std::clamp(T, 0.0f, 1.0f);
		return T * T * (3 - 2 * T);
	}

	inline float Fade(const SParticle &P)
	{
		return Ease((1 - P.m_Age / P.m_Life) * 2.65f);
	}

	inline vec2 Perpendicular(vec2 V)
	{
		return vec2(-V.y, V.x);
	}

	// 8x8 cells with transparent gutters. A unit radius covers 48 texels.
	enum ESprite
	{
		DISC,
		GLOW,
		STAR,
		RING,
		WHITE,
		SHARD,
		CROWN,
		SMILE,
		ICE = 8,
		PETAL = 10,
		LEAF = 13,
		BUTTERFLY = 17,
		PLUME = 20,
		DROP = 22,
		BASALT = 24,
		FLAME = 28,
	};

	class CBatch
	{
		IGraphics *m_pGraphics;
		GL_SVertex m_aVertices[128 * 4];
		int m_Count = 0;

		void Flush()
		{
			if(m_Count)
				m_pGraphics->QuadsDrawVertices(m_aVertices, m_Count);
			m_Count = 0;
		}

		void Quad(vec2 A, vec2 B, vec2 C, vec2 D, float U, float V, float Du, unsigned Rgb, float Alpha)
		{
			const GL_SColor Color((unsigned char)(Rgb >> 16), (unsigned char)(Rgb >> 8), (unsigned char)Rgb, (unsigned char)(std::clamp(Alpha, 0.0f, 1.0f) * 255 + 0.5f));
			GL_SVertex *p = &m_aVertices[m_Count * 4];
			p[0] = {A, {U - Du, V - Du}, Color};
			p[1] = {B, {U + Du, V - Du}, Color};
			p[2] = {C, {U + Du, V + Du}, Color};
			p[3] = {D, {U - Du, V + Du}, Color};
			if(++m_Count * 4 == (int)std::size(m_aVertices))
				Flush();
		}

	public:
		explicit CBatch(IGraphics *pGraphics) :
			m_pGraphics(pGraphics)
		{
			m_pGraphics->QuadsBegin();
		}

		~CBatch()
		{
			Flush();
			m_pGraphics->QuadsEnd();
		}

		void Block(vec2 Pos, float Size, vec2 Uv, float Alpha)
		{
			Quad(Pos, Pos + vec2(Size, 0), Pos + vec2(Size, Size), Pos + vec2(0, Size), Uv.x, Uv.y, 0, 0xffffff, Alpha);
		}

		void Sprite(int Tile, vec2 Pos, float Rx, float Ry, unsigned Rgb, float Alpha, float Rotation = 0)
		{
			Sprite(Tile, Pos, Rx, Ry, Rgb, Alpha, Rotation == 0 ? vec2(1, 0) : direction(Rotation));
		}

		void Sprite(int Tile, vec2 Pos, float Rx, float Ry, unsigned Rgb, float Alpha, vec2 Axis)
		{
			if(Alpha < 0.004f || Rx < 0.01f || Ry < 0.01f)
				return;
			const float U = (Tile % 8 + 0.5f) / 8;
			const float V = (Tile / 8 + 0.5f) / 8;
			constexpr float D = 60.0f / 1024;
			const vec2 X = Axis * (Rx * 1.25f);
			const vec2 Y = Perpendicular(Axis) * (Ry * 1.25f);
			Quad(Pos - X - Y, Pos + X - Y, Pos + X + Y, Pos - X + Y, U, V, D, Rgb, Alpha);
		}

		void Line(vec2 A, vec2 B, float Width, unsigned Color, float Alpha, float Taper = 1)
		{
			if(Alpha < 0.004f || A == B)
				return;
			const vec2 N = Perpendicular(normalize(B - A)) * (Width * 0.5f);
			Quad(A - N, B - N * Taper, B + N * Taper, A + N, (WHITE + 0.5f) / 8, 0.0625f, 0, Color, Alpha);
		}

		void Trace(const SParticle &P, float Width, unsigned Color, float Alpha)
		{
			if(P.m_Rest || !P.m_Samples)
				return;
			const int N = (int)std::size(P.m_aTail);
			const int Count = std::min(N, P.m_Samples);
			const vec2 Mid = P.m_aTail[(P.m_Samples - 1 - Count / 3) % N];
			Line(P.m_Pos, Mid, Width, Color, Alpha, 0.74f);
			Line(Mid, P.m_aTail[(P.m_Samples - Count) % N], Width * 0.74f, Color, Alpha * 0.53f, 0.04f);
		}
	};

	void Links(CBatch &Draw, const CTrack &Track)
	{
		// Stars are in birth order. Only inspect a short time window, even on
		// dense, overlapping paths. Never join stars belonging to different tees.
		struct SStar
		{
			vec2 m_Pos;
			float m_Visibility;
			float m_Age, m_Seed, m_Hue;
		};
		SStar aStars[1024];
		int Count = 0;
		for(const SParticle &P : Track.m_vParticles)
			if(P.m_Radius > 1.42f && Count < (int)std::size(aStars))
				aStars[Count++] = {P.m_Pos, Fade(P) * Ease(P.m_Age / 0.16f), P.m_Age, P.m_Seed, P.m_Hue};
		const float Range = (float)g_Config.m_KxTrailLinkDistance;
		for(int i = 0; i < Count; ++i)
		{
			const auto &A = aStars[i];
			if(Track.m_Alpha * A.m_Visibility < 0.012f)
				continue;
			const float F = std::fmod(A.m_Age * 1.16f + A.m_Seed, 1.0f);
			const float Pulse = std::sin(F * pi);
			for(int j = i + 1; j < Count; ++j)
			{
				const auto &B = aStars[j];
				const float Dt = A.m_Age - B.m_Age;
				if(Dt >= 0.38f)
					break;
				const float D2 = distance_squared(A.m_Pos, B.m_Pos);
				if(D2 >= Range * Range || D2 < 4)
					continue;
				const float D = std::sqrt(D2);
				const float Strength = Ease(2 * (1 - D / Range)) * Ease((0.38f - Dt) / 0.18f);
				const float MaxAlpha = Track.m_Alpha * Strength * A.m_Visibility * B.m_Visibility;
				if(MaxAlpha < 0.012f)
					continue;
				const vec2 Mid = (A.m_Pos + B.m_Pos) * 0.5f;
				const float Radius = D * 0.53f + 3.3f;
				const float Falloff = std::max(19.0f, D * 0.30f);
				float Cover = 0;
				for(int k = std::max(0, i - 12); k < std::min(Count, j + 13); ++k)
				{
					const auto &Star = aStars[k];
					if(k == i || k == j || Star.m_Visibility <= Cover)
						continue;
					const float DistSq = distance_squared(Mid, Star.m_Pos);
					if(DistSq >= Radius * Radius)
						continue;
					Cover = std::max(Cover, Star.m_Visibility * Ease((Radius - std::sqrt(DistSq)) / Falloff));
					if(Cover >= 1)
						break;
				}
				const float Alpha = MaxAlpha * (1 - 0.975f * Cover);
				if(Alpha < 0.012f)
					continue;
				const unsigned Color = A.m_Hue + B.m_Hue > 1.04f ? 0xd097ff : 0x6ac6ff;
				Draw.Line(A.m_Pos, B.m_Pos, 3.8f, Color, 0.08f * Alpha);
				Draw.Line(A.m_Pos, B.m_Pos, 1, Color, 0.68f * Alpha);
				Draw.Sprite(DISC, mix(A.m_Pos, B.m_Pos, F), 1.1f, 1.1f, 0xcefffd, Alpha * Pulse * Pulse);
			}
		}
	}

	void Wisp(CBatch &Draw, const SParticle &P, float R, float Alpha)
	{
		const float A = P.m_Angle;
		const float Lean = 0.54f * std::sin(A * 0.87f) + 0.004f * P.m_Vel.x;
		const float Stretch = 1 + 0.064f * std::cos(A * 1.57f);
		const vec2 Axis = direction(std::sin(A) * 0.12f);
		const int Palette = P.m_Hue < 0.25f ? 0 : (P.m_Hue < 0.61f ? 1 : 2);
		const unsigned Color = Palette == 0 ? 0x9953ff : (Palette == 1 ? 0x0685ec : 0x00bc99);
		Draw.Sprite(GLOW, P.m_Pos, R * 2.2f, R * 2.8f, Color, Alpha * 0.7f);
		for(int i = 0; i < 3; ++i)
		{
			const float F = std::fmod(P.m_Age * 1.6f + i / 3.0f + P.m_Seed, 1.0f);
			const vec2 Pos = P.m_Pos + vec2(Lean * F + std::sin(A + 3 * i) * (0.48f + F), -1 - F * 1.95f) * R;
			const float S = R * 0.14f * (1 - F);
			Draw.Sprite(GLOW, Pos, S * 3, S * 3, Color, Alpha);
			Draw.Sprite(DISC, Pos, S, S * 1.46f, 0xbffff4, Alpha);
		}
		auto Face = [&](float X, float Y) { return P.m_Pos + (Axis * (X / Stretch) + Perpendicular(Axis) * (Y * Stretch)) * R; };
		const int Frame = 5 * Palette + std::clamp(2 + round_to_int(Lean * 3), 0, 4);
		Draw.Sprite(FLAME + Frame, Face(0, -0.5f), R * 48 / (28 * Stretch), R * 48 / 28 * Stretch, 0xffffff, Alpha, Axis);
		const float Blink = 1 - 0.94f * Ease((std::cos(4.8f * P.m_Age + 2 * pi * P.m_Seed) - 0.94f) / 0.06f);
		const float Gaze = 0.12f + 0.064f * std::cos(A * 0.66f);
		for(int Side : {-1, 1})
		{
			const float Eye = Side * 0.30f + Gaze;
			Draw.Sprite(DISC, Face(Eye, 0.012f), R * 0.10f, R * 0.19f * Blink, 0x07213c, Alpha, Axis);
			if(Blink > 0.48f)
				Draw.Sprite(DISC, Face(Eye + 0.02f, -0.06f), R * 0.034f, R * 0.046f, 0xecffff, Alpha);
			Draw.Sprite(DISC, Face(Side * 0.54f + Gaze * 0.64f, 0.23f), R * 0.12f, R * 0.07f, 0xff799c, Alpha * 0.85f, Axis);
		}
		Draw.Sprite(P.m_Seed > 0.57f ? SMILE : DISC, Face(Gaze, 0.21f), R * 0.09f, R * 0.08f, 0x214963, Alpha, Axis);
	}

	void Particle(CBatch &Draw, const SParticle &P, int Mode, float Phase, float Opacity)
	{
		const vec2 Pos = P.m_Pos;
		const float R = P.m_Radius * (g_Config.m_KxTrailSize / 100.0f);
		const float Age = P.m_Age;
		const float T = Age / P.m_Life;
		const float Seed = 2 * pi * P.m_Seed;
		const bool Primary = P.m_Kind == EKind::PRIMARY;
		const float Alpha = Mode == FIREWORKS && Primary ? Opacity : Fade(P) * Opacity;
		if(Alpha < 0.004f)
			return;
		switch(Mode)
		{
		case FIREWORKS:
		{
			constexpr unsigned s_aColors[] = {0xff3477, 0xff9717, 0x24ddff, 0xae54ff, 0x59ff96};
			const unsigned Color = s_aColors[round_to_int(P.m_Hue * 5)];
			if(P.m_Kind == EKind::NOVA)
			{
				const float Size = R * (0.7f + 2.6f * T);
				const float A = Alpha * (1 - T);
				Draw.Sprite(GLOW, Pos, Size * 1.5f, Size * 1.5f, Color, A);
				Draw.Sprite(GLOW, Pos, Size * 2.5f, Size * 0.7f, Color, A);
				Draw.Sprite(STAR, Pos, R * (1 - T), R * (1 - T), 0xffefdb, A);
				Draw.Sprite(RING, Pos, Size, Size, Color, A * 0.86f);
				break;
			}
			const float Intensity = Primary ? 1 : (0.72f + 0.28f * std::sin(Seed + Age * 29)) * (1 - 0.4f * T);
			Draw.Trace(P, R * 1.56f, Color, Alpha);
			Draw.Sprite(GLOW, Pos, R * 5.5f, R * 5.5f, Color, Alpha * Intensity);
			Draw.Sprite(GLOW, Pos, R * 2.5f, R * 2.5f, Color, Alpha * Intensity);
			Draw.Sprite(DISC, Pos, R * 0.93f, R * 0.79f, 0xfff5e1, Alpha * Intensity);
			if(Primary || P.m_Seed > 0.78f)
				Draw.Sprite(STAR, Pos, R * 2.85f * Intensity, R * 2.85f * Intensity, 0xffedd3, Alpha * Intensity);
			break;
		}
		case CONSTELLATION:
		case STARFALL:
		{
			const float A = Alpha * (0.78f + 0.22f * std::sin(6.8f * Age + Seed));
			const unsigned Color = P.m_Hue > 0.86f ? 0xffae56 : (P.m_Hue > 0.47f ? 0x9165ff : 0x269cfc);
			const float Scale = Mode == STARFALL ? 0.68f : 1.0f;
			Draw.Sprite(GLOW, Pos, 5.5f * R * Scale, 5.5f * R * Scale, Color, A);
			if(P.m_Radius > 2.15f)
			{
				const float Angle = P.m_Angle * 0.24f;
				Draw.Sprite(STAR, Pos, R * Scale * 1.56f, R * Scale * 1.56f, Color, A, Angle + pi / 4);
				Draw.Sprite(STAR, Pos, R * Scale * 2.32f, R * Scale * 2.32f, 0xf0f9ff, A, Angle);
				if(P.m_Radius > 3.72f && Mode == CONSTELLATION)
					Draw.Sprite(RING, Pos, 2.65f * R, 2.65f * R, Color, A);
			}
			else
				Draw.Sprite(DISC, Pos, R * 0.88f, R * 0.88f, 0xecf9ff, A);
			break;
		}
		case WISPS:
			Wisp(Draw, P, R, Alpha);
			break;
		case FIREFLIES:
		{
			const float A = Alpha * (0.38f + 0.62f * std::pow(0.5f + 0.5f * std::cos(P.m_Angle), 1.42f));
			const unsigned Color = P.m_Hue > 0.72f ? 0xfdaa0c : (P.m_Hue > 0.29f ? 0xbdf816 : 0x40ed73);
			Draw.Trace(P, R * 0.75f, Color, A * 0.45f);
			Draw.Sprite(GLOW, Pos, R * 8, R * 8, Color, A * 0.76f);
			Draw.Sprite(GLOW, Pos, R * 3, R * 3, Color, A * 0.8f);
			const float Flap = 0.38f + 0.62f * std::abs(std::sin(Phase * 17 + P.m_Seed * 27));
			const vec2 Axis = P.m_Vel == vec2(0, 0) ? vec2(1, 0) : normalize(P.m_Vel);
			const vec2 Normal = Perpendicular(Axis);
			const vec2 Wing = direction(0.9f);
			for(int Side : {-1, 1})
				Draw.Sprite(DISC, Pos + (Axis * 0.38f + Normal * (Side * Flap * 1.2f)) * R, R, R * 0.42f, 0xdaffad, A * 0.52f, Axis * Wing.x + Normal * (Side * Wing.y));
			Draw.Sprite(DISC, Pos, R, R * 0.74f, 0xfffab6, A, Axis);
			break;
		}
		case MAPLE:
		{
			const float Fold = P.m_Rest ? 0.28f : 0.4f + 0.6f * std::abs(std::cos(Age * 4.3f + Seed));
			Draw.Sprite(LEAF + (int)(P.m_Hue * 4), Pos, R * Fold, R, 0xffffff, Alpha, P.m_Angle);
			break;
		}
		case MORPHO:
		{
			const float Flap = 0.18f + 0.82f * std::pow(0.5f + 0.5f * std::cos(P.m_Angle), 0.63f);
			const float Angle = 0.47f * std::sin(Age * 5 + Seed) + 0.004f * P.m_Vel.x;
			const int Variant = P.m_Hue > 0.69f ? 2 : (P.m_Hue > 0.26f ? 1 : 0);
			Draw.Sprite(GLOW, Pos, R * 1.95f, R * 1.9f, Variant == 2 ? 0x602bb7 : 0x0c5eb6, Alpha);
			Draw.Sprite(BUTTERFLY + Variant, Pos, R * Flap, R, 0xffffff, Alpha, Angle);
			break;
		}
		case FEATHERS:
		{
			const float Fold = P.m_Rest ? 0.51f : 0.47f + 0.53f * std::abs(std::sin(Age * 3.6f + Seed));
			if(R > 11)
				Draw.Sprite(GLOW, Pos, R * 1.35f, R * 1.25f, 0x708fc4, Alpha);
			Draw.Sprite(PLUME + (P.m_Hue > 0.79f), Pos, R, R * Fold, 0xffffff, Alpha, P.m_Angle);
			break;
		}
		case SPLASH:
			if(P.m_Kind == EKind::RIPPLE)
			{
				const float Span = R * (1 + 3.5f * std::sqrt(T));
				Draw.Sprite(GLOW, Pos, Span, 4.5f, 0x13a5ec, Alpha, P.m_Angle);
				Draw.Sprite(RING, Pos, Span, 1.1f + T * 2, 0x68f5ff, Alpha * 0.7f, P.m_Angle);
				if(T < 0.37f)
					Draw.Sprite(CROWN, Pos, Span, R * 2.4f * std::sin(pi * T / 0.37f), 0x5cdeff, 0.8f * Alpha, P.m_Angle);
			}
			else if(P.m_Kind == EKind::MIST)
			{
				Draw.Sprite(GLOW, Pos, R * 4, R * 4, 0x00b4ed, Alpha * 0.56f);
				Draw.Sprite(DISC, Pos, R * 0.75f, R * 0.75f, 0xabffff, Alpha);
			}
			else
			{
				const float Stretch = 1 + std::min(1.0f, length(P.m_Vel) / 315) * 1.66f;
				Draw.Trace(P, R * 1.15f, 0x22bdff, Alpha * 0.47f);
				if(Primary)
					Draw.Sprite(GLOW, Pos, R * 3.3f, R * 2.25f, 0x0975b2, Alpha);
				Draw.Sprite(DROP + !Primary, Pos, 1.6f * R * Stretch, R / (0.94f + 0.31f * Stretch), 0xffffff, Alpha, angle(P.m_Vel));
			}
			break;
		case MAGMA:
			if(P.m_Kind == EKind::FLASH)
			{
				Draw.Sprite(GLOW, Pos, R * 6.5f, R * 2.5f, 0xff4900, Alpha * (1 - T), P.m_Angle);
				Draw.Sprite(RING, Pos, R * 4 * T, 2, 0xff7816, Alpha * (1 - T), P.m_Angle);
			}
			else if(P.m_Kind == EKind::EMBER || P.m_Kind == EKind::ASH)
			{
				Draw.Trace(P, R, 0xff5109, Alpha * 0.76f);
				Draw.Sprite(GLOW, Pos, R * 5, R * 5, 0xeb3908, Alpha);
				Draw.Sprite(DISC, Pos, R * 1.34f, R * 0.76f, 0xffbb24, Alpha, angle(P.m_Vel));
			}
			else
			{
				Draw.Sprite(GLOW, Pos, R * 2.7f, R * 2.7f, 0xf33805, Alpha * (1 - T * 0.8f));
				Draw.Sprite(BASALT + (int)(P.m_Seed * 4), Pos, R, R, T > 0.63f ? 0xdb9575 : 0xffffff, Alpha, P.m_Angle);
			}
			break;
		case SPARKS:
		{
			const unsigned Color = P.m_Hue > 0.7f ? 0xffac17 : 0xff5309;
			const float Stretch = 1 + std::min(8.0f, length(P.m_Vel) * 0.026f);
			if(P.m_Flash > 0)
				Draw.Sprite(GLOW, Pos, 29 * P.m_Flash, 9, 0xffab24, Alpha * P.m_Flash);
			Draw.Sprite(GLOW, Pos, R * 6, R * 6, Color, Alpha);
			Draw.Sprite(SHARD, Pos, R * Stretch, R, Color, Alpha, angle(P.m_Vel));
			Draw.Sprite(DISC, Pos, R * 0.72f, R * 0.72f, 0xfff3bd, Alpha);
			break;
		}
		case FROST:
			Draw.Sprite(GLOW, Pos, R * 1.8f, R * 1.8f, 0x3188ff, Alpha * 0.75f);
			Draw.Sprite(ICE + (P.m_Hue > 0.68f), Pos, R, R, 0xffffff, Alpha, P.m_Angle);
			if(P.m_Flash > 0 || P.m_Seed > 0.73f)
				Draw.Sprite(STAR, Pos - direction(P.m_Angle) * R * 0.33f, R * 0.67f, R * 0.67f, 0xeaffff, Alpha * (0.5f + 0.5f * std::sin(Seed + Age * 14)));
			break;
		case SAKURA:
		{
			const float Fold = P.m_Rest ? 0.38f : 0.31f + 0.69f * std::abs(std::cos(Seed + Age * 4.7f));
			Draw.Sprite(PETAL + (int)(P.m_Hue * 3), Pos, R, R * Fold, 0xffffff, Alpha, P.m_Angle);
			break;
		}
		}
	}
} // namespace

void CTrails::RenderParticles()
{
	if(!m_Atlas.IsValid())
		return;
	Graphics()->BlendNormal();
	Graphics()->TextureSet(m_Atlas);
	CBatch Draw(Graphics());
	for(const auto &Track : m_aTracks)
	{
		if(Track.m_vParticles.empty())
			continue;
		if(m_Mode == CONSTELLATION)
			Links(Draw, Track);
		for(const auto &P : Track.m_vParticles)
			Particle(Draw, P, m_Mode, m_Phase, Track.m_Alpha);
	}
}

void CTrails::PrepareRibbons()
{
	if(!g_Config.m_KxTrails || !g_Config.m_KxTrailOpacity || m_Mode != g_Config.m_KxTrailMode || (m_Mode != SILK && m_Mode != STARFALL))
		return;
	if(!Graphics()->HasScreenEffectSupport() || std::none_of(std::begin(m_aTracks), std::end(m_aTracks), [](const auto &Track) { return Track.m_vPath.size() > 1; }))
		return;
	if(!m_Buffer.IsValid())
		m_Buffer = Graphics()->CreateFrameBuffer(512, 160, IGraphics::FRAMEBUFFER_CREATE_FLAG_ALPHA);
	if(!m_Buffer.IsValid())
		return;

	// Cache only the shader pattern at 60 Hz. Positions and UVs are always
	// recomputed, so neither the camera nor fast tees step at the cache rate.
	constexpr float Interval = 2 * pi / (3.2f * 60);
	if(m_RibbonPhase < 0 || m_Phase < m_RibbonPhase || m_Phase - m_RibbonPhase >= Interval)
	{
		IGraphics::SScreenEffectParams Params;
		Params.m_aData[0] = vec4(m_Mode == SILK ? 8.0f : 9.0f, m_Phase, 152.0f / 160, 0);
		Graphics()->FrameBufferBegin(m_Buffer, {}, false);
		Graphics()->ScreenEffect(Params);
		Graphics()->FrameBufferEnd();
		m_RibbonPhase = m_Phase;
	}
}

void CTrails::RenderRibbons()
{
	if(!m_Buffer.IsValid())
		return;
	Graphics()->BlendNormal();
	Graphics()->TextureSet(Graphics()->GetFrameBufferTexture(m_Buffer));
	Graphics()->QuadsBegin();
	for(const auto &Track : m_aTracks)
	{
		const auto &vPath = Track.m_vPath;
		const int Last = (int)vPath.size() - 1;
		if(Last < 1)
			continue;
		Graphics()->SetColor(ColorRGBA(0xffffff).WithAlpha(Track.m_Alpha));
		vec2 PrevNormal{};
		const float Width = 62.0f * g_Config.m_KxTrailWidth / 100;
		for(int i = Last; i >= 0; --i)
		{
			// Estimate the tangent over several samples to soften bends. Keep
			// the same side of the strip when the tee doubles back on itself.
			const vec2 Tangent = vPath[std::min(Last, i + 3)].m_Pos - vPath[std::max(0, i - 3)].m_Pos;
			vec2 Normal = Perpendicular(normalize(Tangent)) * Width;
			if(dot(PrevNormal, Normal) < 0)
				Normal = -Normal;
			if(i < Last)
			{
				const auto &A = vPath[i + 1];
				const auto &B = vPath[i];
				Graphics()->QuadsSetSubsetFree(A.m_Age, 0, B.m_Age, 0, A.m_Age, 1, B.m_Age, 1);
				const IGraphics::CFreeformItem Quad(A.m_Pos - PrevNormal, B.m_Pos - Normal, A.m_Pos + PrevNormal, B.m_Pos + Normal);
				Graphics()->QuadsDrawFreeform(&Quad, 1);
			}
			PrevNormal = Normal;
		}
	}
	Graphics()->QuadsEnd();
}

void CTrails::RenderGrid(int Current, float Share)
{
	const bool Mosaic = m_Mode == MOSAIC;
	if(Mosaic ? !Graphics()->HasFrameBufferSupport() : !m_Atlas.IsValid())
		return;
	const CScreenRect Screen = Graphics()->GetScreen();
	const bool Bold = !Mosaic && g_Config.m_KxTrailOutline;
	const float FullRadius = (Mosaic ? 73.0f : (Bold ? 35.0f : 29.0f)) * g_Config.m_KxTrailWidth / 100;
	const float Taper = Mosaic ? 0.56f : 0.16f;
	const float Edge = Mosaic ? 0.4f : (Bold ? 0.71f : 0.94f);
	auto Falloff = [&](float Age) {
		return Mosaic ? Ease((1 - Age) * 4) : std::pow(1 - Age, Bold ? 0.56f : 0.70f);
	};
	const float Block = (float)g_Config.m_KxTrailBlockSize;
	float Pitch = Mosaic ? Block / 4 : (float)g_Config.m_KxTrailGridSize;
	// Keep the grid world-aligned and bound storage at spectator zoom levels.
	while((Screen.Width() / Pitch + 4) * (Screen.Height() / Pitch + 4) > 512 * 1024)
		Pitch *= 2;
	const int W = (int)std::ceil(Screen.Width() / Pitch) + 3;
	const int H = (int)std::ceil(Screen.Height() / Pitch) + 3;
	const vec2 Origin = vec2(std::floor(Screen.m_TopLeft.x / Pitch) - 0.5f, std::floor(Screen.m_TopLeft.y / Pitch) - 0.5f) * Pitch;
	if((int)m_vCells.size() < W * H)
		m_vCells.resize(W * H);

	// Rasterize only cells near the path. Resolve crossings once on the CPU
	// so another tee never samples a previously pixelated copy of the map.
	const float OtherRadius = std::clamp(FullRadius * std::sqrt(Share), std::min(FullRadius, Pitch * 1.5f), FullRadius);
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		const auto &Track = m_aTracks[ClientId];
		const auto &vPath = Track.m_vPath;
		if(vPath.size() < 2)
			continue;
		const float Radius = ClientId == Current ? FullRadius : OtherRadius;
		SPoint A = vPath.back();
		for(int i = (int)vPath.size() - 2; i >= 0; --i)
		{
			const SPoint B = vPath[i];
			const vec2 Delta = B.m_Pos - A.m_Pos;
			const float LengthSq = dot(Delta, Delta);
			if(i > 0 && LengthSq < Radius * Radius * 0.12f && A.m_Age + 0.05f > B.m_Age)
				continue;
			if(LengthSq > 0.001f)
			{
				const vec2 Scale = Delta / LengthSq;
				const vec2 From = A.m_Pos - Origin, To = B.m_Pos - Origin;
				// Looking backwards, neither width nor intensity can grow. Most
				// samples near a bend project onto one of the two end caps.
				const float MaxWidth = Radius * (1 - Taper * A.m_Age);
				const float FadeA = Falloff(A.m_Age), FadeB = Falloff(B.m_Age);
				if(FadeA < 0.012f)
					break;
				const int Left = std::max(0, (int)std::ceil((std::min(From.x, To.x) - MaxWidth) / Pitch));
				const int Right = std::min(W - 1, (int)std::floor((std::max(From.x, To.x) + MaxWidth) / Pitch));
				const int Top = std::max(0, (int)std::ceil((std::min(From.y, To.y) - MaxWidth) / Pitch));
				const int Bottom = std::min(H - 1, (int)std::floor((std::max(From.y, To.y) + MaxWidth) / Pitch));
				for(int Y = Top; Y <= Bottom; ++Y)
				{
					const float LocalY = Y * Pitch - From.y;
					for(int X = Left; X <= Right; ++X)
					{
						const int Index = Y * W + X;
						auto &Cell = m_vCells[Index];
						const float Best = Cell.m_Strength * Cell.m_Alpha;
						if(Best >= FadeA * Track.m_Alpha)
							continue;
						const float LocalX = X * Pitch - From.x;
						const float F = std::clamp(LocalX * Scale.x + LocalY * Scale.y, 0.0f, 1.0f);
						const float Dx = LocalX - Delta.x * F, Dy = LocalY - Delta.y * F;
						const float Age = mix(A.m_Age, B.m_Age, F);
						const float Width = Radius * (1 - Taper * Age);
						const float D2 = Dx * Dx + Dy * Dy;
						if(D2 >= Width * Width)
							continue;
						const float Across = Ease((1 - std::sqrt(D2) / Width) / Edge);
						if(Across * FadeA * Track.m_Alpha <= Best)
							continue;
						const float Strength = Across * (F == 0 ? FadeA : (F == 1 ? FadeB : Falloff(Age)));
						if(Strength < 0.012f || Strength * Track.m_Alpha <= Best)
							continue;
						if(!Cell.m_Strength)
							m_vUsed.push_back(Index);
						Cell = {Strength, Age, Track.m_Alpha};
					}
				}
			}
			A = B;
		}
	}
	if(m_vUsed.empty())
		return;

	if(Mosaic)
	{
		if(!m_Buffer.IsValid())
			m_Buffer = Graphics()->CreateFrameBuffer(Graphics()->ScreenWidth(), Graphics()->ScreenHeight());
		if(!m_Buffer.IsValid())
		{
			m_vUsed.clear();
			m_vCells.clear();
			return;
		}
		Graphics()->CopyScreenToFrameBuffer(m_Buffer);
		Graphics()->TextureSet(Graphics()->GetFrameBufferTexture(m_Buffer));
	}
	else
		Graphics()->TextureSet(m_Atlas);
	Graphics()->BlendNormal();
	CBatch Draw(Graphics());
	if(Mosaic)
	{
		// The capture resolves Vulkan's transient MSAA image. Restore the
		// complete viewport from that same texture before blending cells.
		const IGraphics::CQuadItem Scene(Screen.m_TopLeft.x, Screen.m_TopLeft.y, Screen.Width(), Screen.Height());
		Graphics()->QuadsDrawTL(&Scene, 1);
	}
	const ColorRGBA Head = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_KxTrailHeadColor));
	const ColorRGBA Tail = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_KxTrailTailColor));
	for(int Index : m_vUsed)
	{
		const SCell Cell = m_vCells[Index];
		m_vCells[Index] = {};
		const vec2 Center = Origin + vec2((Index % W) * Pitch, (Index / W) * Pitch);
		if(Mosaic)
		{
			const float Coarseness = 1 - Ease((Cell.m_Age - 0.02f) / 0.97f);
			const float Size = Block * (Coarseness > 0.89f ? 1.0f : (Coarseness > 0.47f ? 0.5f : (Coarseness > 0.15f ? 0.25f : 0.125f)));
			const int Parts = Size < Pitch && Pitch == Block / 4 ? 2 : 1;
			const float Side = Pitch / Parts;
			for(int Y = 0; Y < Parts; ++Y)
				for(int X = 0; X < Parts; ++X)
				{
					const vec2 Pos = Center - vec2(Pitch, Pitch) * 0.5f + vec2(X * Side, Y * Side);
					const vec2 Sample = vec2(std::floor((Pos.x + Side * 0.5f) / Size) + 0.5f, std::floor((Pos.y + Side * 0.5f) / Size) + 0.5f) * Size;
					const vec2 Uv = (Sample - Screen.m_TopLeft) / Screen.Size();
					Draw.Block(Pos, Side, Uv, Cell.m_Strength * Cell.m_Alpha);
				}
		}
		else
		{
			const float Dot = 0.005f * Pitch * g_Config.m_KxTrailDotSize * std::pow(Cell.m_Strength, 0.78f);
			const float F = Ease((0.93f - Cell.m_Age) / 0.92f);
			const ColorRGBA Color(mix(Tail.r, Head.r, F), mix(Tail.g, Head.g, F), mix(Tail.b, Head.b, F));
			if(Bold)
				Draw.Sprite(DISC, Center, Dot + 0.57f, Dot + 0.57f, 0x0f051f, Cell.m_Alpha * Ease((Dot - 0.4f) / 0.6f));
			Draw.Sprite(DISC, Center, Dot, Dot, Color.Pack(false), Cell.m_Alpha);
		}
	}
	m_vUsed.clear();
}
